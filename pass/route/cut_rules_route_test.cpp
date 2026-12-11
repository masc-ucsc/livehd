// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// LEF58 cut-class rules through the track router: a small design is routed on a synthetic technology
// (inou/lefdef/tests/data/cut_rules_toy.lef) and each test changes one rule of a cut layer, then checks which via
// the router connects the nets with, and that every net is connected without a finding of the routed-DEF check.
// The rules that depend on what is around a via are checked on the wires of the routed DEF.
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>

#include "gtest/gtest.h"
#include "inou/lefdef/physical.hpp"
#include "pass/route/route.hpp"
#include "pass/route/route_tech.hpp"

namespace {
namespace fs = std::filesystem;
namespace ph = livehd::physical;
using livehd::routing::Tech_stack;

std::string toy_lef() {
  std::ifstream in("inou/lefdef/tests/data/cut_rules_toy.lef");
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
// The technology with one piece of rule text replaced; the piece has to be there exactly once.
std::string with(std::string lef, const std::string& from, const std::string& to) {
  const auto at = lef.find(from);
  EXPECT_TRUE(at != std::string::npos && lef.find(from, at + 1) == std::string::npos) << from;
  if (at != std::string::npos) {
    lef.replace(at, from.size(), to);
  }
  return lef;
}
std::string write(const std::string& name, const std::string& body) {
  const char* dir = std::getenv("TEST_TMPDIR");
  const auto path = fs::path(dir ? dir : ".") / name;
  std::ofstream(path) << body;
  return path.string();
}
// A design on the four rows of the die: COMPONENTS and NETS records as given.
std::string def_of(const std::vector<std::string>& components, const std::vector<std::string>& nets) {
  std::ostringstream d;
  d << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN toy ;\nUNITS DISTANCE MICRONS 1000 ;\n"
    << "DIEAREA ( 0 0 ) ( 16000 12800 ) ;\n";
  for (int r = 0; r < 4; ++r) {
    d << "ROW ROW_" << r << " toy 0 " << r * 3200 << (r % 2 ? " FS" : " N") << " DO 40 BY 1 STEP 400 0 ;\n";
  }
  for (const auto& [layer, step] : std::vector<std::pair<std::string, int>>{
           {"M1", 400},
           {"M2", 400},
           {"M3", 400},
           {"M4", 800}
  }) {
    d << "TRACKS X 200 DO " << (16000 - 200) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
    d << "TRACKS Y 400 DO " << (12800 - 800) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
  }
  d << "COMPONENTS " << components.size() << " ;\n";
  for (const auto& component : components) {
    d << "- " << component << " ;\n";
  }
  d << "END COMPONENTS\nNETS " << nets.size() << " ;\n";
  for (const auto& net : nets) {
    d << "- " << net << " + USE SIGNAL ;\n";
  }
  d << "END NETS\nEND DESIGN\n";
  return d.str();
}
// Five cells in four rows and five nets that tie every signal pin: two of the nets have three pins.
std::string design() {
  return def_of({"u0 toy_inv + PLACED ( 800 0 ) N", "u1 toy_nand2 + PLACED ( 8000 0 ) N", "u2 toy_inv + PLACED ( 4000 3200 ) FS",
                 "u3 toy_nand2 + PLACED ( 10000 6400 ) N", "u4 toy_inv + PLACED ( 2000 9600 ) FS"},
                {"n0 ( u0 Y ) ( u1 A ) ( u3 A )", "n1 ( u1 Y ) ( u2 A )", "n2 ( u2 Y ) ( u3 B ) ( u4 A )", "n3 ( u3 Y ) ( u0 A )", "n4 ( u4 Y ) ( u1 B )"});
}
// The technology without the V2 via whose pad overhangs the cut on every side: the one left has no M3 beside its cut.
std::string lone_via_lef() {
  auto lef = toy_lef();
  const auto wide = lef.find("VIA VIA23_P DEFAULT"), end = lef.find("END VIA23_P");
  EXPECT_TRUE(wide != std::string::npos && end != std::string::npos);
  if (wide != std::string::npos && end != std::string::npos) {
    lef.erase(wide, end + std::string("END VIA23_P").size() - wide);
  }
  return lef;
}
Tech_stack stack_of(const std::string& name, const std::string& lef) {
  const auto tech = ph::read_lef({write(name + ".lef", lef)});
  return livehd::routing::derive_tech_stack(tech, 1000, [](const std::string&, bool) { return true; });
}
std::vector<std::string> vias_of(const Tech_stack& stack) {
  std::vector<std::string> out;
  for (const auto& cut : stack.cuts) {
    out.push_back(cut.via);
  }
  return out;
}
struct Routed {
  std::string def, stats;
  size_t nets = 0, connected = 0;
  std::map<std::string, int64_t> findings;
  // How many times the routed DEF places the via.
  int uses(const std::string& via) const {
    int n = 0;
    for (auto at = def.find(via); at != std::string::npos; at = def.find(via, at + 1)) {
      const char before = at ? def[at - 1] : ' ', after = at + via.size() < def.size() ? def[at + via.size()] : ' ';
      n += before == ' ' && (after == ' ' || after == '\n');
    }
    return n;
  }
  int64_t stat(const std::string& key) const {
    const auto at = stats.find("\"" + key + "\": ");
    return at == std::string::npos ? 0 : std::stoll(stats.substr(at + key.size() + 4));
  }
};
Routed route(const std::string& name, const std::string& lef, const std::string& def = design()) {
  livehd::routing::Frame request;
  request.lefs = {write(name + ".lef", lef)};
  request.input_def = write(name + ".def", def);
  request.output_def = write(name + "_out.def", "");
  ph::Floorplan parsed;
  const auto outcome = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), &parsed);
  Routed out;
  out.stats = outcome.stats;
  out.findings = outcome.findings;
  out.nets = parsed.nets.size();
  for (const auto& net : parsed.nets) {
    out.connected += !net.wires.empty();
  }
  std::ifstream in(request.output_def);
  out.def.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return out;
}
// The wires and vias of a routed DEF, read from its text: a second opinion on what the router says it did.
struct Layout {
  struct Wire {
    std::string layer;
    int xl, yl, xh, yh;  // the centre line, ends included
  };
  struct Via {
    std::string name;
    int x, y;
  };
  std::vector<Wire> wires;
  std::vector<Via> vias;
};
Layout layout_of(const std::string& def) {
  Layout out;
  std::istringstream in(def);
  for (std::string line; std::getline(in, line);) {
    std::istringstream words(line);
    std::string w, layer, via;
    words >> w;
    if (w == "+") {
      words >> w;
    }
    if (w != "ROUTED" && w != "NEW") {
      continue;
    }
    words >> layer;
    std::vector<std::array<int, 3>> points;  // x, y and the extension past the point
    while (words >> w) {
      if (w != "(") {
        via = w == ";" ? via : w;
        continue;
      }
      std::array<std::string, 3> field{"", "", "0"};
      for (size_t n = 0; words >> w && w != ")"; ++n) {
        field.at(n) = w;
      }
      const auto last = points.empty() ? std::array<int, 3>{} : points.back();
      points.push_back({field[0] == "*" ? last[0] : std::stoi(field[0]), field[1] == "*" ? last[1] : std::stoi(field[1]), std::stoi(field[2])});
    }
    if (!via.empty() && !points.empty()) {
      out.vias.push_back({via, points.back()[0], points.back()[1]});
    }
    if (points.size() == 2) {
      const auto& a = points[0];
      const auto& b = points[1];
      const bool along_x = a[1] == b[1];
      const int ea = a[along_x ? 0 : 1] <= b[along_x ? 0 : 1] ? a[2] : b[2], eb = a[2] + b[2] - ea;
      out.wires.push_back({layer, std::min(a[0], b[0]) - (along_x ? ea : 0), std::min(a[1], b[1]) - (along_x ? 0 : ea),
                           std::max(a[0], b[0]) + (along_x ? eb : 0), std::max(a[1], b[1]) + (along_x ? 0 : eb)});
    }
  }
  return out;
}
// How many (via, wire) pairs break a PARALLEL window on a vertical layer: a wire of `layer` on another track with an
// edge nearer than `within` to the cut of a `via`, and whose end is no further than `short_by` from the cut along
// the track. `width` is the wire's and `cut` the side of the square cut.
int wires_beside(const Layout& layout, const std::string& via, const std::string& layer, int width, int cut, int within, int short_by) {
  int found = 0;
  for (const auto& v : layout.vias) {
    for (const auto& s : layout.wires) {
      if (v.name != via || s.layer != layer || s.xl != s.xh || s.xl == v.x) {
        continue;
      }
      const int edge = std::abs(s.xl - v.x) - width / 2 - cut / 2;
      const int gap = std::max({0, s.yl - (v.y + cut / 2), (v.y - cut / 2) - s.yh});
      found += edge < within && gap <= short_by;
    }
  }
  return found;
}
std::string listed(const std::map<std::string, int64_t>& findings) {
  std::string out;
  for (const auto& [kind, count] : findings) {
    out += kind + "=" + std::to_string(count) + " ";
  }
  return out;
}
// Every net has wires, the router reports none failed, and the check of the written DEF finds nothing.
void expect_connected(const Routed& r) {
  EXPECT_EQ(r.nets, 5u);
  EXPECT_EQ(r.connected, r.nets) << r.stats;
  EXPECT_EQ(r.stat("nets_routed"), 5) << r.stats;
  EXPECT_EQ(r.stat("nets_failed"), 0) << r.stats;
  EXPECT_TRUE(r.findings.empty()) << listed(r.findings);
  EXPECT_EQ(r.stat("vias_V1"), 12) << "one pin via for each of the 12 signal pins";
  EXPECT_EQ(r.uses("VIA12"), 12);
}
}  // namespace

