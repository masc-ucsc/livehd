// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Rule checks of the track router on small Sky130HD frames (todo/livehd/3p-pnrflow.html, 0.1 and 0.3). The router is
// internal to route.cpp; this test is compiled with it.
#include "pass/route/route.cpp"

#include <cstdlib>
#include <filesystem>

#include "gtest/gtest.h"

namespace {
namespace fs = std::filesystem;

std::string text(const std::string& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}
fs::path tmp_dir() {
  const char* t = std::getenv("TEST_TMPDIR");
  return fs::path(t ? t : ".");
}
// sky130hd.lef with mux4_1 appended (the cell of Sky130HD Minimax _4087_).
std::vector<std::string> lefs() {
  const auto out = tmp_dir() / "sky130hd_mux4.lef";
  if (!fs::exists(out)) {
    auto lef = text("inou/lefdef/tests/data/sky130hd.lef");
    lef.insert(lef.rfind("END LIBRARY"), text("inou/lefdef/tests/data/sky130hd_mux4.lef.fragment"));
    std::ofstream(out) << lef;
  }
  return {"inou/lefdef/tests/data/sky130hd.tlef", out.string()};
}
// The Sky130HD tracks of the ORFS platform on a 30 x 11 um die, rows of the unithd site.
std::string frame(const std::string& components, const std::string& nets) {
  std::ostringstream d;
  d << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN t ;\nUNITS DISTANCE MICRONS 1000 ;\n"
    << "DIEAREA ( 0 0 ) ( 30360 10880 ) ;\n";
  for (int r = 0; r < 4; ++r) {
    d << "ROW ROW_" << r << " unithd 0 " << r * 2720 << (r % 2 ? " FS" : " N") << " DO 66 BY 1 STEP 460 0 ;\n";
  }
  for (const auto& [layer, off, step] : std::vector<std::tuple<std::string, int, int>>{
           { "li1",  230,  460},
           {"met1",  170,  340},
           {"met2",  230,  460},
           {"met3",  340,  680},
           {"met4",  460,  920},
           {"met5", 1700, 3400}
  }) {
    d << "TRACKS X " << off << " DO " << (30360 - off) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
    d << "TRACKS Y " << off << " DO " << (10880 - off) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
  }
  d << components << nets << "END DESIGN\n";
  return d.str();
}
std::string write(const std::string& name, const std::string& body) {
  const auto p = tmp_dir() / name;
  std::ofstream(p) << body;
  return p.string();
}
int net_index(const Router& r, const std::string& name) {
  for (size_t i = 0; i < r.nets.size(); ++i) {
    if (r.nets[i].name == name) {
      return int(i);
    }
  }
  return -1;
}
int layer_index(const Router& r, const std::string& name) {
  for (size_t l = 0; l < r.L.size(); ++l) {
    if (r.L[l].name == name) {
      return int(l);
    }
  }
  return -1;
}

// The Minimax pocket: mux4_1 at x 132020 (a multiple of the met2 pitch, as here) in an FS row. A2's li1 bar spans
// x 5.25..5.58 um of the cell; OpenROAD lands it at the bar's centre (cell x + 5415) and goes up to met2 at the met2
// track 0.125 um to the left (cell x + 5290) with a short met1 jog.
constexpr int     kCellX = 4600, kCellY = 2720;
const std::string kMux
    = "COMPONENTS 2 ;\n- u0 sky130_fd_sc_hd__mux4_1 + PLACED ( 4600 2720 ) FS ;\n"
      "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
const std::string kNets = "NETS 2 ;\n- a2 ( u0 A2 ) ( u1 Y ) + USE SIGNAL ;\n- s0 ( u0 S0 ) ( u1 A ) + USE SIGNAL ;\nEND NETS\n";

Router mux_router() {
  Router r;
  r.setup(lefs(), write("mux.def", frame(kMux, kNets)));
  return r;
}

TEST(RouteRules, MinimaxA2JogToTheNearMet2TrackPassesEnclosureAndCutRules) {
  auto      r  = mux_router();
  const int ni = net_index(r, "a2");
  ASSERT_GE(ni, 0);
  const int  y = kCellY + 1190, x_pin = kCellX + 5415, x_via = kCellX + 5290;  // met1 track 420070 of Minimax
  // the landing at the bar's centre is a candidate of the pin
  const auto a2pin = std::find_if(r.nets[ni].pins.begin(), r.nets[ni].pins.end(), [](const Pin& p) { return p.lef == "A2"; });
  ASSERT_NE(a2pin, r.nets[ni].pins.end());
  const auto& cands = a2pin->cands;
  EXPECT_TRUE(std::any_of(cands.begin(), cands.end(), [&](const Cand& c) { return c.x == x_pin && c.y == y && c.cut == 0; }));
  // mcon at the pin, via up 125 nm to the left: the cut spacing holds and their met1 pads overlap (one shape, no notch)
  EXPECT_TRUE(r.cut_ok(0, x_pin, y, ni));
  EXPECT_TRUE(r.cut_ok(1, x_via, y, ni));
  EXPECT_FALSE(r.pads_notch(0, x_pin, y, 1, x_via, y));
  // the met1 piece between them fits, longer than the pads together (the minimum area holds with the pads)
  const auto& m1 = r.L[0];
  const int   t  = Router::find(m1.tc, y);
  ASSERT_GE(t, 0);
  Router::Undo undo;
  EXPECT_TRUE(r.place(0, t, x_via - m1.ext, x_pin + r.jog_pad_half(), ni, undo, r.esc_min0));
  r.restore(undo);
  // the via one met2 track to the right (cell x + 5750) leaves its met1 pad 30 nm from the mcon pad: a notch
  EXPECT_TRUE(r.pads_notch(0, x_pin, y, 1, kCellX + 5750, y));
}

// A via to met5 puts a 1.18 um pad on met4, whose tracks are 0.92 um apart (route.upper_wide_pads). The pad keeps the
// spacing from wires on the next track, other nets' and its own (a notch), and a wire end keeps it from the pad.
TEST(RouteRules, WideMet4PadKeepsTheSpacingFromWiresBesideIt) {
  Router r;
  r.opt.upper_wide_pads = true;
  r.setup(lefs(), write("wide.def", frame("COMPONENTS 0 ;\nEND COMPONENTS\n", "NETS 0 ;\nEND NETS\n")));
  const int m4 = layer_index(r, "met4");
  ASSERT_EQ(m4, 3);
  ASSERT_EQ(int(r.L.size()), 5);
  ASSERT_TRUE(r.L[m4].wide_pad);
  r.nets.resize(2);  // two nets, by index only
  const auto& ly = r.L[m4];
  const int   k  = 4;                                // via4 joins met4 and met5
  const int   t = 5, x = ly.tc[t], y = 1700 + 3400;  // a met4 track and a met5 track crossing
  const auto  pad = r.pad_rect(k, m4, x, y, 0);
  EXPECT_EQ(pad.xh - pad.xl, 1180);
  // net 1's wire on the next met4 track, its end 0.18 um below the pad's bottom edge, as the 127 Minimax findings
  Router::Undo undo;
  const int    end = pad.yl - 180;
  ASSERT_TRUE(r.place(m4, t + 1, end - 2000, end, 1, undo));
  EXPECT_FALSE(r.cut_ok(k, x, y, 0)) << "pad of net 0 against net 1's wire end";
  EXPECT_FALSE(r.cut_ok(k, x, y, 1)) << "pad of net 1 against its own wire end: a notch";
  r.restore(undo);
  // past the spacing the pad fits
  ASSERT_TRUE(r.place(m4, t + 1, pad.yl - 2300, pad.yl - 300, 1, undo));
  EXPECT_TRUE(r.cut_ok(k, x, y, 0));
  r.restore(undo);
  // the other way round: the pad first, then a wire whose end (ext past its last stop) comes within the spacing
  r.add_cut(k, x, y, 0);
  EXPECT_FALSE(r.wire_clear_of_pads(m4, t + 1, end - 2000, end, 1));
  EXPECT_FALSE(r.wire_clear_of_pads(m4, t + 1, end - 2000, end, 0)) << "its own pad: a notch";
  EXPECT_TRUE(r.wire_clear_of_pads(m4, t + 1, pad.yl - 2300, pad.yl - 300, 1));
  EXPECT_TRUE(r.wire_clear_of_pads(m4, t, end - 2000, pad.yl + 100, 0)) << "its own pad on the wire's own track";
}
}  // namespace

