// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// LEF58 cut-class rules through the track router: a small design is routed on a synthetic technology
// (inou/lefdef/tests/data/cut_rules_toy.lef) and each test changes one rule of a cut layer, then checks which via
// the router connects the nets with, and that every net is connected without a finding of the routed-DEF check.
// The rules that depend on what is around a via are checked on the wires and vias of the routed DEF.
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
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
    std::string net;
  };
  std::vector<Wire> wires;
  std::vector<Via> vias;
};
Layout layout_of(const std::string& def) {
  Layout out;
  std::istringstream in(def);
  std::string net;
  for (std::string line; std::getline(in, line);) {
    std::istringstream words(line);
    std::string w, layer, via;
    words >> w;
    if (w == "-") {  // the record of a net (or of a component, before the nets)
      words >> net;
      continue;
    }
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
      out.vias.push_back({via, points.back()[0], points.back()[1], net});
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
// How many pairs of a V2 cut and a V1 cut of the routed vias a rule calls too near. The rule is written here by hand,
// on what the DEF says: whether the two vias are of one net, and how far apart their centres are along x and along
// y. Both cuts are squares of 140.
using Too_near = std::function<bool(bool one_net, int dx, int dy)>;
int cut_pairs(const Layout& layout, const Too_near& too_near) {
  int found = 0;
  for (const auto& upper : layout.vias) {
    for (const auto& lower : layout.vias) {
      found += upper.name.starts_with("VIA23") && lower.name == "VIA12"
               && too_near(upper.net == lower.net, std::abs(upper.x - lower.x), std::abs(upper.y - lower.y));
    }
  }
  return found;
}
// The gap between the nearest edges of the two cuts, corner to corner when they do not face each other.
double edge_gap(int dx, int dy) { return std::hypot(std::max(0, dx - 140), std::max(0, dy - 140)); }
bool facing(int dx, int dy) { return dx < 140 || dy < 140; }
bool stacked(int dx, int dy) { return dx == 0 && dy == 0; }
// Twenty-four cells and nets on the four rows: enough that vias of different nets land on neighbouring tracks of
// the two lower cut layers, and vias of one net on each other.
std::string dense_design() {
  return def_of({"c0 toy_nand2 + PLACED ( 400 0 ) N",       "c1 toy_inv + PLACED ( 2000 0 ) N",       "c2 toy_inv + PLACED ( 3600 0 ) N",
                 "c3 toy_nand2 + PLACED ( 5600 0 ) N",      "c4 toy_inv + PLACED ( 7600 0 ) N",       "c5 toy_nand2 + PLACED ( 8800 0 ) N",
                 "c6 toy_inv + PLACED ( 0 3200 ) FS",       "c7 toy_nand2 + PLACED ( 1200 3200 ) FS", "c8 toy_inv + PLACED ( 3600 3200 ) FS",
                 "c9 toy_inv + PLACED ( 5600 3200 ) FS",    "c10 toy_inv + PLACED ( 7600 3200 ) FS",  "c11 toy_inv + PLACED ( 9200 3200 ) FS",
                 "c12 toy_inv + PLACED ( 800 6400 ) N",     "c13 toy_nand2 + PLACED ( 2400 6400 ) N", "c14 toy_inv + PLACED ( 4000 6400 ) N",
                 "c15 toy_nand2 + PLACED ( 6000 6400 ) N",  "c16 toy_inv + PLACED ( 8400 6400 ) N",   "c17 toy_inv + PLACED ( 10400 6400 ) N",
                 "c18 toy_inv + PLACED ( 0 9600 ) FS",      "c19 toy_inv + PLACED ( 1200 9600 ) FS",  "c20 toy_inv + PLACED ( 3200 9600 ) FS",
                 "c21 toy_nand2 + PLACED ( 4400 9600 ) FS", "c22 toy_inv + PLACED ( 6000 9600 ) FS",  "c23 toy_inv + PLACED ( 8000 9600 ) FS"},
                {"n0 ( c0 Y ) ( c8 A ) ( c22 A )", "n1 ( c1 Y ) ( c3 A ) ( c0 A )",  "n2 ( c2 Y ) ( c5 A ) ( c9 A )",   "n3 ( c3 Y ) ( c4 A ) ( c6 A )",
                 "n4 ( c4 Y ) ( c5 B ) ( c3 B )",  "n5 ( c5 Y ) ( c0 B ) ( c20 A )", "n6 ( c6 Y ) ( c23 A ) ( c15 A )", "n7 ( c7 Y ) ( c7 B )",
                 "n8 ( c8 Y ) ( c7 A )",           "n9 ( c9 Y ) ( c19 A )",          "n10 ( c10 Y ) ( c10 A )",         "n11 ( c11 Y ) ( c17 A )",
                 "n12 ( c12 Y ) ( c2 A )",         "n13 ( c13 Y ) ( c21 A )",        "n14 ( c14 Y ) ( c16 A )",         "n15 ( c15 Y ) ( c14 A )",
                 "n16 ( c16 Y ) ( c21 B )",        "n17 ( c17 Y ) ( c13 A )",        "n18 ( c18 Y ) ( c1 A )",          "n19 ( c19 Y ) ( c18 A )",
                 "n20 ( c20 Y ) ( c11 A )",        "n21 ( c21 Y ) ( c12 A )",        "n22 ( c22 Y ) ( c13 B )",         "n23 ( c23 Y ) ( c15 B )"});
}
// The technology with one more statement in the V2 layer, the rule against the V1 cuts.
std::string v2_against_v1(const std::string& statement) { return with(toy_lef(), "END V2\n", "  " + statement + "\nEND V2\n"); }
std::string v2_table(const std::string& table) { return v2_against_v1("PROPERTY LEF58_SPACINGTABLE \"" + table + "\" ;"); }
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
// The dense design routed whole, with nothing for the check of the written DEF to find.
void expect_dense_routed(const Routed& r) {
  EXPECT_EQ(r.nets, 24u);
  EXPECT_EQ(r.connected, r.nets) << r.stats;
  EXPECT_EQ(r.stat("nets_routed"), 24) << r.stats;
  EXPECT_EQ(r.stat("nets_failed"), 0) << r.stats;
  EXPECT_TRUE(r.findings.empty()) << listed(r.findings);
  EXPECT_EQ(r.uses("VIA12"), 55) << "one pin via for each of the 55 signal pins";
}
// What the check of a routed DEF finds in it under a technology: the count of each kind.
std::map<std::string, int64_t> verified(const std::string& name, const std::string& lef, const std::string& routed_def) {
  livehd::routing::Frame request;
  request.lefs = {write(name + "_check.lef", lef)};
  request.input_def = write(name + "_check.def", routed_def);
  const auto outcome = livehd::routing::verify_frame(request, livehd::routing::parse_settings({"--verify"}));
  std::map<std::string, int64_t> kinds;
  for (const auto& finding : outcome.verify_findings) {
    ++kinds[finding.kind];
  }
  return kinds;
}
// The dense design routed without and with a rule of V2 against V1: the rule has pairs to remove in the first
// layout, none is left in the second, and the check of the first layout under the rule finds exactly those pairs.
Routed expect_rule_kept(const std::string& name, const std::string& lef, const Too_near& too_near) {
  const auto plain = route(name + "_plain", toy_lef(), dense_design());
  expect_dense_routed(plain);
  EXPECT_EQ(plain.stat("cut_layer_spacing_rules"), 0);
  const int loose = cut_pairs(layout_of(plain.def), too_near);
  EXPECT_GT(loose, 0) << "without the rule the layout has to break it, or the rule is not tested";
  const auto found = verified(name, lef, plain.def);
  EXPECT_EQ(found, (std::map<std::string, int64_t>{
                       {"cut-layer-spacing", loose}
  }))
      << "the check of the routed DEF counts the same pairs";
  const auto routed = route(name, lef, dense_design());
  expect_dense_routed(routed);
  EXPECT_EQ(routed.stat("cut_layer_spacing_rules"), 1);
  EXPECT_EQ(cut_pairs(layout_of(routed.def), too_near), 0);
  EXPECT_EQ(routed.stat("vias_near_lower_cut_V2"), 0);
  EXPECT_EQ(routed.stat("verify_cut_layer_spacing"), 0);
  EXPECT_EQ(routed.stat("cut_rules_not_enforced"), 0);
  return routed;
}
}  // namespace

TEST(CutRulesRoute, MinimumLengthWithCutExtendsAndVerifiesTheWrittenDef) {
  auto lef = with(toy_lef(), "END PROPERTYDEFINITIONS", "  LAYER LEF58_MINLENGTHWITHCUT STRING ;\nEND PROPERTYDEFINITIONS");
  lef = with(lef, "END M2\n", R"(  PROPERTY LEF58_MINLENGTHWITHCUT "MINLENGTHWITHCUT .255 CUTCLASSLIST BAR SQ FROMBELOW ;" ;
END M2
)");
  const auto plain = route("length_plain", toy_lef());
  expect_connected(plain);
  auto failures = verified("length_plain", lef, plain.def);
  EXPECT_GT(failures["min-length-with-cut"], 0) << listed(failures);
  const auto routed = route("length_extended", lef);
  expect_connected(routed);
  EXPECT_EQ(routed.stat("verify_min_length_with_cut"), 0);
  EXPECT_TRUE(verified("length_extended", lef, routed.def).empty());
}

TEST(CutRulesRoute, MetalEnclosureWithEolLengthensWiresInTheWrittenDef) {
  auto lef = with(toy_lef(), "END PROPERTYDEFINITIONS", "  LAYER LEF58_ENCLOSUREWITHEOL STRING ;\nEND PROPERTYDEFINITIONS");
  lef = with(lef, "END M2\n", R"(  PROPERTY LEF58_ENCLOSUREWITHEOL "ENCLOSUREWITHEOL .145 CUTCLASS SQ FROMBELOW ENCLOSURESPACING .10 .060 ;" ;
END M2
)");
  const auto plain = route("eol_plain", toy_lef());
  expect_connected(plain);
  auto failures = verified("eol_plain", lef, plain.def);
  EXPECT_GT(failures["enclosure-with-eol"], 0) << listed(failures);
  const auto routed = route("eol_extended", lef);
  expect_connected(routed);
  EXPECT_EQ(routed.stat("verify_enclosure_with_eol"), 0);
  EXPECT_TRUE(verified("eol_extended", lef, routed.def).empty());
}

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

TEST(CutRulesRoute, Lef58MinimumCutSelectsTheViaByClass) {
  const auto base = with(toy_lef(), "END PROPERTYDEFINITIONS", "  LAYER LEF58_MINIMUMCUT STRING ;\nEND PROPERTYDEFINITIONS");
  const auto lef
      = with(base, "MINIMUMCUT 2 WIDTH 0.20 FROMBELOW ;", R"(PROPERTY LEF58_MINIMUMCUT "MINIMUMCUT CUTCLASS SQ 3 CUTCLASS BAR 2 WIDTH 0.20 FROMBELOW ;" ;)");
  const auto stack = stack_of("minimum_class", lef);
  ASSERT_EQ(stack.cuts.size(), 3u) << stack.blocked;
  EXPECT_EQ(stack.cuts.back().via, "VIA34_BAR");
  const auto routed = route("minimum_class", lef);
  expect_connected(routed);
  EXPECT_GT(routed.uses("VIA34_BAR"), 0);
  EXPECT_EQ(routed.uses("VIA34"), 0);
  const auto blocked = stack_of("minimum_class_blocked", with(lef, "CUTCLASS BAR 2 WIDTH", "CUTCLASS BAR 3 WIDTH"));
  EXPECT_EQ(blocked.cuts.size(), 2u);
  EXPECT_TRUE(blocked.blocked.contains("MINIMUMCUT requires 3 cuts")) << blocked.blocked;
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
}

// Inter-layer cut spacing: a rule of the V2 layer against the V1 cuts. Tracks are 0.40 apart and the cuts 0.14
// wide, so two cuts on neighbouring tracks are 0.26 apart side by side and 0.37 corner to corner.
TEST(CutRulesRoute, InterLayerTableKeepsTheViasOfOtherNetsOffTheCutsBelow) {
  const auto lef = v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ SQ 0.20 0.30 ;");
  const auto below = stack_of("cross_table", lef).cuts.at(1).below;
  ASSERT_TRUE(below.other_nets);
  EXPECT_EQ(below.other_nets->apart, 200);
  EXPECT_EQ(below.other_nets->beside, 300);
  EXPECT_FALSE(below.same_net);
  // Cuts that face each other keep 0.30, which the next track does not give; corner to corner 0.20 is asked.
  const auto routed
      = expect_rule_kept("cross_table", lef, [](bool one_net, int dx, int dy) { return !one_net && edge_gap(dx, dy) < (facing(dx, dy) ? 300 : 200); });
  // The rule says nothing of the cuts of one net: its vias still sit on each other.
  EXPECT_GT(cut_pairs(layout_of(routed.def), [](bool one_net, int dx, int dy) { return one_net && stacked(dx, dy); }), 0);
  // The first spacing alone, wide enough to reach the next track corner to corner.
  expect_rule_kept("cross_apart", v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ SQ 0.40 0.20 ;"),
                   [](bool one_net, int dx, int dy) { return !one_net && edge_gap(dx, dy) < (facing(dx, dy) ? 200 : 400); });
}

TEST(CutRulesRoute, InterLayerSpacingTheNextTrackIsOutsideOfChangesNothing) {
  // 0.26 between two cuts side by side is what neighbouring tracks give: the rule is kept by every layout.
  const auto plain = route("cross_none", toy_lef(), dense_design());
  const auto lef = v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ SQ 0.10 0.26 ;");
  const auto routed = route("cross_loose", lef, dense_design());
  expect_dense_routed(routed);
  EXPECT_EQ(routed.stat("cut_layer_spacing_rules"), 1);
  EXPECT_EQ(routed.def, plain.def);
  EXPECT_TRUE(verified("cross_loose", lef, plain.def).empty());
  // One more database unit and the next track is too near.
  EXPECT_GT(verified("cross_tight", v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ SQ 0.10 0.261 ;"), plain.def)["cut-layer-spacing"], 0);
}

TEST(CutRulesRoute, InterLayerCentreSpacingKeepsTheCutCentresApart) {
  // 0.45 between the centres: more than one track (0.40), less than the diagonal of two (0.57).
  expect_rule_kept("cross_centres", v2_table("SPACINGTABLE CENTERSPACING LAYER V1 CUTCLASS SQ SQ 0.45 ;"),
                   [](bool one_net, int dx, int dy) { return !one_net && std::hypot(dx, dy) < 450; });
}

TEST(CutRulesRoute, InterLayerSameNetRuleLetsTheViasOfANetStackUnlessNoStack) {
  const Too_near own_stacked = [](bool one_net, int dx, int dy) { return one_net && stacked(dx, dy); };
  // SAMENET: the vias of a net sit on each other or keep the spacing; the vias of other nets are not its business.
  auto routed = expect_rule_kept("cross_samenet", v2_table("SPACINGTABLE SAMENET LAYER V1 CUTCLASS SQ SQ 0.30 0.30 ;"),
                                 [](bool one_net, int dx, int dy) { return one_net && !stacked(dx, dy) && edge_gap(dx, dy) < 300; });
  EXPECT_GT(cut_pairs(layout_of(routed.def), own_stacked), 0);
  EXPECT_GT(cut_pairs(layout_of(routed.def), [](bool one_net, int dx, int dy) { return !one_net && edge_gap(dx, dy) < 300; }), 0);
  const auto below = stack_of("cross_samenet", v2_table("SPACINGTABLE SAMENET LAYER V1 CUTCLASS SQ SQ 0.30 0.30 ;")).cuts.at(1).below;
  EXPECT_FALSE(below.other_nets);
  EXPECT_TRUE(below.stack);
  // NOSTACK: no via of a net over another of it. Every net still connects, on vias a track apart.
  routed = expect_rule_kept("cross_nostack", v2_table("SPACINGTABLE SAMENET LAYER V1 NOSTACK CUTCLASS SQ SQ 0.10 0.10 ;"),
                            [](bool one_net, int dx, int dy) { return one_net && (stacked(dx, dy) || edge_gap(dx, dy) < 100); });
  EXPECT_EQ(cut_pairs(layout_of(routed.def), own_stacked), 0);
}

TEST(CutRulesRoute, FixedSupplyViasKeepTheirNetNamesAndSpacing) {
  livehd::routing::Frame request;
  request.lefs = {write("supplies.lef", v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ SQ 0.16 0.30 ;"))};
  const std::string rails = R"(SPECIALNETS 2 ;
- feed + USE POWER + FIXED M1 140 ( 1800 3600 ) VIA12 ;
- sink + USE GROUND + FIXED M2 140 ( 2200 3600 ) VIA23_P ;
END SPECIALNETS
NETS 0 ;)";
  const auto verify = [&](const std::string& wiring) {
    request.input_def = write("supplies.def", with(def_of({}, {}), "NETS 0 ;", wiring));
    return livehd::routing::verify_frame(request, {});
  };
  const auto result = verify(rails);
  ASSERT_EQ(result.verify_findings.size(), 1u) << listed(result.findings);
  const auto& f = result.verify_findings.front();
  EXPECT_EQ(f.kind, "cut-layer-spacing");
  EXPECT_EQ(f.layer, "V2");
  EXPECT_EQ(f.nets, "sink feed");
  EXPECT_TRUE(verify(with(rails, "2200", "2600")).verify_findings.empty());
}

TEST(CutRulesRoute, StackLimitRestrictsOnlyTransitionsInRange) {
  const auto limited = with(toy_lef(), "END M4", "END M4\nMAXVIASTACK 1 RANGE M1 M3 ;");
  const auto stack = stack_of("limit", limited);
  ASSERT_EQ(stack.cuts.size(), 3u);
  EXPECT_FALSE(stack.cuts[1].below.stack);
  EXPECT_TRUE(stack.cuts[2].below.stack);
  EXPECT_TRUE(stack.cuts[1].below.violated({0, 0, 140, 140}, {139, 139, 279, 279}, true));
  EXPECT_FALSE(stack.cuts[1].below.violated({0, 0, 140, 140}, {140, 139, 280, 279}, true));
  const auto routed = route("limit_route", limited);
  expect_connected(routed);
  EXPECT_EQ(cut_pairs(layout_of(routed.def), [](bool same, int dx, int dy) { return same && stacked(dx, dy); }), 0);
  EXPECT_THROW(stack_of("bad_limit", with(limited, "RANGE M1 M3", "RANGE M3 M1")), std::runtime_error);
}

TEST(CutRulesRoute, InterLayerClassicSpacingBindsEveryPairAndStacksOnlyWithStack) {
  const Too_near own_stacked = [](bool one_net, int dx, int dy) { return one_net && stacked(dx, dy); };
  // SPACING 0.30 LAYER V1: the cuts of every two vias, of one net too, and they do not sit on each other.
  auto routed = expect_rule_kept("cross_classic", v2_against_v1("SPACING 0.30 LAYER V1 ;"), [](bool, int dx, int dy) { return edge_gap(dx, dy) < 300; });
  EXPECT_EQ(cut_pairs(layout_of(routed.def), own_stacked), 0);
  // ... STACK: the vias of a net may sit on each other, and keep the spacing otherwise.
  routed = expect_rule_kept("cross_classic_stack", v2_against_v1("SPACING 0.30 LAYER V1 STACK ;"),
                            [](bool one_net, int dx, int dy) { return !(one_net && stacked(dx, dy)) && edge_gap(dx, dy) < 300; });
  EXPECT_GT(cut_pairs(layout_of(routed.def), own_stacked), 0);
  // SAMENET ... STACK alone: only the vias of one net.
  routed = expect_rule_kept("cross_classic_samenet", v2_against_v1("SPACING 0.30 SAMENET LAYER V1 STACK ;"),
                            [](bool one_net, int dx, int dy) { return one_net && !stacked(dx, dy) && edge_gap(dx, dy) < 300; });
  EXPECT_GT(cut_pairs(layout_of(routed.def), own_stacked), 0);
}

TEST(CutRulesRoute, InterLayerRuleTheRouterCannotPlaceIsRefusedOrReported) {
  const auto refused = [](const std::string& name, const std::string& lef, const char* why) {
    try {
      route(name, lef);
      ADD_FAILURE() << "routed with " << why;
    } catch (const std::runtime_error& e) {
      EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
    }
  };
  // A table names the cut layer right below: not one further down, a metal, or a layer the technology does not have.
  const auto v3_table = [](const std::string& table) { return with(toy_lef(), "END V3\n", "  PROPERTY LEF58_SPACINGTABLE \"" + table + "\" ;\nEND V3\n"); };
  refused("cross_far", v3_table("SPACINGTABLE LAYER V1 CUTCLASS SQ BAR SQ 0.20 0.30 0.20 0.30 ;"),
          "V3 has a spacing table against V1, which is not the cut layer below it");
  refused("cross_metal", v2_table("SPACINGTABLE LAYER M2 CUTCLASS SQ SQ 0.20 0.30 ;"), "V2 has a spacing table against M2, which is not a cut layer");
  refused("cross_unknown", with(toy_lef(), "SPACINGTABLE PRL 0 MAXXY CUTCLASS SQ SQ 0.14 0.16 ;", "SPACINGTABLE DEFAULT 0.14 LAYER V0 CUTCLASS SQ SQ - - ;"),
          "V1 has a spacing table against V0, which is not a cut layer");
  // A row names a class of the layer below, and NOSTACK is a rule for the cuts of one net.
  refused("cross_class", v2_table("SPACINGTABLE LAYER V1 CUTCLASS SQ BAR 0.20 0.30 ;"), "names the cut class BAR, which V1 does not have");
  refused("cross_nostack_plain", v2_table("SPACINGTABLE LAYER V1 NOSTACK CUTCLASS SQ SQ 0.20 0.30 ;"), "NOSTACK needs SAMENET or SAMEMETAL");
  // WARNING: a classic rule against a metal is not enforced. The stack says so and the router counts it.
  const auto lef = v2_against_v1("SPACING 0.30 LAYER M2 ;");
  const auto stack = stack_of("cross_note", lef);
  ASSERT_EQ(stack.notes.size(), 1u);
  EXPECT_NE(stack.notes[0].find("V2: SPACING against M2, which is not a cut layer, is not enforced"), std::string::npos) << stack.notes[0];
  const auto routed = route("cross_note", lef);
  expect_connected(routed);
  EXPECT_EQ(routed.stat("cut_rules_not_enforced"), 1);
  EXPECT_EQ(routed.stat("cut_layer_spacing_rules"), 0);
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