TEST(CutRulesRoute, EveryNetConnectsThroughTheViasTheRulesLeave) {
  const auto lef = toy_lef();
  const auto stack = stack_of("base", lef);
  // V2: a wire on the next M3 track is a neighbour within the PARALLEL distances, so the via needs the pad that
  // overhangs the cut on every side. V3: M4 asks two cuts from below, which only the bar class (CUTS 2) gives.
  EXPECT_EQ(vias_of(stack), (std::vector<std::string>{"VIA12", "VIA23_P", "VIA34_BAR"}));
  EXPECT_TRUE(stack.unused.empty()) << stack.blocked;
  EXPECT_TRUE(stack.notes.empty());
  EXPECT_EQ(stack.cuts.at(2).cuts, 2);
  const auto routed = route("base", lef);
  expect_connected(routed);
  EXPECT_EQ(routed.stat("cut_rules_not_enforced"), 0);
  EXPECT_GT(routed.stat("vias_V2"), 0);
  EXPECT_EQ(routed.uses("VIA23_P"), routed.stat("vias_V2"));
  EXPECT_EQ(routed.uses("VIA23"), 0);
  EXPECT_GT(routed.stat("vias_V3"), 0) << "the long nets cross on M4";
  EXPECT_EQ(routed.uses("VIA34_BAR"), routed.stat("vias_V3"));
  EXPECT_EQ(routed.uses("VIA34"), 0);
}

