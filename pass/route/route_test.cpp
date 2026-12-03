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

TEST(RouteCost, ClockTrunkDiscountFollowsNetSpanAndLayerStack) {
  Router r;
  r.fp.dbu = 2000;
  r.L.resize(6);
  Net net;
  net.clock   = true;
  net.bbox_hp = 200000;
  r.opt = livehd::routing::parse_settings({"--hi-cost", "0.8"});
  EXPECT_DOUBLE_EQ(r.upper_layer_cost(net), 0.8);
  r.opt = livehd::routing::parse_settings({"--hi-cost", "0.8", "--clock-trunk-discount", "0.5"});
  EXPECT_DOUBLE_EQ(r.upper_layer_cost(net), 0.4);
  --net.bbox_hp;
  EXPECT_DOUBLE_EQ(r.upper_layer_cost(net), 0.8);
  ++net.bbox_hp;
  net.clock = false;
  EXPECT_DOUBLE_EQ(r.upper_layer_cost(net), 0.8);
  net.clock = true;
  r.L.resize(5);
  EXPECT_DOUBLE_EQ(r.upper_layer_cost(net), 0.8);
}

TEST(RouteRules, EarlyWindowNeedsRoomForEveryOpenConnectionAndAKnownTrapOnEachNet) {
  auto r = mux_router();
  const std::vector<int> order{net_index(r, "a2"), net_index(r, "s0")};
  for (const auto ni : order) {
    ASSERT_GE(ni, 0);
    r.nets[ni].selected = true;
    r.nets[ni].fail_pin = 0;
  }
  EXPECT_EQ(r.window_terminal_count(order, 4), 4u);
  EXPECT_EQ(r.window_terminal_count(order, 3), 0u);
  r.nets[order[1]].fail_pin = -1;
  EXPECT_EQ(r.window_terminal_count(order, 4), 0u);
  r.nets[order[1]].routed = true;
  EXPECT_EQ(r.window_terminal_count(order, 2), 2u);
  r.nets[order[0]].selected = false;
  EXPECT_EQ(r.window_terminal_count(order, 4), 0u);
}

TEST(RouteRules, StalledAtomicPassHandsOffOnlyWhenTheRemainingNetFits) {
  for (int limit : {1, 2}) {
    auto r = mux_router();
    r.opt.final_passes = 6;
    r.opt.recover_moves = 0;
    r.opt.post_atomic_terminals = limit;
    const int ni = net_index(r, "a2");
    ASSERT_GE(ni, 0);
    const auto& pin = r.nets[ni].pins.front();
    ASSERT_FALSE(pin.cands.empty());
    for (const auto& landing : pin.cands) {
      const int point = r.L[landing.L].stops[landing.s];
      r.block(landing.L, landing.t, point - 1, point + 1, -2);
    }
    r.run();
    EXPECT_FALSE(r.nets[ni].routed);
    EXPECT_TRUE(r.nets[net_index(r, "s0")].routed);
    EXPECT_EQ(r.stat["post_atomic_window_terminals"], limit == 2 ? 2 : 0);
  }
}

TEST(RouteRules, BlockedLandingsSkipSearchUntilTheTrackIsFreed) {
  const std::string comps = "COMPONENTS 3 ;\n- drv sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
                            "- a sky130_fd_sc_hd__inv_1 + PLACED ( 11040 2720 ) FS ;\n"
                            "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
  const auto def = write("blocked_landings.def", frame(comps, "NETS 1 ;\n- n ( drv Y ) ( a A ) ( b A ) ;\nEND NETS\n"));
  for (int blocked_pin : {0, 2}) {
    Router r;
    r.opt.retry_failed_branch = true;
    r.setup(lefs(), def);
    r.touched.resize(r.nets.size());
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int ni = net_index(r, "n");
    ASSERT_GE(ni, 0);
    auto& net = r.nets[ni];
    ASSERT_EQ(net.pins.size(), 3U);
    const auto open_tracks = r.L;
    ASSERT_FALSE(net.pins[blocked_pin].cands.empty());
    for (const auto& c : net.pins[blocked_pin].cands) {
      const int a = r.L[c.L].stops[c.s];
      r.block(c.L, c.t, a - 1, a + 1, -2);
    }
    if (blocked_pin > 0) {
      net.fail_why = "source-blocked";
      net.fail_pin = blocked_pin;
      net.fail_other = 0;
    }
    EXPECT_FALSE(r.route_net(ni));
    EXPECT_EQ(net.fail_pin, blocked_pin);
    EXPECT_EQ(r.expansions, 0);
    EXPECT_EQ(r.stat[blocked_pin ? "blocked_sink_retries_skipped" : "empty_root_searches_skipped"], 1);
    r.L = open_tracks;
    EXPECT_TRUE(r.route_net(ni)) << net.fail_why;
  }
}

