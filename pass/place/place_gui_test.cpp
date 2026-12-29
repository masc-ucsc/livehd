// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "place_internal.hpp"

#include "gtest/gtest.h"

namespace livehd::placement::place_impl {
namespace {
struct PartitionedView : testing::Test {
  View v;

  void SetUp() override {
    v.set_chunk_plan(std::make_shared<const std::string>(R"({"chunks":[
      {"id":"L","members":[{"macro":true,"id":"ram"},{"macro":false,"id":"__ties"}],"region_dbu":[[0,0,30,50],[0,50,48,100]]},
      {"id":"R","members":[{"macro":false,"id":"color"}],"region_dbu":[[30,0,100,50],[48,50,100,100]]}
    ]})"));
    v.cells = {{{}, "ram", "sram", "", {}},
               {{}, "reg", "ff", "color", {}},
               {{}, "b1", "buf", "", {}},
               {{}, "b2", "buf", "", {}},
               {{}, "__place_tiehi_1", "constant", "color", {}},
               {{}, "disconnected", "inv", "", {}},
               {{}, "mask", "mask", "", {}}};
    v.constant_masters.insert("constant");
    for (size_t i = 0; i < v.cells.size(); ++i) {
      v.cell.emplace(v.cells[i].name, i);
    }
    auto& d = v.design;
    d.layout = {0, 0, 100, 100, 1, 1};
    d.num_movable = 6;
    d.node_x = {4, 60, 2, 3, 12, 15, 40};
    d.node_y = {12, 10, 3, 4, 3, 8, 2};
    d.node_size_x = {25, 1, 1, 1, 1, 1, 1};
    d.node_size_y = {70, 1, 1, 1, 1, 1, 1};
    d.node_macro = {1, 0, 0, 0, 0, 0, 1};
    d.node_placement_mask.resize(v.cells.size(), dp::PlacementMask::none);
    d.node_placement_mask.back() = dp::PlacementMask::hard;
    d.pin2node = {1, 2, 2, 3};
    d.flat_net2pin = {0, 1, 2, 3};
    d.flat_net2pin_start = {0, 2, 4};
    d.pin_offset_x = d.pin_offset_y = std::vector<double>(4);
    d.build_maps();
  }
};

TEST_F(PartitionedView, StableOwnershipAcrossMovesAndFrameReordering) {
  const auto& homes = *v.chunk_homes;
  const auto owner = chunk_membership(v, homes);
  EXPECT_EQ(owner, (std::vector<std::string_view>{"L", "R", "R", "R", "L", "L", ""}));
  v.design.node_x[0] = v.design.node_x[5] = 80;
  EXPECT_EQ(chunk_membership(v, homes), owner);
  ph::Floorplan frame;
  frame.components = {{"b2", "buf", {}}, {"tap", "tap", {}}, {"ram", "sram", {}}, {"disconnected", "inv", {}}};
  const auto by_frame = chunk_regions(v, homes, frame);
  ASSERT_EQ(by_frame.size(), 4u);
  EXPECT_EQ(by_frame[0].data(), homes.regions.at("R").data());
  EXPECT_TRUE(by_frame[1].empty());
  EXPECT_EQ(by_frame[2].data(), homes.regions.at("L").data());
  EXPECT_EQ(by_frame[3].data(), homes.regions.at("L").data());
}

TEST_F(PartitionedView, WholeBodyAcrossTwoTilesAndGuiDrag) {
  const auto& homes = *v.chunk_homes;
  const auto box = chunk_fence_box(v, homes, 0);
  ASSERT_TRUE(box);
  EXPECT_DOUBLE_EQ(box->xl, 0);
  EXPECT_DOUBLE_EQ(box->xh, 5);
  EXPECT_DOUBLE_EQ(box->yl, 0);
  EXPECT_DOUBLE_EQ(box->yh, 30);
  auto& d = v.design;
  d.node_boxes.assign(d.node_x.size(), {0, 0, 100, 100});
  d.node_boxes[0] = *box;
  d.node_boxes[1] = chunk_fence_box(v, homes, 1).value();
  gui::Edits edits;
  edits.moves.push_back({0, 60, 62});
  edits.pins.push_back({1, 0, 12});
  gui_apply_positions(d, edits);
  EXPECT_DOUBLE_EQ(d.node_x[0], 5);
  EXPECT_DOUBLE_EQ(d.node_y[0], 30);
  EXPECT_DOUBLE_EQ(d.node_x[1], 30);
  d.node_size_x[0] = 31;
  EXPECT_THROW(chunk_fence_box(v, homes, 0), std::runtime_error);
}

TEST_F(PartitionedView, ScopedLegalizerRejectsHeldMacroOverhangingHome) {
  gui::Legalize_request req;
  req.scoped = true;
  req.x = v.design.node_x;
  req.y = v.design.node_y;
  req.held = {0};
  req.x[0] = 6;  // Lower-left corner is in L, right edge overhangs the bottom tile by one.
  ph::Technology tech;
  Options options;
  auto result = gui_legalizer(v, tech, options)(req);
  EXPECT_TRUE(result.error.contains("outside its assigned chunk")) << result.error;
  EXPECT_TRUE(result.moved.empty());
}
}  // namespace
}  // namespace livehd::placement::place_impl