TEST(CutRulesRoute, ParallelEnclosureBindsOnlyWithinReachOfANeighbourWire) {
  // Metal of another net keeps the M3 spacing (0.14) from the landing, whose edge is the cut edge: no neighbour
  // wire can be "within" (closer than) 0.14, and the PARALLEL statement then asks nothing. The plain statement is
  // met by the via without side overhang, which is the one that takes less room. Past that distance the via that
  // meets the statement anywhere goes before the one that needs the tracks beside it empty.
  for (const auto& [within, via] : std::vector<std::pair<std::string, std::string>>{
           {"WITHIN 0.10 0.14",   "VIA23"},
           {"WITHIN 0.10 0.15", "VIA23_P"},
           {"WITHIN 0.02 0.04",   "VIA23"}
  }) {
    const auto name = "parallel_" + within.substr(within.size() - 2);
    const auto lef = with(toy_lef(), "WITHIN 0.20 0.45", within);
    EXPECT_EQ(vias_of(stack_of(name, lef)).at(1), via) << within;
    const auto routed = route(name, lef);
    expect_connected(routed);
    EXPECT_EQ(routed.uses(via), routed.stat("vias_V2")) << within;
    EXPECT_EQ(routed.uses(via == "VIA23" ? "VIA23_P" : "VIA23"), 0) << within;
  }
}