namespace {
// route.detour_max (3p-pnrflow B3): a path longer than detour_max times its reference (the distance between its ends,
// plus 16 pitches without gcell hints) fails as "detour"; a loose bound routes the same net; the ratio is counted
// either way.
TEST(RouteRules, DetourBoundFailsALongerPath) {
  const std::string comps
      = "COMPONENTS 2 ;\n- u0 sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
  const std::string nets = "NETS 1 ;\n- a ( u0 A ) ( u1 Y ) + USE SIGNAL ;\nEND NETS\n";
  for (const double bound : {0.0, 0.2, 10.0}) {
    SCOPED_TRACE(bound);
    Router r;
    r.opt.detour_max = bound;
    r.setup(lefs(), write("detour.def", frame(comps, nets)));
    r.touched.resize(r.nets.size());
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int a = net_index(r, "a");
    ASSERT_GE(a, 0);
    const bool routed = r.route_net(a);
    if (bound > 0 && bound < 1) {
      EXPECT_FALSE(routed);
      EXPECT_EQ(r.nets[a].fail_why, "detour");
      EXPECT_GT(r.stat["detour_rejects"], 0);
    } else {
      EXPECT_TRUE(routed) << r.nets[a].fail_why;
      EXPECT_GT(r.stat["detour_ratio_max_x1000"], 0);
      EXPECT_LE(r.stat["detour_ratio_max_x1000"], 1000) << "a straight two-pin net is within its distance plus 16 pitches";
      EXPECT_EQ(r.stat["detour_rejects"], 0);
    }
  }
}
}  // namespace