TEST(RouteRules, CrossingProbeAndRejectedRepairPreserveFailedNetsPocket) {
  auto      r = mux_router();
  r.touched.resize(r.nets.size());
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  const int ni = net_index(r, "a2"), blocker = net_index(r, "s0");
  ASSERT_GE(ni, 0);
  ASSERT_GE(blocker, 0);
  auto& net = r.nets[ni];
  net.failed = true;
  net.fail_why = "pocket-blocked";
  net.fail_pin = 1;
  net.fail_pocket_owners = {blocker};
  // The probe and the repair both encounter a different failure on their trial pose.
  net.pins[0].cands.clear();
  EXPECT_TRUE(r.desired_path_victims(ni, true).empty());
  EXPECT_EQ(net.fail_pin, 1);
  EXPECT_EQ(net.fail_why, "pocket-blocked");
  EXPECT_EQ(net.fail_pocket_owners, std::vector<int>{blocker});
  r.opt.ripup = r.opt.shift = 0;
  r.txn_begin();
  EXPECT_EQ(r.txn_end(ni, {}), 0);
  EXPECT_EQ(net.fail_pin, 1);
  EXPECT_EQ(net.fail_why, "pocket-blocked");
  EXPECT_EQ(net.fail_pocket_owners, std::vector<int>{blocker});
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

namespace {
// Two bars on adjacent tracks need a detour: two cuts at the same column would
// violate the cut spacing. A slightly dearer arrival can finish the connection.
TEST(RouteRules, NearbyTerminalsRetryDistinctViaApproachesInTheLocalWindow) {
  const std::string pins =
      "COMPONENTS 0 ;\nEND COMPONENTS\nPINS 2 ;\n"
      "- a + NET n + DIRECTION INPUT + USE SIGNAL + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 5780 ) N ;\n"
      "- b + NET n + DIRECTION OUTPUT + USE SIGNAL + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 6460 ) N ;\nEND PINS\n";
  const auto def = write("terminal_pair.def", frame(pins, "NETS 1 ;\n- n ( PIN a ) ( PIN b ) ;\nEND NETS\n"));
  for (bool retry : {false, true}) {
    SCOPED_TRACE(retry);
    Router r;
    r.opt.port_access_retry = retry;
    r.opt.ladder            = 2;
    r.opt.budget_retry_mult = 10;
    r.opt.max_expand        = 1;
    r.setup(lefs(), def);
    const int metal = layer_index(r, "met3");
    ASSERT_GE(metal, 1);
    ASSERT_LT(metal + 1, int(r.CL.size()));
    for (int cut : {metal, metal + 1}) {
      r.CL[cut].space = 550;
      r.far_run = std::max(r.far_run, r.CL[cut].space + 2 * std::max(r.CL[cut].hx, r.CL[cut].hy));
    }
    r.clash_reach = 2 * r.far_run;
    // Fixed wires on the first crossing tracks force both bars to use a detour.
    for (int layer : {metal - 1, metal + 1}) {
      for (int track = 0; track < int(r.L[layer].tc.size()) && r.L[layer].tc[track] < 1500; ++track) {
        r.block(layer, track, 6050, 6150, -2);
      }
    }
    r.touched.resize(r.nets.size());
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int ni = net_index(r, "n");
    ASSERT_GE(ni, 0);
    EXPECT_EQ(r.route_net(ni), retry) << r.nets[ni].fail_why;
    EXPECT_EQ(r.stat["terminal_exact_retries"], int(retry));
  }
}

// A port walled in on its own track gets a jog: metal across the tracks from its bar to the next track. On a RECTONLY
// layer (ASAP7 M2-M7) the bar, the jog and the landing form one polygon that is not a rectangle: OpenROAD's checker
// reports 'Rect Only' markers (NVDLA p, mcif2sdp_rd_rsp_pd[38], an M4 port at the die's left edge: 14 of them plus a
// spacing marker). Here a met3 port at the left edge of the Sky130 frame, with and without RECTONLY on met3.
TEST(RouteRules, PortJogIsNotMadeOnARectOnlyLayer) {
  const std::string comps
      = "COMPONENTS 1 ;\n- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n"
        "PINS 1 ;\n- p + NET p + DIRECTION INPUT + USE SIGNAL + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 5780 ) N ;\n"
        "END PINS\n";
  const std::string nets = "NETS 1 ;\n- p ( PIN p ) ( u1 A ) + USE SIGNAL ;\nEND NETS\n";
  for (const bool rect_only : {false, true}) {
    SCOPED_TRACE(rect_only);
    auto tlef = text("inou/lefdef/tests/data/sky130hd.tlef");
    if (rect_only) {
      const auto defs = tlef.find("END PROPERTYDEFINITIONS");
      ASSERT_NE(defs, std::string::npos);
      tlef.insert(defs, "  LAYER LEF58_RECTONLY STRING ;\n");
      const auto met3 = tlef.find("LAYER met3");
      ASSERT_NE(met3, std::string::npos);
      const auto end = tlef.find("END met3", met3);
      ASSERT_NE(end, std::string::npos);
      tlef.insert(end, "  PROPERTY LEF58_RECTONLY \"RECTONLY ;\" ;\n");
    }
    const auto tlef_path = write(rect_only ? "rect_only.tlef" : "plain.tlef", tlef);
    Router     r;
    r.setup({tlef_path, lefs()[1]}, write("port.def", frame(comps, nets)));
    const int m3 = layer_index(r, "met3");
    ASSERT_GE(m3, 0);
    EXPECT_EQ(r.L[m3].rect_only, rect_only);
    const int ni = net_index(r, "p");
    ASSERT_GE(ni, 0);
    const auto port = std::find_if(r.nets[ni].pins.begin(), r.nets[ni].pins.end(), [](const Pin& p) { return p.comp < 0; });
    ASSERT_NE(port, r.nets[ni].pins.end());
    const int  pi    = int(port - r.nets[ni].pins.begin());
    const auto cands = port->cands.size();
    EXPECT_EQ(r.port_jog(ni, pi), !rect_only);
    EXPECT_EQ(r.jogs.size(), rect_only ? 0u : 1u);
    EXPECT_EQ(r.nets[ni].pins[pi].cands.size(), cands + (rect_only ? 0 : 1)) << "a jog adds the landing on the next track";
    EXPECT_EQ(r.stat["port_jogs"], rect_only ? 0 : 1);
    EXPECT_EQ(r.stat["port_jogs_rect_only"], rect_only ? 1 : 0);
    for (const auto& j : r.jogs) {
      EXPECT_EQ(j.l, m3);
      EXPECT_EQ(std::abs(r.L[m3].tc[j.ta] - r.L[m3].tc[j.t]), r.L[m3].pitch);
    }
  }
}
}  // namespace

namespace {
// R5 when the cell comes after the via (Sky130 Minimax/NVDLA a/Ternip real 'Metal Spacing' markers): the met1 tab at
// the end of a mux4 S0 bar (0.29 x 0.23 um, centred on a met1 track) is 0.155 um from the wire strip of the next track,
// but only 0.095 um from the 0.26 um M1M2 pad of a via on that track. A cell that takes its site after the via was
// routed has to see the pad.
TEST(RouteRules, OffTrackCellShapeKeepsTheSpacingFromAViaPadOnTheNextTrack) {
  Router r;
  r.setup(lefs(), write("tab.def", frame("COMPONENTS 0 ;\nEND COMPONENTS\n", "NETS 0 ;\nEND NETS\n")));
  r.nets.resize(2);  // two nets, by index only
  const int m1 = layer_index(r, "met1");
  ASSERT_EQ(m1, 0);
  const auto& ly = r.L[m1];
  ASSERT_GT(ly.bump, 0);
  const int      t = 10, x = 4830, below = ly.tc[t], above = ly.tc[t + 1];
  // the lower piece of the tab of a bar on the track above, as the LEF splits it: y above-115 .. above-70
  const ph::Rect tab{double(x - 145), double(above - 115), double(x + 145), double(above - 70)};
  EXPECT_TRUE(r.obstacle_fits("met1", tab, -10)) << "nothing routed yet";
  r.add_cut(1, x, below, 1);  // M1M2_PR of net 1 on the track below: its met1 pad reaches below + 130
  EXPECT_FALSE(r.obstacle_fits("met1", tab, -10)) << "0.095 um from the pad";
  EXPECT_TRUE(r.obstacle_fits("met1", tab, -10, 1)) << "the pad of the pin's own net";
  const ph::Rect far{double(x + 145 + 140), tab.yl, double(x + 145 + 430), tab.yh};
  EXPECT_TRUE(r.obstacle_fits("met1", far, -10)) << "past the spacing along the track";
}
}  // namespace

namespace {
// The verify's metal spacing and RECTONLY checks (3p-pnrflow D1) on violations written into a DEF, one per family the
// referee reports for real (check3.sh on 645 historic runs): an L1M1 pad 0.095 um from another net's M1M2 pad on the
// next met1 track (Sky130 'Metal Spacing' net+net), a pad 0.095 um from a cell's met1 obstruction tab and 0.1 um from
// a cell's met1 power pin (inst+net), and a jog across the tracks on a RECTONLY layer ('Rect Only'). Each has a clean
// twin a few tracks away that must give no finding.
int64_t verify_count(Router& r, const std::string& def, const char* key) {
  r.verify(def);
  return r.stat[key];
}
TEST(RouteVerify, ReturnsTheWrittenLayoutForPostRouteTiming) {
  livehd::routing::Frame request;
  request.lefs = lefs();
  request.input_def = write("return_frame.def", frame(kMux, "NETS 1 ;\n- n ( u0 A2 ) ( u1 Y ) ;\nEND NETS\n"));
  request.output_def = (tmp_dir() / "return_frame_out.def").string();
  const std::vector<std::vector<std::string>> configurations{{}, {"--verify"}, {"--verify", "--verify-repair", "1"}};
  for (const auto& args : configurations) {
    ph::Floorplan parsed;
    auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings(args), &parsed);
    ASSERT_EQ(parsed.nets.size(), 1U);
    ASSERT_FALSE(parsed.nets.front().wires.empty()) << result.stats;
    EXPECT_NO_THROW(ph::verify_def_roundtrip(ph::read_def(request.output_def), parsed));
  }
}

TEST(RouteVerify, PadBesideAnotherNetsPadOnTheNextTrack) {
  const std::string none = "COMPONENTS 0 ;\nEND COMPONENTS\n";
  // The two adjacent met1 tracks straddle the 2720 DBU verification bin boundary.
  const std::string bad
      = "NETS 2 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR ;\n- b + ROUTED met1 ( 6210 2890 ) L1M1_PR ;\nEND NETS\n";
  const std::string good
      = "NETS 2 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR ;\n- b + ROUTED met1 ( 6210 3230 ) L1M1_PR ;\nEND NETS\n";
  const std::string same = "NETS 1 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR\n  NEW met1 ( 6210 2890 ) L1M1_PR ;\nEND NETS\n";
  {
    Router     r;
    const auto def = write("pads_bad.def", frame(none, bad));
    r.setup(lefs(), def);
    EXPECT_EQ(verify_count(r, def, "verify_metal_spacing"), 1);
    ASSERT_FALSE(r.verify_found.empty());
    const auto& f = r.verify_found.back();
    EXPECT_EQ(f.kind, "metal-spacing");
    EXPECT_EQ(f.layer, "met1");
    EXPECT_EQ(f.yh - f.yl, 95) << "the gap between the pads";
    EXPECT_EQ(f.xh - f.xl, 290) << "their common run";
  }
  for (const auto* nets : {&good, &same}) {
    Router     r;
    const auto def = write("pads_good.def", frame(none, *nets));
    r.setup(lefs(), def);
    EXPECT_EQ(verify_count(r, def, "verify_metal_spacing"), 0);
    EXPECT_EQ(r.stat["verify_metal_short"], 0);
  }
}
TEST(RouteVerify, PadBesideCellMetal) {
  // mux4_1 in row 0 (N): its met1 obstruction strip lies on the track at 850 with tabs to 965; VPWR's rail starts at 2480
  const std::string comps = "COMPONENTS 1 ;\n- u0 sky130_fd_sc_hd__mux4_1 + PLACED ( 4600 0 ) N ;\nEND COMPONENTS\n";
  const auto        run   = [&](const char* name, int y_pad, int y_rail_pad) {
    std::ostringstream n;
    n << "NETS 2 ;\n- a + ROUTED met1 ( 6215 " << y_pad << " ) M1M2_PR ;\n- b + ROUTED met1 ( 13000 " << y_rail_pad
      << " ) M1M2_PR ;\nEND NETS\n";
    Router     r;
    const auto def = write(name, frame(comps, n.str()));
    r.setup(lefs(), def);
    return verify_count(r, def, "verify_metal_spacing");
  };
  EXPECT_EQ(run("cell_bad.def", 1190, 2250), 2) << "0.095 um from the tab, 0.1 um from the rail";
  EXPECT_EQ(run("cell_good.def", 1530, 1870), 0);
}
TEST(RouteVerify, JogAcrossTheTracksOfARectOnlyLayer) {
  for (const bool rect_only : {false, true}) {
    SCOPED_TRACE(rect_only);
    auto tlef = text("inou/lefdef/tests/data/sky130hd.tlef");
    if (rect_only) {
      tlef.insert(tlef.find("END PROPERTYDEFINITIONS"), "  LAYER LEF58_RECTONLY STRING ;\n");
      tlef.insert(tlef.find("END met3", tlef.find("LAYER met3")), "  PROPERTY LEF58_RECTONLY \"RECTONLY ;\" ;\n");
    }
    const auto        tlef_path = write(rect_only ? "v_rect_only.tlef" : "v_plain.tlef", tlef);
    // met3 runs along x on tracks at 340 + 680 k; the jog leaves the wire's end for the next track
    const std::string nets
        = "NETS 2 ;\n- a + ROUTED met3 ( 3000 4420 ) ( 9000 4420 )\n  NEW met3 ( 9000 4420 ) ( 9000 5100 ) ;\n"
          "- b + ROUTED met3 ( 3000 7140 ) ( 9000 7140 ) ;\nEND NETS\n";
    Router     r;
    const auto def = write("jog.def", frame("COMPONENTS 0 ;\nEND COMPONENTS\n", nets));
    r.setup({tlef_path, lefs()[1]}, def);
    EXPECT_EQ(verify_count(r, def, "verify_rect_only"), rect_only ? 1 : 0);
    EXPECT_EQ(r.stat["verify_metal_spacing"], 0) << "one net's own metal";
  }
}
}  // namespace