// The PARALLEL statement of V2 asks M3 on every side of a cut that has a neighbour wire in its window. A via without
// that metal is legal where the window is empty, and whether it is depends on the wires around each via: the router
// keeps the via and keeps the window empty.
const char* const v2_parallel = "ENCLOSURE CUTCLASS SQ ABOVE 0.05 0.05 PARALLEL 0.00 -0.10 WITHIN 0.20 0.45 BELOWENCLOSURE 0.20 ;";

TEST(CutRulesRoute, ViaShortOfAParallelEnclosureKeepsTheWiresBesideItAway) {
  const auto lef = lone_via_lef();
  const auto stack = stack_of("keep", lef);
  EXPECT_EQ(vias_of(stack), (std::vector<std::string>{"VIA12", "VIA23", "VIA34_BAR"}));
  EXPECT_TRUE(stack.unused.empty()) << stack.blocked;
  EXPECT_TRUE(stack.notes.empty()) << "the condition is enforced, not waived";
  // From the via centre: the half cut and the 0.45 a neighbour's edge has to stay beyond, and along the track the
  // half cut and the 0.10 by which a neighbour may end short of the cut and still count.
  const auto& v2 = stack.cuts.at(1);
  EXPECT_EQ(v2.upper_keep_across, 70 + 450);
  EXPECT_EQ(v2.upper_keep_along, 70 + 100);
  EXPECT_EQ(v2.lower_keep_across, 0) << "the statement is for the metal above";
  EXPECT_FALSE(stack.cuts.at(0).keeps_neighbours_away());
  EXPECT_FALSE(stack.cuts.at(2).keeps_neighbours_away());

  const auto routed = route("keep", lef);
  expect_connected(routed);
  EXPECT_EQ(routed.stat("cut_rules_not_enforced"), 0);
  EXPECT_GT(routed.stat("vias_V2"), 0);
  EXPECT_EQ(routed.uses("VIA23"), routed.stat("vias_V2"));
  EXPECT_NE(routed.stats.find("\"vias_beside_wire_V2\": 0"), std::string::npos) << "the router's own count of vias with a wire in the window";
  // A wire on the next M3 track has its edge 0.26 from the cut: inside the window. None is there.
  EXPECT_EQ(wires_beside(layout_of(routed.def), "VIA23", "M3", 140, 140, 450, 100), 0);

  // The same nets without the statement: the router then runs wires beside its vias, so it is the rule that parted them.
  const auto unruled = route("keep_unruled", with(lef, v2_parallel, ""));
  expect_connected(unruled);
  EXPECT_EQ(unruled.stats.find("vias_beside_wire_V2"), std::string::npos);
  EXPECT_GT(wires_beside(layout_of(unruled.def), "VIA23", "M3", 140, 140, 450, 100), 0);
  EXPECT_NE(unruled.def, routed.def);
}

TEST(CutRulesRoute, ParallelWindowTheNextTrackIsOutsideOfAsksNothing) {
  // The tracks come with the design. With the M3 tracks 0.40 apart the nearest wire of another track is 0.26 from a
  // cut: a window that ends there is never entered, and the layout is the one routed without the statement.
  const auto unruled = route("window_unruled", with(lone_via_lef(), v2_parallel, ""));
  const auto outside = route("window_outside", with(lone_via_lef(), "WITHIN 0.20 0.45", "WITHIN 0.10 0.26"));
  expect_connected(outside);
  EXPECT_EQ(outside.stat("via_keep_never_binds_V2"), 1);
  EXPECT_EQ(outside.stats.find("vias_beside_wire_V2"), std::string::npos);
  EXPECT_EQ(outside.def, unruled.def);
  // One grid step wider and the next track is in it.
  const auto inside = route("window_inside", with(lone_via_lef(), "WITHIN 0.20 0.45", "WITHIN 0.10 0.265"));
  expect_connected(inside);
  EXPECT_EQ(inside.stat("via_keep_never_binds_V2"), 0);
  EXPECT_NE(inside.stats.find("\"vias_beside_wire_V2\": 0"), std::string::npos);
  EXPECT_EQ(wires_beside(layout_of(inside.def), "VIA23", "M3", 140, 140, 265, 100), 0);
  EXPECT_GT(wires_beside(layout_of(unruled.def), "VIA23", "M3", 140, 140, 265, 100), 0);
}

