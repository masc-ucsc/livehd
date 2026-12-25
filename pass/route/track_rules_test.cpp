// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "track_rules.hpp"

#include <array>

#include "gtest/gtest.h"

namespace livehd::routing {
namespace {
namespace ph = physical;
// Wires 20 wide on tracks 40 apart, on a layer with an ordinary spacing of 10 and these properties.
struct Try {
  using Properties = std::vector<std::pair<std::string, std::string>>;
  Wire_grid grid{.layer = "M", .horiz = true, .width = 20, .pitch = 40, .spacing = 10, .shortest = 50, .grid = 2, .masks = 1, .dbu = 1000};
  bool nearest_windows = false;
  Track_rules operator()(const Properties& properties) const { return track_rules(oracle(properties), grid); }
  // Pads 28 wide and 40 long, 4 beside the wire on both sides. The wire goes on for 30 past the via.
  Pad_rules pads(const Properties& properties) const {
    const std::array pad{
        grid.horiz ? ph::Rect{-20, -14, 20, 14}
          : ph::Rect{-14, -20, 14, 20}
    };
    return pad_rules(oracle(properties), grid, pad, 30);
  }
  ph::Signal_metal_rules oracle(const Properties& properties) const {
    ph::Technology tech;
    tech.manufacturing_grid = .002;
    auto& layer = tech.layers["M"];
    layer.width = .020;
    layer.direction = grid.horiz ? "HORIZONTAL" : "VERTICAL";
    layer.rules.loaded = true;
    layer.rules.spacing.push_back({.010, {}, {}});
    for (const auto& [name, text] : properties) {
      ph::add_lef58_metal_property(layer.rules, "LEF58_" + name, text);
    }
    return ph::Signal_metal_rules(tech, {}, nearest_windows);
  }
};
std::string broken(const Track_rules& rules) { return rules.broken.empty() ? "" : rules.broken.front(); }
}  // namespace
TEST(TrackRules, OrdinarySpacingBindsOnlyTheEndsOfOneTrack) {
  Try probe;
  for (const bool horiz : {true, false}) {
    probe.grid.horiz = horiz;
    const auto rules = probe({});
    EXPECT_EQ(rules.ends, 10);
    EXPECT_EQ(rules.facing, 0);
    EXPECT_EQ(rules.overlap, 1);
    EXPECT_EQ(rules.step, 0);
    EXPECT_TRUE(rules.level);
    EXPECT_TRUE(rules.broken.empty()) << broken(rules);
  }
  // Tracks nearer than a wire and the spacing: no line end changes that.
  probe.grid.pitch = 28;
  EXPECT_EQ(broken(probe({})), "metal spacing between a line end and a wire on the next track");
}
TEST(TrackRules, LineEndRulesOnOneTrack) {
  const Try probe;
  EXPECT_EQ(probe({
                      {"SPACING", "SPACING .030 ENDOFLINE .025 WITHIN .005 ;"}
  })
                .ends,
            30);
  EXPECT_EQ(probe({
                      {"SPACING", "SPACING .030 ENDOFLINE .025 WITHIN .005 ENDTOEND .042 ;"}
  })
                .ends,
            42);
  EXPECT_EQ(probe({
                      {"SPACING", "SPACING .029 ENDOFLINE .025 WITHIN .005 ;"}
  })
                .ends,
            30);  // on the grid
  EXPECT_EQ(probe({
                      {"SPACING", "SPACING .030 ENDOFLINE .020 WITHIN .005 ;"}
  })
                .ends,
            10);  // not for ends 20 wide
  EXPECT_EQ(probe({
                      {"SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH WRONGDIRECTION .000 WIDTH .000 .036 ;"}
  })
                .ends,
            36);
  EXPECT_EQ(probe({
                      {"EOLEXTENSIONSPACING", "EOLEXTENSIONSPACING .010 ENDOFLINE .025 EXTENSION .012 ;"}
  })
                .ends,
            34);
  // A rule for short wires only holds between two of them, or one and a long wire.
  Try short_wires;
  const std::vector<std::pair<std::string, std::string>> stub{
      {"SPACING", "SPACING .030 ENDOFLINE .025 WITHIN .005 MAXLENGTH .060 ;"}
  };
  EXPECT_EQ(short_wires(stub).ends, 30);
  short_wires.grid.shortest = 80;
  EXPECT_EQ(short_wires(stub).ends, 10);
}
TEST(TrackRules, EndsOnNeighbouringTracks) {
  Try probe;
  for (const bool horiz : {true, false}) {
    probe.grid.horiz = horiz;
    const auto corner = probe({
        {"CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH .000 SPACING .024 ;"}
    });
    EXPECT_EQ(corner.facing, 24);
    EXPECT_EQ(corner.overlap, 1);
    EXPECT_EQ(corner.step, 0);
    // The box around each end reaches 24 to the side, over the next wire: 10 back and 30 ahead no corner may lie in it.
    const auto box = probe({
        {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .010 .024 .030 CORNERONLY ;"}
    });
    EXPECT_EQ(box.ends, 30);
    EXPECT_EQ(box.facing, 30);
    EXPECT_EQ(box.overlap, 10);
    EXPECT_EQ(box.step, 30);
    EXPECT_FALSE(box.level);
    EXPECT_TRUE(box.broken.empty()) << broken(box);
    // Without a reach back, level ends only touch the box.
    EXPECT_TRUE(probe({
                          {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .000 .024 .030 CORNERONLY ;"}
    })
                    .level);
    // The box ends before the next wire.
    const auto narrow = probe({
        {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .010 .020 .030 CORNERONLY ;"}
    });
    EXPECT_EQ(narrow.facing, 0);
    EXPECT_EQ(narrow.step, 0);
    EXPECT_TRUE(narrow.level);
    // A wire that passes the end does not face it, one that ends in front of it does.
    const auto within = probe({
        {"SPACING", "SPACING .030 ENDOFLINE .025 WITHIN .022 ;"}
    });
    EXPECT_EQ(within.ends, 30);
    EXPECT_EQ(within.facing, 30);
    EXPECT_EQ(within.overlap, 1);
    EXPECT_EQ(within.step, 0);
    EXPECT_TRUE(within.broken.empty()) << broken(within);
    EXPECT_EQ(probe({
                        {"SPACING", "SPACING .030 ENDOFLINE .025 WITHIN .020 ;"}
    })
                  .facing,
              0);
  }
}
TEST(TrackRules, KeepoutThatEndsBetweenTwoUnits) {
  // Only a finer grid can tell that this box reaches the next wire. A checker that rounds to whole units leaves the wire alone.
  Try probe;
  const std::vector<std::pair<std::string, std::string>> rule{
      {"EOLKEEPOUT", "EOLKEEPOUT .0202 EXTENSION .010 .0202 .030 CORNERONLY ;"}
  };
  EXPECT_EQ(probe(rule).facing, 30);
  probe.nearest_windows = true;
  EXPECT_EQ(probe(rule).facing, 0);
  EXPECT_EQ(probe(rule).step, 0);
  EXPECT_EQ(probe(rule).ends, 30) << "the width of the ends it binds still rounds up";
}
TEST(TrackRules, PairsNoLineEndCanKeepAreNamed) {
  Try probe;
  const auto box = probe({
      {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .000 .022 .030 ;"}
  });
  EXPECT_EQ(box.ends, 30);
  ASSERT_EQ(box.broken.size(), 1u);
  EXPECT_EQ(broken(box), "LEF58 EOL keepout between a line end and a wire on the next track");
  EXPECT_EQ(box.facing, 0);
  // The gap to the second track is 60, and 100 to the third.
  const std::vector<std::pair<std::string, std::string>> near{
      {"SPACING", "SPACING .060 SAMEMASK ;"}
  },
      far{{"SPACING", "SPACING .064 SAMEMASK ;"}};
  EXPECT_TRUE(broken(probe(near)).ends_with("on the next track")) << "one mask for all tracks";
  probe.grid.masks = 2;
  EXPECT_TRUE(probe(near).broken.empty()) << broken(probe(near));
  EXPECT_EQ(probe(near).ends, 60) << "a track has one mask";
  EXPECT_TRUE(broken(probe(far)).ends_with(" between wires 2 tracks apart")) << broken(probe(far));
  probe.grid.masks = 3;
  EXPECT_TRUE(probe(far).broken.empty()) << broken(probe(far));
}
TEST(TrackRules, PadsThatStickOutBesideTheNextTrack) {
  Try probe;
  for (const bool horiz : {true, false}) {
    probe.grid.horiz = horiz;
    const auto plain = probe.pads({});
    EXPECT_FALSE(plain.line_end.any());
    EXPECT_FALSE(plain.pad.any());
    // Corners: the wire is 16 from the side of the pad, the next pad 12.
    const auto round = probe.pads({
        {"CORNERSPACING", "CORNERSPACING CONVEXCORNER CORNERTOCORNER WIDTH .000 SPACING .020 ;"}
    });
    EXPECT_EQ(round.line_end.apart, 12);
    EXPECT_EQ(round.line_end.overlap, 1);
    EXPECT_EQ(round.pad.apart, 16);
    EXPECT_EQ(round.pad.overlap, 1);
    EXPECT_TRUE(round.line_end.ok(0, 40, 52, 500));
    EXPECT_FALSE(round.line_end.ok(0, 40, 50, 500));
    EXPECT_FALSE(round.line_end.ok(0, 40, 40, 500));
    EXPECT_TRUE(round.line_end.ok(0, 40, 38, 500)) << "beside the pad";
    EXPECT_FALSE(round.line_end.ok(0, 40, -500, -10));
    // A box around the end of the wire, 10 back and 14 ahead, that reaches the pads of the next track and not the wires there.
    const Try::Properties box{
        {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .010 .018 .014 CORNERONLY ;"}
    };
    EXPECT_EQ(probe(box).facing, 0);
    EXPECT_EQ(probe.pads(box).line_end.apart, 14);
    EXPECT_EQ(probe.pads(box).line_end.overlap, 50) << "past the whole pad, whose far corners count too";
    EXPECT_FALSE(probe.pads(box).pad.any()) << "the end of a pad inside a wire is no line end";
    // One that forbids level ends of wires as well.
    const Try::Properties both{
        {"EOLKEEPOUT", "EOLKEEPOUT .025 EXTENSION .010 .024 .014 CORNERONLY ;"}
    };
    EXPECT_FALSE(probe(both).level);
    EXPECT_EQ(probe.pads(both).line_end.overlap, 50);
    // The pads are wide metal for this table, 16 are too few for the wires beside them.
    const Try::Properties wide{
        {"SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH .000 WIDTH .000 .010 WIDTH .024 .020 ;"}
    };
    EXPECT_EQ(probe(wide).facing, 0);
    EXPECT_EQ(probe.pads(wide).line_end.overlap, never_beside);
  }
  // Two pads 4 apart are too near for the ordinary spacing. The router knows that without this.
  probe.grid.pitch = 32;
  EXPECT_FALSE(probe.pads({}).pad.any());
  // Wires on these tracks break the rule wherever they are. The pads add nothing to that.
  const Try::Properties table{
      {"SPACINGTABLE", "SPACINGTABLE PARALLELRUNLENGTH .000 WIDTH .000 .016 ;"}
  };
  EXPECT_FALSE(probe(table).broken.empty());
  EXPECT_FALSE(probe.pads(table).line_end.any());
  // A rule that reaches from a pad over the next track.
  probe.grid.pitch = 40;
  EXPECT_TRUE(probe({
                        {"CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH .000 SPACING .058 ;"}
  })
                  .broken.empty());
  const auto far = probe.pads({
      {"CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH .000 SPACING .058 ;"}
  });
  ASSERT_EQ(far.broken.size(), 1u);
  EXPECT_EQ(far.broken.front(), "LEF58 convex corner spacing between a via pad and a wire 2 tracks apart");
  // The gap across two tracks is 56 from a pad to a wire, but only 52 between pads.
  const auto far_pads = probe.pads({
      {"CORNERSPACING", "CORNERSPACING CONVEXCORNER WIDTH .000 SPACING .054 ;"}
  });
  ASSERT_EQ(far_pads.broken.size(), 1u);
  EXPECT_EQ(far_pads.broken.front(), "LEF58 convex corner spacing between via pads 2 tracks apart");
}
TEST(TrackRules, LayerTheOracleRefusesGivesNoDistances) {
  const auto rules = Try{
  }({{"NEWRULE", "NEWRULE .1 ;"}});
  EXPECT_EQ(rules.ends, 0);
  EXPECT_EQ(rules.facing, 0);
  EXPECT_EQ(rules.step, 0);
  EXPECT_TRUE(rules.broken.empty());
}
}  // namespace livehd::routing