namespace {
// legalize_frame (3p-pnrflow p8, the verdict on the frame the router gets): off-site cells, two overlapping, take legal
// sites through the router's own legalizer (prelegal), no wire is routed, and the handed-over frame is unchanged.
TEST(RouteLegalize, LegalizeFrameSeatsEveryCellWithoutWires) {
  const std::string comps
      = "COMPONENTS 3 ;\n- u0 sky130_fd_sc_hd__inv_1 + PLACED ( 4613 2900 ) N ;\n"
        "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 4700 3000 ) N ;\n"
        "- u2 sky130_fd_sc_hd__inv_1 + PLACED ( 20111 5500 ) N ;\nEND COMPONENTS\n";
  const std::string      nets = "NETS 2 ;\n- a ( u0 Y ) ( u1 A ) + USE SIGNAL ;\n- b ( u1 Y ) ( u2 A ) + USE SIGNAL ;\nEND NETS\n";
  livehd::routing::Frame request;
  request.input_def      = write("legalize.def", frame(comps, nets));
  request.lefs           = lefs();
  const auto    input    = ph::read_def(request.input_def);
  auto          settings = livehd::routing::parse_settings({"--prelegal"});
  ph::Floorplan legal;
  auto          stats = livehd::routing::legalize_frame(request, settings, legal);
  EXPECT_EQ(stats["legalize_only_settled"], 3);
  EXPECT_EQ(stats["legalize_only_unsettled"], 0);
  ASSERT_EQ(legal.components.size(), 3u);  // no pseudo cell of the router (closed row stretches) is handed back
  std::vector<std::pair<int64_t, int64_t>> spans;
  for (size_t i = 0; i < legal.components.size(); ++i) {
    const auto& c = legal.components[i].place;
    EXPECT_EQ(c.x % 460, 0) << legal.components[i].name.str();
    EXPECT_EQ(c.y % 2720, 0) << legal.components[i].name.str();
    EXPECT_EQ(input.components[i].place.x, i == 0 ? 4613 : i == 1 ? 4700 : 20111);  // the input is not changed
    spans.emplace_back(c.y * 100000 + c.x, c.y * 100000 + c.x + 1380);              // inv_1: 3 sites
  }
  std::ranges::sort(spans);
  for (size_t i = 1; i < spans.size(); ++i) {
    EXPECT_LE(spans[i - 1].second, spans[i].first) << "cells overlap after the legalization";
  }
  for (const auto& n : legal.nets) {
    EXPECT_TRUE(n.wires.empty()) << n.name.str();
  }
}
}  // namespace