TEST(CutRulesRoute, NetWithNoOtherWireNearRoutesOnTheViaShortOfTheParallelEnclosure) {
  // One net between two cells in opposite corners: no wire can be beside its vias, so the statement binds none of
  // them and the via it would rule out next to a neighbour carries the net.
  const auto routed
      = route("keep_one_net", lone_via_lef(), def_of({"a toy_inv + PLACED ( 1200 0 ) N", "b toy_inv + PLACED ( 12000 9600 ) FS"}, {"only ( a Y ) ( b A )"}));
  EXPECT_EQ(routed.nets, 1u);
  EXPECT_EQ(routed.connected, 1u) << routed.stats;
  EXPECT_EQ(routed.stat("nets_routed"), 1) << routed.stats;
  EXPECT_EQ(routed.stat("nets_failed"), 0) << routed.stats;
  EXPECT_TRUE(routed.findings.empty()) << listed(routed.findings);
  EXPECT_GT(routed.stat("vias_V2"), 0);
  EXPECT_EQ(routed.uses("VIA23"), routed.stat("vias_V2"));
  EXPECT_NE(routed.stats.find("\"vias_beside_wire_V2\": 0"), std::string::npos);
  EXPECT_EQ(wires_beside(layout_of(routed.def), "VIA23", "M3", 140, 140, 450, 100), 0);
}

TEST(CutRulesRoute, OrientAndCutsOfTheClassDecideWhetherTheTopMetalIsReached) {
  struct Case {
    const char* name;
    std::string from, to, blocked;
  };
  for (const auto& c : {
           // The bar of VIA34_BAR is upright: against a class that only allows the long side along x.
           Case{"orient", "CUTS 2 ORIENT VERTICAL", "CUTS 2 ORIENT HORIZONTAL",                     "ORIENT"},
           // One cut of the class counts as one: M4 still asks two from below.
           Case{  "cuts", "CUTS 2 ORIENT VERTICAL",   "CUTS 1 ORIENT VERTICAL", "MINIMUMCUT requires 2 cuts"}
  }) {
    const auto lef = with(toy_lef(), c.from, c.to);
    const auto stack = stack_of(c.name, lef);
    EXPECT_EQ(vias_of(stack), (std::vector<std::string>{"VIA12", "VIA23_P"})) << c.name;
    EXPECT_EQ(stack.unused, (std::vector<std::string>{"M4"})) << c.name;
    EXPECT_NE(stack.blocked.find(c.blocked), std::string::npos) << stack.blocked;
    // The nets still connect, on the two layers that are left.
    const auto routed = route(c.name, lef);
    expect_connected(routed);
    EXPECT_EQ(routed.stat("vias_V3"), 0) << c.name;
    EXPECT_EQ(routed.uses("VIA34") + routed.uses("VIA34_BAR"), 0) << c.name;
    EXPECT_EQ(routed.stat("layers_unused_for_via_pads"), 1) << c.name;
  }
  // Without the MINIMUMCUT of M4 a one-cut class reaches it again.
  const auto lef = with(with(toy_lef(), "CUTS 2 ORIENT VERTICAL", "CUTS 1 ORIENT VERTICAL"), "  MINIMUMCUT 2 WIDTH 0.20 FROMBELOW ;\n", "");
  EXPECT_EQ(stack_of("one_cut", lef).cuts.size(), 3u);
  const auto routed = route("one_cut", lef);
  expect_connected(routed);
  EXPECT_GT(routed.stat("vias_V3"), 0);
}

