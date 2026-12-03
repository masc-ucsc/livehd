// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "gtest/gtest.h"
#include "legroute_internal.hpp"

namespace livehd::placement {
TEST(LegrouteCongestion, DirectionalIncidentEdgesUseAdmittedMinimumAndPreserveZeroCapacity) {
  physical::Technology tech;
  physical::Floorplan  fp;
  Legroute_options     options;
  options.capacity_share = .95;
  lr::Design d{tech, fp, options};
  d.nets.resize(1);
  lr::Grid g;
  g.cols = g.rows = 2;
  g.tile_w        = 10;
  g.tile_h        = 20;
  lr::Global_routes routes;
  routes.trees.resize(1);
  routes.trees[0].routed = true;
  routes.trees[0].edges  = {
      {0, 1},
      {1, 3}
  };
  const std::vector<lr::Global_net> nets{
      {.net = 0, .endpoints = {0, 3}}
  };
  const auto maps = lr::route_congestion(d, g, routes, nets, {20, 10, 20, 10}, {0, 0, 0, 0});
  EXPECT_EQ(maps.limit_h, (std::vector<int>{9, 9, 0, 0}));
  EXPECT_EQ(maps.demand_h, (std::vector<size_t>{1, 0, 0, 0}));
  EXPECT_EQ(maps.horizontal, (std::vector<double>{1. / 9, 0, 1. / 9, 0}));
  EXPECT_EQ(maps.vertical, (std::vector<double>{0, 0, 2, 2}));
  EXPECT_EQ(maps.limit_v, (std::vector<int>{0, 0, 0, 0}));
}

TEST(LegrouteCongestion, MissingSearchLimitedRequestsCarrySeparateSpatialPenalty) {
  physical::Technology tech;
  physical::Floorplan  fp;
  Legroute_options     options;
  lr::Design           d{tech, fp, options};
  d.nets.resize(1);
  lr::Grid g;
  g.cols   = 3;
  g.rows   = 1;
  g.tile_w = g.tile_h = 10;
  lr::Global_routes routes;
  routes.trees.resize(1);
  routes.trees[0].search_limited = true;
  routes.unrouted = routes.search_limited = 1;
  const auto maps                         = lr::route_congestion(d,
                                                                 g,
                                                                 routes,
                                                                 {
                                                                     {.net = 0, .endpoints = {0, 1}}
  },
                                                                 {10, 10, 10},
                                                                 {10, 10, 10});
  EXPECT_EQ(maps.horizontal, (std::vector<double>{0, 0, 0}));
  EXPECT_GT(maps.unresolved_horizontal[0], 0);
  EXPECT_GT(maps.unresolved_horizontal[1], 0);
  EXPECT_EQ(maps.unresolved_horizontal[2], 0);
  EXPECT_EQ(maps.unrouted, 1u);
  EXPECT_EQ(maps.search_limited, 1u);
}

TEST(LegrouteCongestion, ResamplingPreservesPeaksAndRecordsDirectionalMeans) {
  Legroute_congestion maps;
  maps.cols = maps.rows = 2;
  maps.bounds           = {10, 20, 30, 60};
  maps.horizontal       = {1, 3, 2, 6};
  maps.vertical         = {2, 4, 6, 8};
  maps.pin_utilization = maps.unresolved_horizontal = maps.unresolved_vertical = std::vector<double>(4, 0);
  const auto whole = resample_legroute_congestion(maps, maps.bounds, 1, 1);
  EXPECT_DOUBLE_EQ(whole.horizontal[0], 6);
  EXPECT_DOUBLE_EQ(whole.mean_horizontal[0], 3);
  EXPECT_DOUBLE_EQ(whole.vertical[0], 8);
  EXPECT_DOUBLE_EQ(whole.mean_vertical[0], 5);
  const auto left = resample_legroute_congestion(maps, {10, 20, 20, 60}, 1, 2);
  EXPECT_EQ(left.horizontal, (std::vector<double>{1, 3}));
  const auto offset = resample_legroute_congestion(maps, {15, 30, 25, 50}, 1, 1);
  EXPECT_DOUBLE_EQ(offset.horizontal[0], 6);
  EXPECT_DOUBLE_EQ(offset.mean_horizontal[0], 3);
  EXPECT_TRUE(whole.demand_h.empty());
  maps.horizontal[0] = -1;
  EXPECT_THROW(resample_legroute_congestion(maps, maps.bounds, 2, 2), std::invalid_argument);
}
TEST(LegrouteCongestion, WideDestinationClampsIndicesBeforeIntegerConversion) {
  Legroute_congestion maps;
  maps.cols = maps.rows = 1;
  maps.bounds           = {0, 0, 1, 1};
  maps.horizontal       = {7};
  maps.vertical         = {3};
  maps.pin_utilization = maps.unresolved_horizontal = maps.unresolved_vertical = {0};
  const auto wide = resample_legroute_congestion(maps, {-1e12, -1e12, 1e12, 1e12}, 1, 1);
  EXPECT_EQ(wide.horizontal, (std::vector<double>{7}));
  EXPECT_EQ(wide.vertical, (std::vector<double>{3}));
  EXPECT_DOUBLE_EQ(wide.mean_horizontal[0], 7. / 4e24);
  const auto remote = resample_legroute_congestion(maps, {1e12, 1e12, 1e12 + 1, 1e12 + 1}, 1, 1);
  EXPECT_EQ(remote.horizontal, (std::vector<double>{0}));
  EXPECT_EQ(remote.vertical, (std::vector<double>{0}));
  EXPECT_THROW(resample_legroute_congestion(maps, {-1e308, 0, 1e308, 1}, 1, 1), std::invalid_argument);
}

TEST(LegrouteCongestion, CutCheckBoundsBisectionsAndWholeGrid) {
  // 3 columns x 2 rows (x-major); 2 horizontal tracks per edge, 4 vertical
  Legroute_congestion map;
  map.cols = 3;
  map.rows = 2;
  map.limit_h.assign(6, 2);
  map.limit_v.assign(6, 4);
  for (int y = 0; y < 2; ++y) {  // the last column has no edge to its right, the top row none above it
    map.limit_h[size_t(2) * 2 + size_t(y)] = 0;
  }
  for (int x = 0; x < 3; ++x) {
    map.limit_v[size_t(x) * 2 + 1] = 0;
  }
  map.demand_h.assign(6, 0);
  map.demand_v.assign(6, 0);
  map.demand_h[0] = 3;  // (0,0) -> (1,0)
  map.horizontal  = {1.5, 0, 1.5, 0, 0, 0};
  map.vertical.assign(6, 0);
  // five nets cross the boundary between columns 0 and 1 (4 tracks), one spans all three columns
  std::vector<std::array<int, 4>> boxes(5, std::array<int, 4>{0, 0, 1, 0});
  boxes.push_back({0, 0, 2, 1});
  const auto c = legroute_cut_check(map, boxes);
  EXPECT_TRUE(c.cut_vertical);
  EXPECT_EQ(c.cut_index, 0);
  EXPECT_EQ(c.cut_nets, 6u);
  EXPECT_EQ(c.cut_tracks, 4u);
  EXPECT_EQ(c.minimum_overflow, 2u);
  EXPECT_DOUBLE_EQ(c.cut_ratio, 1.5);
  EXPECT_DOUBLE_EQ(c.demand_ratio_h, 3. / 8);
  EXPECT_DOUBLE_EQ(c.span_ratio_h, 7. / 8);  // spans 5 x 1 + 2
  EXPECT_DOUBLE_EQ(c.span_ratio_v, 1. / 12);
  EXPECT_DOUBLE_EQ(c.hot_share, 2. / 6);
  // a resampled map has no edge demand: nothing is claimed
  Legroute_congestion resampled;
  resampled.cols = resampled.rows = 2;
  EXPECT_EQ(legroute_cut_check(resampled, boxes).cut_index, -1);
}

// B5: short of tracks only when both directions are short (or a tenth of the nets has no route); the core that would
// fit grows with the square of the worst ratio over the threshold.
TEST(LegrouteCongestion, ShortOfTracksNeedsBothDirections) {
  Legroute_plan_report plan;
  plan.cols = plan.rows = 10;
  plan.tile_width_dbu = plan.tile_height_dbu = 1000;  // 1 um gcells at 1000 DBU per um: a 100 um2 grid
  plan.signals                               = 100;
  plan.overflow_edges_h                      = 40;
  plan.overflow_edges_v                      = 30;
  Legroute_cut_check cut;
  cut.demand_ratio_h = 0.93;
  cut.demand_ratio_v = 0.47;  // ASAP7 sha3's case: H short, V not
  cut.cut_ratio      = 0.9;
  auto s             = legroute_shortage(plan, &cut, 0.85, 0.05, 1000);
  EXPECT_TRUE(s.short_h);
  EXPECT_FALSE(s.short_v);
  EXPECT_FALSE(s.plan_short);
  EXPECT_DOUBLE_EQ(s.grid_um2, 100);
  EXPECT_DOUBLE_EQ(s.fit_um2, 100);
  cut.demand_ratio_v = 1.02;  // Sky130 sha3's case: both
  s                  = legroute_shortage(plan, &cut, 0.85, 0.05, 1000);
  EXPECT_TRUE(s.plan_short);
  EXPECT_NEAR(s.fit_um2, 100 * (1.02 / 0.85) * (1.02 / 0.85), 1e-9);
  plan.overflow_edges_v = 4;  // 4% of the V edges: a pocket, not the grid
  EXPECT_FALSE(legroute_shortage(plan, &cut, 0.85, 0.05, 1000).plan_short);
  plan.unrouted = 11;  // a tenth of the nets has no route
  EXPECT_TRUE(legroute_shortage(plan, &cut, 0.85, 0.05, 1000).short_nets);
  EXPECT_TRUE(legroute_shortage(plan, nullptr, 0.85, 0.05, 1000).plan_short);
}
}  // namespace livehd::placement