namespace {
TEST(RouteSites, RowGapWalkMatchesEveryFittingOrigin) {
  Router r;
  r.site = 3;
  const std::vector<std::pair<int, int>> cells{{-8, 4}, {1, 9}, {13, 4}, {17, 2}, {33, 3}};
  r.cinfo.resize(cells.size());
  r.fp.components.resize(cells.size());
  for (size_t i = 0; i < cells.size(); ++i) {
    r.row_cells[0].push_back(i);
    r.fp.components[i].place.x = cells[i].first;
    r.cinfo[i].w = cells[i].second;
  }
  for (int y : {0, 1}) {
    for (int width : {1, 3, 7}) {
      for (int lo = -10; lo <= 16; ++lo) {
        for (int origin : {-5, 0, 4}) {
          std::vector<int> got, want;
          r.visit_free_sites(y, lo, lo + 24, width, origin, [&](int x) { got.push_back(x); });
          for (int x = lo; x <= lo + 24; ++x) {
            if ((x - origin) % r.site == 0 && (y != 0 || std::ranges::none_of(cells, [&](const auto& placed) {
                  return x < placed.first + placed.second && placed.first < x + width;
                }))) {
              want.push_back(x);
            }
          }
          EXPECT_EQ(got, want);
        }
      }
    }
  }
}

// Owner rule 2026-12-02: no routed result may depend on time. The routing loop's cutoff is counted in search
// expansions (work_limit), so the same frame gives the same nets and the same DEF on any machine and load; the old
// CPU-seconds option is refused; the watchdog fails loudly and never returns a quiet partial result.
TEST(RouteWork, CutoffIsCountedNotTimed) {
  livehd::routing::Frame request;
  request.input_def = write("work.def", frame(kMux, kNets));
  request.lefs      = lefs();
  std::string first_def;
  for (int run = 0; run < 2; ++run) {
    request.output_def = (tmp_dir() / ("work_out" + std::to_string(run) + ".def")).string();
    const auto out     = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--work-limit", "1"}));
    EXPECT_NE(out.stats.find("\"nets_stopped_by_work_limit\": 1"), std::string::npos) << out.stats;
    EXPECT_EQ(out.stats.find("time_limit"), std::string::npos);
    const auto def = text(request.output_def);
    if (run == 0) {
      first_def = def;
    } else {
      EXPECT_EQ(def, first_def) << "the cutoff must not depend on the machine";
    }
  }
  EXPECT_THROW(livehd::routing::parse_settings({"--time-limit", "300"}), std::invalid_argument);
  EXPECT_THROW(livehd::routing::parse_settings({"--work-limit", "1.5e8"}), std::invalid_argument);
  EXPECT_THROW(livehd::routing::parse_settings({"--watchdog-s", "-1"}), std::invalid_argument);
}

TEST(RouteWork, WatchdogFailsLoudlyWithTheCounters) {
  auto r           = mux_router();
  r.opt.watchdog_s = 0;
  r.watch_t0       = now_s() - 1e6;
  EXPECT_NO_THROW(r.watchdog("route-first"));  // off
  r.opt.watchdog_s = 5;
  r.watch_t0       = now_s();
  EXPECT_NO_THROW(r.watchdog("route-first"));  // within the guard
  r.watch_t0 = now_s() - 10;
  try {
    r.watchdog("route-first");
    FAIL() << "the watchdog must throw";
  } catch (const livehd::routing::Watchdog_error& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("route-first"), std::string::npos) << what;
    EXPECT_NE(what.find("expansions"), std::string::npos) << what;
    EXPECT_NE(what.find("nets routed"), std::string::npos) << what;
  }
}
}  // namespace
