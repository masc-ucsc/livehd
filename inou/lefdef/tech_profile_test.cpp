// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tech_profile.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>

#include "gtest/gtest.h"
#include "inou/lefdef/tests/policy.hpp"

namespace livehd::physical {
TEST(TechProfile, PolicyIsLocalToTheSuppliedTechnology) {
  Technology tech;
  tech.sites["row"];
  tech.macros["row_anchor"];
  EXPECT_EQ(detect_tech_profile(tech), nullptr);
  EXPECT_THROW(resolve_tech_profile(tech), std::invalid_argument);
  for (const auto& p : fixture::policies()) {
    tech.policy = p;
    EXPECT_EQ(&resolve_tech_profile(tech), p.get());
    EXPECT_EQ(&resolve_tech_profile(tech, p->name), p.get());
    EXPECT_EQ(detect_tech_profile(tech), p.get());
    EXPECT_THROW(resolve_tech_profile(tech, "missing"), std::invalid_argument);
    if (p->provides(Tech_policy::power_grid)) {
      EXPECT_EQ(&resolve_tech_profile(tech, p->pg.name, Tech_policy::power_grid), p.get());
      EXPECT_EQ(&resolve_tech_profile(tech, "auto", Tech_policy::power_grid), p.get());
    } else {
      EXPECT_EQ(detect_tech_profile(tech, Tech_policy::power_grid), nullptr);
      EXPECT_THROW(resolve_tech_profile(tech, p->name, Tech_policy::power_grid), std::invalid_argument);
    }
  }
}
TEST(TechProfile, ExtraLefIsLocalAndOrderIndependent) {
  const auto dir = std::string(std::getenv("TEST_TMPDIR"));
  const auto cells = dir + "/cells.lef";
  const auto rules = dir + "/rules.lef";
  std::ofstream(cells) << "VERSION 5.8 ;\nSITE row\n CLASS CORE ; SIZE 0.2 BY 1.0 ;\nEND row\nEND LIBRARY\n";
  std::ofstream(rules) << "VERSION 5.8 ;\n" << fixture::properties(fixture::front) << "END LIBRARY\n";
  for (const auto& lef : {read_lef({cells, rules}), read_lef({rules, cells})}) {
    ASSERT_TRUE(lef.sites.contains("row"));
    EXPECT_EQ(resolve_tech_profile(lef).route.access.escape, "M2");
    EXPECT_EQ(detect_tech_profile(lef, Tech_policy::power_grid), nullptr);
  }
  EXPECT_THROW(read_lef({rules, cells, rules}), std::invalid_argument);
  EXPECT_FALSE(read_lef({cells}).policy);
}
TEST(TechProfile, InvalidPropertiesAreRejected) {
  for (const auto* bad : {"", "NAME auto; IO A B; ROUTE p a q b r a b", "NAME x; IO X X; ROUTE p a q b r a b", "NAME x; IO A B; ROUTE a b c d e b b",
                          "NAME x; IO A B; GRID grid a power ground p"}) {
    EXPECT_THROW(parse_tech_policy(bad), std::invalid_argument) << bad;
  }
  for (const auto* bad : {"FOO", "NAME y", "TRACK l 0 0 0 1", "MACRO_STRIPE x 1 1 1 1", "CAPACITY 0 0 1"}) {
    EXPECT_THROW(parse_tech_policy(std::string(fixture::front) + bad + ";"), std::invalid_argument) << bad;
  }
}
TEST(TechProfile, EachSuppliedPolicyIsSelfConsistent) {
  std::set<std::string> names;
  for (const auto& ptr : fixture::policies()) {
    const auto& p = *ptr;
    SCOPED_TRACE(p.name);
    EXPECT_FALSE(p.name.empty() || p.name == "auto");
    EXPECT_TRUE(names.insert(p.name).second);
    EXPECT_TRUE(p.pg.name.empty() || p.pg.name == p.name || names.insert(p.pg.name).second);
    const auto& r = p.route;
    if (p.provides(Tech_policy::route)) {
      EXPECT_FALSE(r.access.pin.empty() || r.access.escape.empty() || r.access.cut.empty());
      EXPECT_NE(r.access.pin, r.access.escape);
      EXPECT_FALSE(r.branch_layer.empty() || r.branch_cut.empty());
      EXPECT_EQ(std::set<std::string>(r.signal_layers.begin(), r.signal_layers.end()).size(), r.signal_layers.size());
      EXPECT_TRUE(r.allows(r.access.escape));
      EXPECT_TRUE(r.allows(r.branch_layer));
      EXPECT_FALSE(r.allows(r.access.pin));
    } else {
      EXPECT_TRUE(r.access.escape.empty() && r.branch_layer.empty() && r.signal_layers.empty());
    }
    EXPECT_FALSE(p.io_pin_layers[0].empty() || p.io_pin_layers[1].empty());
    EXPECT_NE(p.io_pin_layers[0], p.io_pin_layers[1]);
    if (!p.provides(Tech_policy::power_grid)) {
      continue;
    }
    EXPECT_FALSE(p.tap_master.empty());
    EXPECT_GT(p.tap_distance, 0);
    EXPECT_GE(p.tap_row_halo, 0);
    EXPECT_FALSE(p.hold_buffer.empty());
    const auto& pg = p.pg;
    EXPECT_FALSE(pg.name.empty() || pg.reference_revision.empty() || pg.reference_file.empty() || pg.pin_layer.empty());
    EXPECT_FALSE(pg.followpin_layers.empty());
    for (const auto& stripe : pg.stripes) {
      EXPECT_FALSE(stripe.layer.empty());
      EXPECT_GT(stripe.width, 0);
      EXPECT_GT(stripe.pitch, 0);
    }
    for (const auto& [lower, upper] : pg.connect) {
      EXPECT_FALSE(lower.empty() || upper.empty());
      EXPECT_NE(lower, upper);
    }
    // Every orientation has exactly one macro grid.
    for (auto o : {Orientation::N, Orientation::S, Orientation::FN, Orientation::FS, Orientation::E, Orientation::W, Orientation::FE, Orientation::FW}) {
      unsigned matches = 0;
      for (const auto& grid : pg.macro_grids) {
        matches += grid.orientations.empty() || std::find(grid.orientations.begin(), grid.orientations.end(), o) != grid.orientations.end();
      }
      EXPECT_EQ(matches, 1u);
      EXPECT_NE(pg.macro_grid(o), nullptr);
    }
    for (const auto& grid : pg.macro_grids) {
      EXPECT_GE(grid.halo, 0);
      EXPECT_FALSE(grid.connect.empty());
      for (const auto& [lower, upper] : grid.connect) {
        EXPECT_FALSE(lower.empty() || upper.empty());
        EXPECT_NE(lower, upper);
      }
      for (const auto& stripe : grid.stripes) {
        EXPECT_GT(stripe.width, 0);
        EXPECT_GE(stripe.pitch, 2 * stripe.width + stripe.spacing);
      }
    }
    EXPECT_TRUE(pg.rings.empty());
    EXPECT_NE(pg.nets[0], pg.nets[1]);
    for (size_t i = 0; i < pg.nets.size(); ++i) {
      EXPECT_FALSE(pg.nets[i].empty());
      EXPECT_FALSE(pg.pin_names[i].empty());
    }
    EXPECT_TRUE(pg.unsupported.empty());
  }
}
TEST(TechProfile, StaggeredStrategyMatchesInput) {
  const auto& pg = fixture::profile("staggered").pg;
  EXPECT_EQ(pg.followpin_layers, (std::vector<std::string>{"M1", "M2"}));
  ASSERT_EQ(pg.stripes.size(), 2u);
  EXPECT_EQ(pg.stripes[0].layer, "M5");
  EXPECT_DOUBLE_EQ(pg.stripes[0].width, .12);
  EXPECT_DOUBLE_EQ(pg.stripes[0].spacing, .072);
  EXPECT_DOUBLE_EQ(pg.stripes[0].pitch, 5.4);
  EXPECT_DOUBLE_EQ(pg.stripes[0].offset, .3);
  EXPECT_EQ(pg.stripes[1].layer, "M6");
  EXPECT_DOUBLE_EQ(pg.stripes[1].offset, .513);
  EXPECT_EQ(pg.pin_layer, "M6");
  ASSERT_EQ(pg.macro_grids.size(), 2u);
  for (const auto& grid : pg.macro_grids) {
    EXPECT_DOUBLE_EQ(grid.halo, 2);
    EXPECT_TRUE(grid.stripes.empty());
    EXPECT_EQ(grid.connect, (std::vector<std::array<std::string, 2>>{
                                {"M4", "M5"}
    }));
  }
  EXPECT_TRUE(fixture::profile("staggered").provides(Tech_policy::route));
}
TEST(TechProfile, VerticalStrategyMatchesInput) {
  const auto& p = fixture::profile("pg_vertical");
  EXPECT_EQ(p.name, "vertical");
  EXPECT_TRUE(p.provides(Tech_policy::route));
  EXPECT_TRUE(p.provides(Tech_policy::power_grid));
  EXPECT_EQ(p.route.access.pin, "metal1");
  EXPECT_EQ(p.route.access.escape, "metal2");
  EXPECT_EQ(p.route.access.cut, "via1");
  EXPECT_EQ(p.route.branch_layer, "metal3");
  EXPECT_EQ(p.route.signal_layers, (std::vector<std::string>{"metal2", "metal3", "metal4", "metal5", "metal6", "metal7", "metal8", "metal9"}));
  EXPECT_DOUBLE_EQ(p.route_layer_adjustment, 0.25);
  const auto& pg = p.pg;
  EXPECT_EQ(pg.followpin_layers, (std::vector<std::string>{"metal1"}));
  ASSERT_EQ(pg.stripes.size(), 2u);
  EXPECT_EQ(pg.stripes[0].layer, "metal4");
  EXPECT_DOUBLE_EQ(pg.stripes[0].pitch, 56);
  // pdngen's default spacing: pitch / nets - width, so the two nets alternate at half pitch.
  EXPECT_DOUBLE_EQ(pg.stripes[0].width + pg.stripes[0].spacing, 28);
  EXPECT_EQ(pg.stripes[1].layer, "metal7");
  EXPECT_DOUBLE_EQ(pg.stripes[1].pitch, 30);
  EXPECT_DOUBLE_EQ(pg.stripes[1].width + pg.stripes[1].spacing, 15);
  EXPECT_EQ(pg.connect, (std::vector<std::array<std::string, 2>>{
                            {"metal1", "metal4"},
                            {"metal4", "metal7"}
  }));
  EXPECT_FALSE(pg.stripes_start_with_power);  // pdngen -starts_with GROUND
  const auto* upright = pg.macro_grid(Orientation::FS);
  ASSERT_NE(upright, nullptr);
  EXPECT_DOUBLE_EQ(upright->halo, 2);
  ASSERT_EQ(upright->stripes.size(), 2u);
  EXPECT_EQ(upright->stripes[0].layer, "metal5");
  EXPECT_EQ(upright->stripes[1].layer, "metal6");
  EXPECT_DOUBLE_EQ(upright->stripes[1].pitch, 10);
  const auto* rotated = pg.macro_grid(Orientation::E);
  ASSERT_NE(rotated, nullptr);
  ASSERT_EQ(rotated->stripes.size(), 1u);
  EXPECT_DOUBLE_EQ(rotated->stripes[0].pitch, 40);
  EXPECT_EQ(rotated->connect.front(), (std::array<std::string, 2>{"metal4", "metal6"}));
  Technology tech;
  tech.policy = fixture::policies().at(1);
  EXPECT_EQ(detect_tech_profile(tech, Tech_policy::power_grid), &p);
  EXPECT_EQ(detect_tech_profile(tech), &p);
  EXPECT_EQ(&resolve_tech_profile(tech), &p);
}
TEST(TechProfile, OverlappingMacroGridOrientationsAreRejected) {
  // Two macro grids that both claim N: the first match must not silently win.
  auto pg = fixture::profile("vertical").pg;
  ASSERT_EQ(pg.macro_grids.size(), 2u);
  EXPECT_NO_THROW(pg.macro_grid(Orientation::N));
  pg.macro_grids[1].orientations.push_back(Orientation::N);
  EXPECT_THROW(pg.macro_grid(Orientation::N), std::invalid_argument);
  EXPECT_NO_THROW(pg.macro_grid(Orientation::FS));  // still claimed by one grid
  pg.macro_grids[1].orientations.clear();           // empty: every orientation
  EXPECT_THROW(pg.macro_grid(Orientation::FS), std::invalid_argument);
}
}  // namespace livehd::physical
