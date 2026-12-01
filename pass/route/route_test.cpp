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
int comp_index(const Router& r, const std::string& name) {
  for (size_t i = 0; i < r.fp.components.size(); ++i) {
    if (r.fp.components[i].name.str() == name) {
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

Router mux_router(bool reserve_m2_exit) {
  Router r;
  r.opt.reserve_m2_exit = reserve_m2_exit;
  r.setup(lefs(), write(std::string("mux") + (reserve_m2_exit ? "1" : "0") + ".def", frame(kMux, kNets)));
  return r;
}

TEST(RouteRules, MinimaxA2JogToTheNearMet2TrackPassesEnclosureAndCutRules) {
  auto      r  = mux_router(false);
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

// A met2 wire of another net over A2's pad closes its only via up (the met2 track over the pad) unless the reservation
// holds the way up (route.reserve_m2_exit).
TEST(RouteRules, ReservedA2KeepsItsWayUpToMet2) {
  for (bool hold : {false, true}) {
    SCOPED_TRACE(hold);
    auto      r  = mux_router(hold);
    const int a2 = net_index(r, "a2"), s0 = net_index(r, "s0"), c = comp_index(r, "u0");
    const int m2    = layer_index(r, "met2");
    const int x_via = kCellX + 5290;
    ASSERT_GE(a2, 0);
    ASSERT_GE(s0, 0);
    ASSERT_EQ(m2, 1);
    ASSERT_TRUE(r.reserve_cell(c));
    const int t3 = Router::find(r.L[m2].tc, x_via);
    ASSERT_GE(t3, 0);
    Router::Undo undo;
    const bool   passed = r.place(m2, t3, kCellY, kCellY + 2720, s0, undo);
    EXPECT_EQ(passed, !hold) << "a met2 wire of s0 across the cell on the track of A2's way up";
    if (hold) {
      EXPECT_GT(r.stat["reserve_m2_exit_pins"], 0);
    }
  }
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
// The Minimax pocket (todo/livehd/3p-pnrflow.html 0.3, route.access_ends): mux4_1 with its neighbour pins A3 and S1
// routed, and a met2 wire of another net on the met2 track left of A2's landing (cell x + 5290). A2's li1 bar gives,
// without access_ends, one landing per track, at the bar's centre (cell x + 5415): the via up one met2 track to the
// right (cell x + 5750) then notches that landing's met1 pad and A2 is closed in. The right end of the bar (cell
// x + 5495) takes the via to the right without a notch.
const std::string kMuxPocket
    = "COMPONENTS 4 ;\n- u0 sky130_fd_sc_hd__mux4_1 + PLACED ( 4600 2720 ) FS ;\n"
      "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n- u2 sky130_fd_sc_hd__inv_1 + PLACED ( 920 8160 ) FS ;\n"
      "- u3 sky130_fd_sc_hd__inv_1 + PLACED ( 24840 8160 ) FS ;\nEND COMPONENTS\n";
const std::string kPocketNets
    = "NETS 4 ;\n- a2 ( u0 A2 ) ( u1 Y ) + USE SIGNAL ;\n- a3 ( u0 A3 ) ( u2 Y ) + USE SIGNAL ;\n"
      "- s1 ( u0 S1 ) ( u3 Y ) + USE SIGNAL ;\n- w ( u1 A ) ( u2 A ) + USE SIGNAL ;\nEND NETS\n";

struct Pocket_result {
  bool        a2 = false;
  std::string why;
  int         a2_x = 0;  // A2's landing, cell x
};
Pocket_result route_pocket(bool ends) {
  Router r;
  r.opt.access_ends = ends;
  r.setup(lefs(), write(std::string("pocket") + (ends ? "1" : "0") + ".def", frame(kMuxPocket, kPocketNets)));
  r.touched.resize(r.nets.size());
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  const int     a2 = net_index(r, "a2"), a3 = net_index(r, "a3"), s1 = net_index(r, "s1"), w = net_index(r, "w");
  const int     c = comp_index(r, "u0");
  Pocket_result out;
  if (a2 < 0 || a3 < 0 || s1 < 0 || w < 0 || c < 0) {
    ADD_FAILURE() << "frame";
    return out;
  }
  r.reserve_cell(c);
  // net w's met2 wire across the cell on the track left of A2's landing
  const int    t3 = Router::find(r.L[1].tc, kCellX + 5290);
  Router::Undo undo;
  if (t3 < 0 || !r.place(1, t3, kCellY - 2720, kCellY + 5440, w, undo)) {
    ADD_FAILURE() << "met2 wire";
    return out;
  }
  // and its met1 wires on A2's lower track beyond A3 and S1, so that A2 has to go up to met2 near its bar
  const int t1 = Router::find(r.L[0].tc, kCellY + 1190);
  if (t1 < 0 || !r.place(0, t1, kCellX + 2500, kCellX + 4400, w, undo) || !r.place(0, t1, kCellX + 6800, kCellX + 9000, w, undo)) {
    ADD_FAILURE() << "met1 wires";
    return out;
  }
  EXPECT_TRUE(r.route_net(a3));
  EXPECT_TRUE(r.route_net(s1));
  out.a2  = r.route_net(a2);
  out.why = r.nets[a2].fail_why;
  for (const auto& p : r.nets[a2].pins) {
    if (p.comp == c && p.used >= 0) {
      out.a2_x = p.cands[size_t(p.used)].x - kCellX;
    }
  }
  return out;
}

TEST(RouteRules, AccessEndsOpensTheA2Pocket) {
  const auto off = route_pocket(false);
  EXPECT_FALSE(off.a2) << "A2 routes from " << off.a2_x << " without the bar ends";
  // closed in: its flood reaches 9 met1 states and no met2 one (no-path from route_net alone; the run's pocket check
  // calls it pocket-blocked)
  EXPECT_TRUE(off.why == "no-path" || off.why == "pocket-blocked" || off.why == "source-blocked" || off.why == "root-blocked")
      << off.why;
  const auto on = route_pocket(true);
  EXPECT_TRUE(on.a2) << on.why;
  EXPECT_EQ(on.a2_x, 5495) << "A2 leaves from the right end of its bar";
}

// route.access_ripped: a repair that rips A3's net for A2 gives A3 the landings at both ends of its bar, after the ones
// it had (a saved route's landing index stays valid); a pin of another cell or a net not ripped keeps its landings.
TEST(RouteRules, AccessRippedWidensTheRippedNeighbourOnly) {
  for (bool on : {false, true}) {
    SCOPED_TRACE(on);
    Router r;
    r.opt.access_ripped = on;
    r.setup(lefs(), write(std::string("ripped") + (on ? "1" : "0") + ".def", frame(kMuxPocket, kPocketNets)));
    const int  a3 = net_index(r, "a3"), s1 = net_index(r, "s1"), c = comp_index(r, "u0");
    const auto pin_of = [&](int ni) -> Pin& {
      return *std::find_if(r.nets[ni].pins.begin(), r.nets[ni].pins.end(), [&](const Pin& p) { return p.comp == c; });
    };
    const auto a3_before = pin_of(a3).cands;
    const auto s1_before = pin_of(s1).cands.size();
    r.widen_ripped_access(c, {a3});
    const auto& a3_after = pin_of(a3).cands;
    EXPECT_EQ(pin_of(s1).cands.size(), s1_before);
    ASSERT_GE(a3_after.size(), a3_before.size());
    for (size_t i = 0; i < a3_before.size(); ++i) {
      EXPECT_EQ(a3_after[i].x, a3_before[i].x);
      EXPECT_EQ(a3_after[i].t, a3_before[i].t);
    }
    const auto lands_at
        = [&](int x) { return std::any_of(a3_after.begin(), a3_after.end(), [&](const Cand& cd) { return cd.x == kCellX + x; }); };
    EXPECT_TRUE(lands_at(4920)) << "the centre of A3's bar";
    EXPECT_EQ(lands_at(4885), on) << "the left end";
    EXPECT_EQ(lands_at(4960), on) << "the right end";
    EXPECT_EQ(pin_of(a3).extra_access, on);
  }
}

// route.pin_swap (3p-pnrflow 2.6): two nets trade the inputs A and B of a nand2. swap_pins moves the pin, its landings
// and the floorplan connection (so the written DEF has the swap) and is its own inverse; a transaction with a swap
// that gains nothing puts the pins and both routes back.
TEST(RouteRules, PinSwapTradesInputsAndAnUndoneTransactionRestoresThem) {
  const std::string comps
      = "COMPONENTS 3 ;\n- u0 sky130_fd_sc_hd__nand2_1 + PLACED ( 4600 2720 ) FS ;\n"
        "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\n- u2 sky130_fd_sc_hd__inv_1 + PLACED ( 920 8160 ) FS ;\nEND COMPONENTS\n";
  const std::string nets = "NETS 2 ;\n- a ( u0 A ) ( u1 Y ) + USE SIGNAL ;\n- b ( u0 B ) ( u2 Y ) + USE SIGNAL ;\nEND NETS\n";
  Router r;
  r.setup(lefs(), write("swap.def", frame(comps, nets)));
  r.touched.resize(r.nets.size());
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  const int a = net_index(r, "a"), b = net_index(r, "b"), c = comp_index(r, "u0");
  ASSERT_GE(a, 0);
  ASSERT_GE(b, 0);
  ASSERT_GE(c, 0);
  const auto pin_of = [&](int ni) {
    return int(std::find_if(r.nets[ni].pins.begin(), r.nets[ni].pins.end(), [&](const Pin& p) { return p.comp == c; }) - r.nets[ni].pins.begin());
  };
  const auto conn_pin = [&](int ni) {
    for (const auto& cn : r.fp.nets[ni].connections) {
      if (cn.instance.str() == "u0") {
        return cn.pin.str();
      }
    }
    return std::string();
  };
  const int pa = pin_of(a), pb = pin_of(b);
  r.swap_pairs.emplace("sky130_fd_sc_hd__nand2_1", "A", "B");
  r.swap_pairs.emplace("sky130_fd_sc_hd__nand2_1", "B", "A");
  EXPECT_TRUE(r.swappable("sky130_fd_sc_hd__nand2_1", "A", "B"));
  EXPECT_TRUE(r.pin_layer_only(c, "A"));
  EXPECT_FALSE(r.pin_layer_only(c, "Y")) << "an output never swaps";
  ASSERT_TRUE(r.route_net(a));
  ASSERT_TRUE(r.route_net(b));
  // a swap whose transaction gains nothing (both were routed) is undone exactly
  r.txn_begin();
  r.rip(a);
  r.rip(b);
  r.swap_pins(a, pa, b, pb);
  r.txn->swaps.push_back({a, pa, b, pb});
  EXPECT_EQ(r.txn_end(a, {b}), 0);
  EXPECT_EQ(r.nets[a].pins[pa].lef, "A");
  EXPECT_EQ(r.nets[b].pins[pb].lef, "B");
  EXPECT_EQ(conn_pin(a), "A");
  EXPECT_EQ(conn_pin(b), "B");
  EXPECT_TRUE(r.nets[a].routed);
  EXPECT_TRUE(r.nets[b].routed);
  EXPECT_TRUE(r.swaps_done.empty());
  // swap_pins itself: pin, label and connection follow; both nets route after it; twice is the identity
  const int ax = r.nets[a].pins[pa].cx;
  r.rip(a);
  r.rip(b);
  r.swap_pins(a, pa, b, pb);
  EXPECT_EQ(r.nets[a].pins[pa].lef, "B");
  EXPECT_EQ(r.nets[a].pins[pa].name, "u0/B");
  EXPECT_EQ(conn_pin(a), "B");
  EXPECT_EQ(conn_pin(b), "A");
  EXPECT_EQ(r.nets[b].pins[pb].cx, ax) << "net b now lands on A's metal";
  EXPECT_TRUE(r.route_net(a)) << r.nets[a].fail_why;
  EXPECT_TRUE(r.route_net(b)) << r.nets[b].fail_why;
  r.rip(a);
  r.rip(b);
  r.swap_pins(a, pa, b, pb);
  EXPECT_EQ(conn_pin(a), "A");
  EXPECT_EQ(r.nets[a].pins[pa].cx, ax);
}
}  // namespace
