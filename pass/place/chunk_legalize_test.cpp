// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_legalize.hpp"

#include "gtest/gtest.h"
#include "multirow.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using Tiles = std::vector<std::array<double, 4>>;
struct Frame {
  ph::Technology tech;
  ph::Floorplan fp;
  Occupancy_controls controls;
  Frame() {
    controls.bins_x = controls.bins_y = 1;
    controls.max_density = 1;
    controls.padding_sites = 0;
    tech.dbu = fp.dbu = 100;
    tech.sites["site"] = {1, 1, true};
    fp.die = {0, 0, 1200, 400};
    for (int y = 0; y < 4; ++y) {
      fp.rows.push_back({"row" + std::to_string(y), "site", 0, y * 100, 12, 100, y % 2 ? ph::Orientation::FS : ph::Orientation::N});
    }
  }
  void cell(int x, int y, int w, int h = 1, bool fixed = false, bool macro = false) {
    const auto name = "c" + std::to_string(fp.components.size());
    auto& m = tech.macros[name];
    m.width = w;
    m.height = h;
    m.symmetry_x = true;
    m.klass = macro ? "BLOCK" : "CORE";
    m.site = "site";
    Ann_place p(x, y, w * 100, h * 100);
    p.status = fixed ? ph::Status::FIXED : ph::Status::PLACED;
    fp.components.push_back({name, name, p});
  }
};
}  // namespace

TEST(ChunkLegalize, FitsBodyOnSitesWithHardBlocksHalosAndFixedCells) {
  Frame f;
  f.controls.macro_halo_x_dbu = 100;
  f.cell(100, 100, 1, 1, true, true);
  f.cell(300, 100, 1, 1, true);
  f.fp.blockages.push_back({false, {}, {{400, 100, 500, 200}}});
  f.cell(200, 100, 2);
  const auto original = f.fp.components;
  const Tiles left{{0, 100, 750, 200}};
  const std::vector<Chunk_regions> homes{{}, {}, left};
  EXPECT_EQ(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), 1u);
  EXPECT_EQ(f.fp.components[0], original[0]);
  EXPECT_EQ(f.fp.components[1], original[1]);
  const auto& p = f.fp.components[2].place;
  EXPECT_EQ(p.x, 500);
  EXPECT_EQ(p.y, 100);
  EXPECT_EQ(p.orientation, ph::Orientation::FS);
}

TEST(ChunkLegalize, NeverUsesFreeSitesAcrossTheFence) {
  Frame f;
  f.cell(200, 0, 2);
  f.cell(100, 0, 2);
  const auto original = f.fp.components;
  const Tiles narrow{{0, 0, 390, 100}};
  const std::vector<Chunk_regions> homes{narrow, narrow};
  EXPECT_THROW(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), Terminal_legalize_unfit);
  EXPECT_EQ(f.fp.components, original);
}

TEST(ChunkLegalize, CapacityRejectsOverfullHomeButAllowsSharedBins) {
  Frame f;
  f.controls.max_density = .8;
  f.controls.bins_x = 3;
  f.controls.bins_y = 4;
  f.cell(0, 0, 2);
  f.cell(200, 0, 1);
  f.cell(300, 0, 1);
  const auto original = f.fp.components;
  const Tiles home{{0, 0, 400, 100}};
  const std::vector<Chunk_regions> homes(3, home);
  try {
    legalize_chunk_cells(f.tech, f.fp, homes, f.controls);
    FAIL() << "one completely occupied bin exceeds the cap";
  } catch (const Terminal_legalize_unfit& e) {
    EXPECT_NE(std::string(e.what()).find("chunk CORE area"), std::string::npos);
  }
  EXPECT_EQ(f.fp.components, original);
  // The same home fills only part of a wider bin. Its cells can use
  // the remaining allowance even when they occupy the entire home.
  f.controls.bins_x = 1;
  EXPECT_EQ(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), 0u);
}

TEST(ChunkLegalize, SteppedUnionAllowsInternalSeamsAndExcludesHoles) {
  Frame f;
  f.cell(150, 200, 4);
  const Tiles step{{0, 0, 200, 400}, {200, 0, 400, 100}};
  const std::vector<Chunk_regions> homes{step};
  EXPECT_TRUE(chunk_contains(step, {0, 0, 400, 100}));
  EXPECT_FALSE(chunk_contains(step, {0, 50, 400, 150}));
  EXPECT_EQ(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), 1u);
  EXPECT_EQ(f.fp.components[0].place.x, 0);
  EXPECT_EQ(f.fp.components[0].place.y, 0);
  f.cell(300, 300, 1);
  EXPECT_EQ(legalize_chunk_cells(f.tech, f.fp, std::vector<Chunk_regions>{step, step}, f.controls), 1u);
  EXPECT_EQ(f.fp.components[1].place.x, 100);
  EXPECT_EQ(f.fp.components[1].place.y, 300);
}

TEST(ChunkLegalize, IntersectsExistingDomainAndRejectsEscapedHolds) {
  Frame f;
  f.cell(500, 100, 2);
  const Tiles left{{100, 0, 500, 400}};
  const std::vector<Chunk_regions> homes{left};
  Terminal_legalize_options options;
  options.domains.resize(1);
  options.domains[0].origins = ph::Rect{300, 100, 600, 100};
  restrict_chunk_domains(f.tech, f.fp, homes, options);
  EXPECT_EQ(options.domains[0].origins, (ph::Rect{300, 100, 300, 100}));
  options.domains[0].hold = true;
  EXPECT_THROW(restrict_chunk_domains(f.tech, f.fp, homes, options), Terminal_legalize_unfit);
  f.fp.components[0].place.status = ph::Status::FIXED;
  EXPECT_THROW(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), Terminal_legalize_unfit);
}

TEST(ChunkLegalize, TallAnchorRespectsWholeBodyAndLeavesRowsForOthers) {
  Frame f;
  f.cell(1000, 100, 2, 2);
  f.cell(100, 200, 1);
  const Tiles upper{{0, 200, 200, 400}}, right{{200, 0, 1200, 400}};
  const std::vector<Chunk_regions> homes{upper, right};
  EXPECT_EQ(legalize_chunk_cells(f.tech, f.fp, homes, f.controls), 2u);
  const auto& tall = f.fp.components[0].place;
  EXPECT_EQ(tall.x, 0);
  EXPECT_EQ(tall.y, 200);
  EXPECT_EQ(tall.status, ph::Status::PLACED);
  EXPECT_GE(f.fp.components[1].place.x, 200);
}

TEST(ChunkLegalize, HeldTallAnchorKeepsItsSiteDuringCompactPacking) {
  Frame f;
  f.cell(0, 0, 3, 2);
  f.cell(100, 0, 1, 2);
  const auto held = f.fp.components[1];
  const Tiles home{{0, 0, 600, 200}};
  Terminal_legalize_options options;
  options.domains.resize(2);
  options.domains[1].hold = true;
  restrict_chunk_domains(f.tech, f.fp, std::vector<Chunk_regions>{home, home}, options);
  Multirow_options config;
  config.domains = options.domains;
  config.occupancy = f.controls;
  config.compact = true;
  const auto anchors = anchor_multirow_cells(f.tech, f.fp, config);
  release_multirow_anchors(f.fp, anchors);
  EXPECT_EQ(f.fp.components[1], held);
  EXPECT_EQ(f.fp.components[0].place.x, 200);
}
}  // namespace livehd::placement