TEST(CutRulesRoute, WidthGroupOfTheEnclosureLengthensTheWireOverTheVia) {
  // M4 is 0.28 wide. At WIDTH 0.28 the group binds it and replaces the statement without WIDTH: the wire runs
  // 0.06 past the side of the cut (0.07 from the centre). One cut never earns EXCEPTEXTRACUT.
  const auto base = stack_of("width", toy_lef());
  EXPECT_EQ(base.cuts.at(2).upper_reach, 130);
  EXPECT_EQ(base.layers.at(2).ext, 130);
  // A group for wider metal leaves the statement without WIDTH (0.03), which the pad of the via already gives.
  const auto lef = with(toy_lef(), "WIDTH 0.28 EXCEPTEXTRACUT 0.30", "WIDTH 0.30 EXCEPTEXTRACUT 0.30");
  const auto narrow = stack_of("width_above", lef);
  EXPECT_EQ(narrow.cuts.at(2).upper_reach, 0);
  EXPECT_EQ(narrow.layers.at(2).ext, 100);
  const auto long_wires = route("width", toy_lef()), short_wires = route("width_above", lef);
  expect_connected(long_wires);
  expect_connected(short_wires);
  // Same routes, and every M4 wire end is 0.03 longer under the larger enclosure.
  ASSERT_EQ(long_wires.stat("vias_V3"), short_wires.stat("vias_V3"));
  EXPECT_EQ(long_wires.stat("wl_M4") - short_wires.stat("wl_M4"), 30 * long_wires.stat("vias_V3"));
}

TEST(CutRulesRoute, SpacingTableWithAParallelRunHeaderKeepsTheCutsApart) {
  EXPECT_EQ(stack_of("table", toy_lef()).cuts.at(0).space, 160);
  // Pins A and B of the two-input cell are on neighbouring tracks, 0.26 between their cuts side by side: with a
  // larger entry the two pin vias cannot share an M2 track, and the nets still connect.
  const auto lef = with(toy_lef(), "CUTCLASS SQ SQ 0.14 0.16 ;", "CUTCLASS SQ SQ 0.14 0.30 ;");
  EXPECT_EQ(stack_of("table_wide", lef).cuts.at(0).space, 300);
  expect_connected(route("table_wide", lef));
  // A table against another cut layer has no model: the technology is refused with the statement, not half read.
  try {
    route("table_layer", with(toy_lef(), "SPACINGTABLE PRL 0 MAXXY CUTCLASS SQ SQ 0.14 0.16 ;", "SPACINGTABLE DEFAULT 0.14 LAYER V0 CUTCLASS SQ SQ - - ;"));
    ADD_FAILURE() << "routed with a cut spacing table it cannot bound";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("between two cut layers"), std::string::npos) << e.what();
  }
}

TEST(CutRulesRoute, MaxSpacingCountsTheViasWithoutACutInReach) {
  // Both V2 vias are of the one class the rule binds, so the router keeps its via and counts. Cuts on neighbouring
  // tracks are 0.26 apart at the least: none is within 0.20 of another, and all are within 100.
  const auto alone = [&](const char* name, const char* spacing) {
    const auto lef = with(toy_lef(), "END V2\n", std::string("  PROPERTY LEF58_MAXSPACING \"MAXSPACING ") + spacing + " CUTCLASS SQ ;\" ;\nEND V2\n");
    EXPECT_EQ(stack_of(name, lef).notes.size(), 1u);
    const auto routed = route(name, lef);
    expect_connected(routed);
    EXPECT_EQ(routed.stat("cut_rules_not_enforced"), 1);
    return std::pair{routed.stat("vias_alone_V2"), routed.stat("vias_V2")};
  };
  const auto near = alone("maxspacing_near", "0.20"), far = alone("maxspacing_far", "100");
  EXPECT_GT(near.second, 0);
  EXPECT_EQ(near.first, near.second);
  EXPECT_EQ(far.first, 0);
}
