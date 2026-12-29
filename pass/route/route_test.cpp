// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Rule checks of the track router. The test compiles its internal implementation.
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
std::vector<std::string> lefs() {
  const auto out = tmp_dir() / "sky130hd_mux4.lef";
  if (!fs::exists(out)) {
    auto lef = text("inou/lefdef/tests/data/sky130hd.lef");
    lef.insert(lef.rfind("END LIBRARY"), text("inou/lefdef/tests/data/sky130hd_mux4.lef.fragment"));
    std::ofstream(out) << lef;
  }
  return {"inou/lefdef/tests/data/sky130hd.tlef", out.string()};
}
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

// The mux sits on a multiple of the met2 pitch in an FS row. A2's li1 bar spans
// x 5.25..5.58 um of the cell; OpenROAD lands it at the bar's centre (cell x + 5415) and goes up to met2 at the met2
// track 0.125 um to the left (cell x + 5290) with a short met1 jog.
constexpr int kCellX = 4600, kCellY = 2720;
const std::string kMux
    = "COMPONENTS 2 ;\n- u0 sky130_fd_sc_hd__mux4_1 + PLACED ( 4600 2720 ) FS ;\n"
      "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
const std::string kNets = "NETS 2 ;\n- a2 ( u0 A2 ) ( u1 Y ) + USE SIGNAL ;\n- s0 ( u0 S0 ) ( u1 A ) + USE SIGNAL ;\nEND NETS\n";

Router mux_router() {
  Router r;
  r.setup(lefs(), write("mux.def", frame(kMux, kNets)));
  return r;
}

TEST(CongestionGcell, RectangularTilesCountTrackLengthsAndRowRoomAtTheDieEdge) {
  Router r;
  r.fp.die = {100, 200, 250, 300};
  r.tile_x0 = 100;
  r.tile_y0 = 200;
  r.tile_w = 80;
  r.tile_h = 40;
  r.tnx = 2;
  r.tny = 3;
  r.cap_h.resize(6);
  r.cap_v.resize(6);
  r.L.resize(2);
  auto& horizontal = r.L[0];
  horizontal.horiz = true;
  horizontal.tc = {220, 230, 240, 280};
  horizontal.tr.resize(4);
  horizontal.tr[0].s = {
      {100, 140, -1},
      {155, 215,  0}
  };
  auto& vertical = r.L[1];
  vertical.tc = {110, 135, 180};
  vertical.tr.resize(3);
  vertical.tr[0].s = {
      {220, 260, 0}
  };
  vertical.tr[1].s = {
      {280, 300, -1}
  };
  r.tiles_capacity();
  EXPECT_EQ(r.tile_of(180, 240), 3);
  EXPECT_EQ(r.tile_of(250, 300), 5);
  EXPECT_DOUBLE_EQ(r.cap_h[0], 1.5);
  EXPECT_DOUBLE_EQ(r.tile_metal(0, 0, true, true), 25.0 / 80);
  EXPECT_DOUBLE_EQ(r.tile_metal(1, 0, true, true), 35.0 / 70);
  EXPECT_DOUBLE_EQ(r.tile_metal(0, 0, false, true), 0.5);
  EXPECT_DOUBLE_EQ(r.tile_metal(0, 2, false, false), 1.0);
  r.row_ys = {210};
  r.row_span[210] = {115, 245};
  r.room_init();
  EXPECT_EQ(r.room_cap[0], 65);
  EXPECT_EQ(r.room_cap[1], 65);
}

TEST(CongestionGcell, ClipsTheLastTileBeforeNarrowingItsCoordinates) {
  Router r;
  r.fp.die = {INT32_MAX - 100, 0, INT32_MAX, 100};
  r.tile_x0 = INT32_MAX - 100;
  r.tile_w = 80;
  r.tnx = 2;
  EXPECT_EQ(r.tile_interval(1, true), (std::pair{INT32_MAX - 20, INT32_MAX}));
  EXPECT_EQ(r.tile_x(INT32_MIN), 0);
  EXPECT_EQ(r.tile_x(INT32_MAX), 1);
}

TEST(ChunkBoundary, MeasuresCopperCutAndSpacingAcrossTheRegionUnion) {
  ph::Technology tech;
  tech.routing_layers = {"lower", "upper"};
  for (const std::string& metal : tech.routing_layers) {
    auto& layer = tech.layers[metal];
    layer.direction = metal == "lower" ? "HORIZONTAL" : "VERTICAL";
    layer.width = metal == "lower" ? .020 : .060;
    layer.rules.loaded = true;
    layer.rules.spacing.push_back({.distance = metal == "lower" ? .010 : .020});
  }
  tech.cut_layers["cut"].spacing = {.035};
  ph::Floorplan fp;
  fp.dbu = 1000;
  fp.vias = {
      {"offset", {{"lower", {-3, -3, 3, 3}}, {"cut", {-2, -2, 2, 2}}, {"upper", {-24, -5, 5, 5}}}, {}},
      { "small",  {{"lower", {-3, -3, 3, 3}}, {"cut", {-2, -2, 2, 2}}, {"upper", {-5, -5, 5, 5}}}, {}}
  };
  const auto wire = [](const std::string& layer) {
    return ph::Net{.name = "n", .connections = {}, .wires = {{"ROUTED", {{layer, {}, {}, {ph::Route_point{30, 30, 0}, ph::Route_point{70, 30, 0}}}}}}};
  };
  const auto via
      = [](const std::string& name, int x) { return ph::Net{.name = "v", .connections = {}, .wires = {{"ROUTED", {ph::via_path("lower", x, 50, name)}}}}; };
  const ph::Rect region{0, 0, 120, 110};
  const Chunk_boundary box(tech, fp, {region});
  EXPECT_TRUE(box.contains(wire("lower")));
  EXPECT_FALSE(box.contains(wire("upper")));
  EXPECT_TRUE(box.contains(via("offset", 44)));
  EXPECT_FALSE(box.contains(via("offset", 43)));  // far edge of the upper pad and its layer spacing
  EXPECT_TRUE(box.contains(via("small", 37)));
  EXPECT_FALSE(box.contains(via("small", 36)));  // cut-to-cut spacing now sets the margin
  const Chunk_boundary joined(tech, fp,
                              {
                                  { 0,  0,  50, 110},
                                  {50, 10, 120, 110}
  });
  const Chunk_boundary notch(tech, fp,
                             {
                                 { 0,  0,  50, 110},
                                 {50, 11, 120, 110}
  });
  EXPECT_TRUE(joined.contains(wire("lower")));
  EXPECT_FALSE(notch.contains(wire("lower")));  // copper fits, but its lower spacing enters the notch
  fp.snapshot_ndr.net_rules.emplace("n", "special");
  fp.nondefault_rules["special"]["lower"] = 20;
  fp.snapshot_ndr.spacing["special"].layers["lower"] = 21;
  EXPECT_FALSE(box.contains(wire("lower")));
  fp.snapshot_ndr.spacing["special"].layers["lower"] = 10;
  fp.nondefault_rules["special"]["lower"] = 42;
  EXPECT_FALSE(box.contains(wire("lower")));  // with the standard gap, the widened copper still crosses it
  tech.cut_layers["cut"].unsupported.insert("unmodeled");
  const Chunk_boundary partial(tech, fp, {region});
  EXPECT_FALSE(partial.contains(via("small", 60)));
}

TEST(CongestionGcell, OnlySignalRoutingCanTransferIntoEmptyReserve) {
  auto r = mux_router();
  auto h = std::make_shared<livehd::gcell::Hints>();
  h->cols = 2;
  h->rows = 1;
  h->tile_w = 15180;
  h->tile_h = 10880;
  h->site_capacity = {50, 0};
  h->edge_capacity = {2, 0, 0, 0};
  h->cells["u0"] = 0;
  r.hints = h;
  r.opt.gcell_repair = true;
  r.opt.prelegal = true;
  r.cinfo[0].movable = true;
  const int sites = (r.cinfo[0].w + r.site - 1) / r.site;
  ASSERT_GT(sites, 1);
  const auto try_site = [&] {
    r.hints_bind();
    return r.global_site(0, 15640, 0, false);
  };
  EXPECT_FALSE(try_site());  // old hints
  h->dr_site_capacity = {50, sites};
  r.opt.legalize_only = true;
  EXPECT_FALSE(try_site());
  r.opt.legalize_only = false;
  r.opt.macro_halo_x = 460;
  EXPECT_FALSE(try_site());
  r.opt.macro_halo_x = 0;
  h->dr_site_capacity[1] = sites - 1;
  EXPECT_FALSE(try_site());
  h->dr_site_capacity[1] = sites;
  ASSERT_TRUE(try_site());
  EXPECT_EQ(r.global_sites[1], 0);
  r.global_pins[1] = sites;
  EXPECT_FALSE(r.global_site(0, 15640, 0, false));
  r.global_pins[1] = 0;
  EXPECT_TRUE(r.global_site(0, 15640, 0, true));
  EXPECT_EQ(r.global_sites[0], 0);
  EXPECT_EQ(r.global_sites[1], sites);
  EXPECT_EQ(r.stat["gcell_reserve_transfers"], 1);
  EXPECT_EQ(h->site_capacity[1], 0);
  h->dr_site_capacity.pop_back();
  EXPECT_THROW(r.hints_bind(), std::invalid_argument);
  h->dr_site_capacity = {49, sites};
  EXPECT_THROW(r.hints_bind(), std::invalid_argument);
}

TEST(RouteCost, GlobalEdgeCostsUseThePhysicalTileOnEachLayer) {
  auto r = mux_router();
  auto hints = std::make_shared<livehd::gcell::Hints>();
  hints->x0 = 2030;
  hints->y0 = 1590;
  hints->tile_w = 3000;
  hints->tile_h = 1770;
  hints->cols = 7;
  hints->rows = 5;
  hints->site_capacity.assign(35, 10);
  hints->edge_capacity.assign(70, 2);
  r.hints = hints;
  r.opt.gcell_repair = true;
  r.hints_bind();
  for (const auto& layer : r.L) {
    ASSERT_EQ(layer.track_gcell.size(), layer.tc.size());
    ASSERT_EQ(layer.stop_gcell.size(), layer.stops.size());
    for (size_t track = 0; track < layer.tc.size(); ++track) {
      for (size_t stop = 0; stop < layer.stops.size(); ++stop) {
        const int across = layer.tc[track], along = layer.stops[stop];
        EXPECT_EQ(layer.track_gcell[track] + layer.stop_gcell[stop], layer.horiz ? hints->gcell_of(along, across) : hints->gcell_of(across, along));
        for (int direction : {-1, 1}) {
          const int end = along + direction * layer.ext;
          const int offset = direction < 0 ? layer.stop_gcell_lo[stop] : layer.stop_gcell_hi[stop];
          EXPECT_EQ(layer.track_gcell[track] + offset, layer.horiz ? hints->gcell_of(end, across) : hints->gcell_of(across, end));
        }
      }
    }
  }
}

TEST(CongestionGcell, PortBridgesChargeThePerpendicularCrossingOnlyToTheirOwnNet) {
  Router r;
  auto hints = std::make_shared<livehd::gcell::Hints>();
  hints->cols = hints->rows = 2;
  hints->tile_w = hints->tile_h = 100;
  r.hints = hints;
  r.L.resize(1);
  r.L[0].tc = {60, 120};
  r.L[0].w = 20;
  r.nets.resize(2);
  r.resize_touched();
  r.jogs.push_back({0, 0, 0, 1, 0, 50});
  r.port_bridges[0] = {0};
  r.L[0].horiz = true;
  EXPECT_EQ(r.routed_gcell_edges(0), std::vector<int>{1});
  r.L[0].horiz = false;
  EXPECT_EQ(r.routed_gcell_edges(0), std::vector<int>{0});
  EXPECT_TRUE(r.routed_gcell_edges(1).empty());
}

TEST(CongestionGcell, PermanentPortJogChecksBridgeSpacingAndCapacityBeforeChoosingASide) {
  using Ledger = livehd::gcell::Route_ledger;
  enum class Obstacle { none, pad, saturated, detour };
  for (const auto obstacle : {Obstacle::none, Obstacle::pad, Obstacle::saturated, Obstacle::detour}) {
    SCOPED_TRACE(int(obstacle));
    Router r;
    r.nets.resize(2);
    r.nets[0].pins.resize(1);
    r.own.resize(2);
    r.own[0].push_back({0, 0, 1, 40, 60, 0});
    r.L.resize(1);
    auto& ly = r.L.front();
    ly.name = "track";
    ly.horiz = true;
    ly.w = ly.spacing = 10;
    ly.pitch = 40;
    ly.tc = {25, 65, 105};
    ly.stops = {50};
    ly.tr.resize(3);
    r.tech.layers[ly.name].width = .01;
    r.pads.resize(1);
    r.block(0, 1, 40, 60, 0);
    if (obstacle == Obstacle::pad) {
      // Clear of both landing tracks, directly in the bridge.
      r.pad_metal(0, {45, 80, 55, 90, 1}, true);
    } else if (obstacle != Obstacle::none) {
      auto hints = std::make_shared<livehd::gcell::Hints>();
      hints->cols = hints->rows = 2;
      hints->tile_w = hints->tile_h = 100;
      r.hints = hints;
      // The upper landing needs edge 1. A waiting net occupies it.
      std::vector<int> capacity(8, obstacle == Obstacle::detour ? 1 : 0);
      capacity[1] = 1;
      r.route_ledger.emplace(2, 2, std::move(capacity), std::vector<Ledger::Path>{{}, {1}});
    }
    ASSERT_TRUE(r.port_jog(0, 0));
    ASSERT_EQ(r.jogs.size(), 1U);
    const bool lower = obstacle == Obstacle::pad || obstacle == Obstacle::saturated;
    EXPECT_EQ(r.jogs.front().ta, lower ? 0 : 2);
    EXPECT_TRUE(ly.tr[lower ? 2 : 0].s.empty());
    if (r.route_ledger) {
      EXPECT_TRUE(r.route_ledger->path(0).empty());
      EXPECT_EQ(r.route_ledger->path(1), Ledger::Path{1});
      EXPECT_EQ(r.route_ledger->usage(1), 1);
    }
  }
}

TEST(CongestionGcell, DisplacedPinBorrowsOnlyAvailableEdgesAndLeavesReservationsUnchanged) {
  Router r;
  auto hints = std::make_shared<livehd::gcell::Hints>();
  hints->cols = 4;
  hints->rows = 1;
  r.hints = hints;
  r.leftovers = true;
  r.opt.gcell_bind = true;
  using Ledger = livehd::gcell::Route_ledger;
  r.route_ledger.emplace(4, 1, std::vector<int>{1, 0, 1, 0, 0, 0, 0, 0}, std::vector<Ledger::Path>{{0}});
  EXPECT_TRUE(r.ledger_binds());
  std::vector<int> extra;
  EXPECT_TRUE(r.extend_pin_guide(0, 1, 2, extra));
  EXPECT_NE(std::ranges::find(extra, 2), extra.end());
  EXPECT_EQ(r.route_ledger->usage(2), 0);
  EXPECT_EQ(r.route_ledger->path(0), Ledger::Path{0});
  extra.clear();
  EXPECT_FALSE(r.extend_pin_guide(0, 1, 3, extra));
  EXPECT_TRUE(extra.empty());
  EXPECT_EQ(r.route_ledger->path(0), Ledger::Path{0});
}

TEST(RouteCost, AMinimumAreaLandingCanExtendAwayFromADeniedGcellEdge) {
  auto r = mux_router();
  auto hints = std::make_shared<livehd::gcell::Hints>();
  hints->tile_w = 10000;
  hints->tile_h = 20000;
  hints->cols = 4;
  hints->rows = 1;
  r.hints = hints;
  using Ledger = livehd::gcell::Route_ledger;
  r.route_ledger.emplace(4, 1, std::vector<int>(8, 0), std::vector<Ledger::Path>(r.nets.size()));
  const int net = net_index(r, "a2");
  const int metal = layer_index(r, "met3");
  ASSERT_GE(net, 0);
  ASSERT_GE(metal, 0);
  ASSERT_TRUE(r.L[metal].horiz);
  for (bool retry : {false, true}) {
    if (retry) {
      r.denied_edges[net].insert(0);
    }
    Router::Undo undo;
    ASSERT_TRUE(r.place(metal, 0, 9900, 9950, net, undo, 300));
    const auto& segments = r.L[metal].tr[0].s;
    const auto landing = std::ranges::find(segments, net, &Seg::net);
    ASSERT_NE(landing, segments.end());
    EXPECT_EQ(landing->hi - landing->lo, 300);
    EXPECT_EQ(landing->hi < 10000, retry);
    EXPECT_LE(landing->lo, 9900);
    EXPECT_GE(landing->hi, 9950);
    r.restore(undo);
  }
}

TEST(RouteCost, UpperMetalChecksBranchSpanForDataAndWireAndViaRcForBoth) {
  Router r;
  r.fp.dbu = 1000;
  r.row_h = 1000;
  r.L.resize(4);
  r.CL.resize(4);
  r.opt = livehd::routing::parse_settings({"--hi-cost", "0.8", "--clock-trunk-discount", "0.5", "--trunk-min-rows", "32"});
  // The LEF supplies no wire electrical data. The RC file characterizes unnamed-by-policy layers and cuts.
  r.opt.wire_rc_file = write("branch_rc.tcl",
                             "set_cmd_units -resistance ohm -capacitance ff\n"
                             "set_layer_rc -layer localH -resistance 10 -capacitance 1\n"
                             "set_layer_rc -layer localV -resistance 10 -capacitance 1\n"
                             "set_layer_rc -layer upperH -resistance 2 -capacitance 1\n"
                             "set_layer_rc -layer upperV -resistance 1 -capacitance 12\n"
                             "set_layer_rc -via cut1 -resistance 7\n"
                             "set_layer_rc -via cut2 -resistance 5\n");
  const std::array<std::string, 4> names{"localH", "localV", "upperH", "upperV"};
  for (size_t l = 0; l < names.size(); ++l) {
    r.L[l].horiz = l % 2 == 0;
    r.L[l].name = names[l];
    r.tech.layers[names[l]].direction = r.L[l].horiz ? "HORIZONTAL" : "VERTICAL";
    r.CL[l].name = "cut" + std::to_string(l);
    r.tech.cut_layers[r.CL[l].name].resistance = 2;
  }
  r.setup_trunk_costs();
  const auto cost = [&](bool clock, int64_t dx, int64_t dy, unsigned access = 1u) {
    return r.branch_layer_costs(clock, {dx, dy}, access, access);
  };
  EXPECT_DOUBLE_EQ(cost(false, 32000, 0)[2], .8);
  EXPECT_DOUBLE_EQ(cost(false, 31999, 100000)[2], 1);  // perpendicular distance cannot buy the horizontal layer
  r.row_h *= 2;
  EXPECT_DOUBLE_EQ(cost(false, 32000, 0)[2], 1);
  EXPECT_DOUBLE_EQ(cost(false, 64000, 0)[2], .8);
  EXPECT_DOUBLE_EQ(cost(true, 3000, 0)[2], 1);  // 3 um: the wire saves exactly the resistance of the two via stacks
  EXPECT_DOUBLE_EQ(cost(true, 3001, 0)[2], .4);
  EXPECT_DOUBLE_EQ(cost(true, 1000, 0, 1u << 2)[2], .4);  // already on the upper layer at both ends
  EXPECT_DOUBLE_EQ(cost(true, 5000, 0)[0], 1);
  EXPECT_DOUBLE_EQ(cost(true, 0, 100000, 1u << 1)[3], 1);  // lower R alone is insufficient
  r.opt.via_cap_ff = 2;
  EXPECT_DOUBLE_EQ(cost(true, 3001, 0)[2], 1);
  r.CL[1].resistance = -1;
  EXPECT_DOUBLE_EQ(cost(true, 90000, 0)[2], 1);  // an uncharacterized cut is not free
  r.L[0].wire_rc = {};
  EXPECT_DOUBLE_EQ(cost(true, 90000, 0, 1u << 2)[2], 1);  // need a characterized lower alternative
  // The ordinary upper-metal price can already be lower than a local escape
  // layer's price. Its RC and row gates also apply at the default settings.
  r.opt.hi_cost = 1;
  r.opt.clock_trunk_discount = 0;
  r.opt.via_cap_ff = 0;
  r.L[0].cost = 1.2;
  r.setup_trunk_costs();
  EXPECT_DOUBLE_EQ(cost(false, 63999, 0)[2], 1.2);
  EXPECT_DOUBLE_EQ(cost(false, 64000, 0)[2], 1.);
  EXPECT_DOUBLE_EQ(cost(true, 3000, 0)[2], 1.2);
  EXPECT_DOUBLE_EQ(cost(true, 3001, 0)[2], 1.);
  EXPECT_THROW(livehd::routing::parse_settings({"--trunk-min-rows", "0"}), std::invalid_argument);
}

TEST(RouteTrace, EscapesDefNamesInJson) {
  EXPECT_EQ(R"("u\\[5\\]/pin")", Router::anim_name(R"(u\[5\]/pin)"));
  EXPECT_EQ(R"("a\"b\tc")", Router::anim_name("a\"b\tc"));
}

TEST(RouteCost, ClockDiscountRanksCompetingUpperLayersByBranchDelay) {
  Router r;
  r.fp.dbu = r.row_h = 1000;
  r.opt.clock_trunk_discount = 0.4;
  r.L.resize(5);
  r.CL.resize(5);
  for (int l = 0; l < 5; ++l) {
    auto& layer = r.L[l];
    layer.horiz = l % 2 == 0;
    layer.upper = l >= 2;
    layer.wire_rc.r = 10 - 2 * l;
    layer.wire_rc.c = 1;
    r.CL[l].resistance = 1;
  }
  const auto cost = [&](bool clock) { return r.branch_layer_costs(clock, {100000, 0}, 1, 1); };
  // Local, first upper and top horizontal layers have total resistance 1000, 604 and 208.
  EXPECT_DOUBLE_EQ(cost(true)[4], 0.6);
  EXPECT_DOUBLE_EQ(cost(true)[2], 1. - 0.4 * 208. / 604.);
  EXPECT_DOUBLE_EQ(cost(true)[0], 1.);
  EXPECT_DOUBLE_EQ(cost(false)[2], 1.);
  EXPECT_DOUBLE_EQ(cost(false)[4], 1.);
  r.opt.clock_trunk_discount = 0;
  EXPECT_DOUBLE_EQ(cost(true)[2], 1.);
  EXPECT_DOUBLE_EQ(cost(true)[4], 1.);
  r.opt.clock_trunk_discount = 0.4;
  r.CL[4].resistance = 1000;
  EXPECT_DOUBLE_EQ(cost(true)[2], 0.6);
  EXPECT_DOUBLE_EQ(cost(true)[4], 1.);
}

TEST(RouteRules, ClockSpacingReservesLongUpperWiresAndKeepsPinAccessFree) {
  Router r;
  r.first_signal = 1;
  r.L.resize(5);
  r.nets.resize(1);
  r.resize_touched();
  r.keep_tracks.resize(1);
  auto& net = r.nets[0];
  net.clock = true;
  net.bbox_hp = 10000;
  for (int l : {1, 2, 3, 4}) {
    auto& layer = r.L[l];
    layer.tc = {0, 100, 200};
    layer.tr.resize(3);
    layer.pitch = 100;
    layer.minlen = 1;
    layer.tr[1].s.push_back({0, l == 4 ? 799 : 800, 0});
    r.tracks_for(0, l).insert(1);
  }
  r.reserve_spacing(0);
  EXPECT_TRUE(r.keep_tracks[0].empty());
  r.opt = livehd::routing::parse_settings({"--clock-trunk-spacing"});
  net.bbox_hp = r.opt.space_min_len - 1;
  r.reserve_spacing(0);
  EXPECT_TRUE(r.keep_tracks[0].empty());
  net.bbox_hp = r.opt.space_min_len;
  r.reserve_spacing(0);
  ASSERT_EQ(r.keep_tracks[0].size(), 2u);
  for (int t : {0, 2}) {
    EXPECT_TRUE(r.L[1].tr[t].s.empty());
    EXPECT_TRUE(r.L[2].tr[t].s.empty());
    ASSERT_EQ(r.L[3].tr[t].s.size(), 1u);
    EXPECT_EQ(r.L[3].tr[t].s.front().net, Router::keep_of(0));
    EXPECT_TRUE(r.L[4].tr[t].s.empty());
  }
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

TEST(RouteRules, PairRetryChangesSearchDirectionWithoutReorderingPins) {
  for (int pin : {0, 1}) {
    auto r = mux_router();
    r.resize_touched();
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int ni = net_index(r, "a2");
    ASSERT_GE(ni, 0);
    auto& net = r.nets[ni];
    ASSERT_EQ(net.pins.size(), 2U);
    const auto driver = net.pins[0].name;
    net.fail_why = "budget";
    net.fail_pin = pin;
    ASSERT_TRUE(r.route_net(ni)) << net.fail_why;
    EXPECT_EQ(r.stat["pair_direction_retries"], pin);
    EXPECT_EQ(net.pins[0].name, driver);
    for (const auto& p : net.pins) {
      EXPECT_TRUE(p.conn);
      EXPECT_GE(p.used, 0);
    }
  }
}

TEST(RouteRules, BlockedLandingsSkipSearchUntilTheTrackIsFreed) {
  const std::string comps
      = "COMPONENTS 3 ;\n- drv sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        "- a sky130_fd_sc_hd__inv_1 + PLACED ( 11040 2720 ) FS ;\n"
        "- b sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
  const auto def = write("blocked_landings.def", frame(comps, "NETS 1 ;\n- n ( drv Y ) ( a A ) ( b A ) ;\nEND NETS\n"));
  for (int blocked_pin : {0, 2}) {
    Router r;
    r.opt.retry_failed_branch = true;
    r.setup(lefs(), def);
    r.resize_touched();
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

TEST(RouteRules, LandingProbeFindsOnlyARippableSignalAndLeavesItsMetal) {
  auto r = mux_router();
  r.probe_skip.resize(r.nets.size());
  r.opt.ripup = 1;
  const int ni = net_index(r, "a2"), other = net_index(r, "s0");
  ASSERT_GE(ni, 0);
  ASSERT_GE(other, 0);
  auto& owner = r.nets[other];
  owner.selected = owner.routed = true;
  owner.slack = 1;
  // One direct pin landing on a clear met1 track, away from the mux's own escape reservations.
  Pin pin;
  Cand c;
  c.t = 5;
  c.s = int(r.L[0].stops.size() / 2);
  r.xy(0, c.t, c.s, c.x, c.y);
  pin.cands = {c};
  ASSERT_TRUE(r.cand_ok(ni, c));
  EXPECT_EQ(r.landing_owner(ni, pin), -1);
  const int at = r.L[c.L].stops[c.s];
  r.block(c.L, c.t, at - 1, at + 1, other);
  ASSERT_FALSE(r.cand_ok(ni, c));
  ASSERT_TRUE(r.own_at(c.L, c.t, other, at));
  ASSERT_EQ(r.find_blockers(ni, pin), std::vector<int>{other});
  EXPECT_EQ(r.landing_owner(ni, pin), other);
  EXPECT_FALSE(r.probing);
  EXPECT_FALSE(r.cand_ok(ni, c));
  owner.held = true;
  EXPECT_EQ(r.landing_owner(ni, pin), -1);
  owner.held = false;
  owner.clock = true;
  EXPECT_EQ(r.landing_owner(ni, pin), -1);
}

TEST(RouteRules, CrossingProbeAndRejectedRepairPreserveFailedNetsPocket) {
  auto r = mux_router();
  r.resize_touched();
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

TEST(RouteRules, TrappedMuxInputRetriesAtThePinEdge) {
  auto comps = kMux;
  for (auto pos = comps.find("PLACED"); pos != std::string::npos; pos = comps.find("PLACED")) {
    comps.replace(pos, 6, "FIXED");
  }
  const auto def = write("mux_edge.def", frame(comps, "NETS 1 ;\n- a2 ( u0 A2 ) ( u1 Y ) + USE SIGNAL ;\nEND NETS\n"));
  Router r;
  r.setup(lefs(), def);
  const int ni = net_index(r, "a2");
  ASSERT_GE(ni, 0);
  // Neighbouring signal pads close the left met2 column. On the right
  // column the central landing would leave a notch between the two pads.
  r.obstacle("met1", {9375, 3795, 9665, 4025}, -1);
  r.obstacle("met1", {10715, 3795, 11005, 4025}, -1);
  r.run();
  const auto& net = r.nets[ni];
  ASSERT_TRUE(net.routed) << net.fail_why;
  const auto input = std::ranges::find(net.pins, "A2", &Pin::lef);
  ASSERT_NE(input, net.pins.end());
  EXPECT_TRUE(input->extra_access);
  ASSERT_GE(input->used, 0);
  EXPECT_GT(input->cands[input->used].x, kCellX + 5415);
}

TEST(RouteRules, MinimaxA2JogToTheNearMet2TrackPassesEnclosureAndCutRules) {
  auto r = mux_router();
  const int ni = net_index(r, "a2");
  ASSERT_GE(ni, 0);
  const int y = kCellY + 1190, x_pin = kCellX + 5415, x_via = kCellX + 5290;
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
  const int t = Router::find(m1.tc, y);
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
  const int k = 4;                                 // via4 joins met4 and met5
  const int t = 5, x = ly.tc[t], y = 1700 + 3400;  // a met4 track and a met5 track crossing
  const auto pad = r.pad_rect(k, m4, x, y, 0);
  EXPECT_EQ(pad.xh - pad.xl, 1180);
  // Net 1's wire ends on the next met4 track, 0.18 um below the pad's bottom edge.
  Router::Undo undo;
  const int end = pad.yl - 180;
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
// route.detour_max: a path longer than detour_max times its reference (the distance between its ends,
// plus 16 pitches without gcell hints) fails as "detour"; a loose bound routes the same net; the ratio is counted
// either way.
TEST(RouteRules, MustJoinAllPortsRoutesASingleLogicalEndpoint) {
  auto libraries = lefs();
  libraries.push_back(write("split.lef", R"(VERSION 5.8 ;
PROPERTYDEFINITIONS
  PIN LEF58_MUSTJOINALLPORTS STRING ;
END PROPERTYDEFINITIONS
MACRO split
  CLASS CORE ; ORIGIN 0 0 ; SIZE 2.76 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
  PIN A
    DIRECTION INPUT ; USE SIGNAL ;
    PROPERTY LEF58_MUSTJOINALLPORTS "MUSTJOINALLPORTS ;" ;
    PORT LAYER li1 ; RECT 0.15 0.5 0.75 2.2 ; END
    PORT LAYER li1 ; RECT 1.6 0.5 2.2 2.2 ; END
  END A
END split
END LIBRARY
)"));
  const auto def = write(
      "split.def", frame("COMPONENTS 1 ;\n- a split + PLACED ( 4600 2720 ) FS ;\nEND COMPONENTS\n", "NETS 1 ;\n- loop ( a A ) + USE SIGNAL ;\nEND NETS\n"));
  Router r;
  r.setup(libraries, def);
  const int net = net_index(r, "loop");
  ASSERT_GE(net, 0);
  ASSERT_EQ(r.nets[net].pins.size(), 2u);
  ASSERT_NE(r.nets[net].pins[0].port, r.nets[net].pins[1].port);
  r.resize_touched();
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  ASSERT_TRUE(r.route_net(net)) << r.nets[net].fail_why;
  const auto output = (tmp_dir() / "split-routed.def").string();
  r.write_def(def, output);
  const auto routed = ph::read_def(output);
  ASSERT_TRUE(ph::check_route_connectivity(r.tech, routed, routed.nets.at(0)).connected);
}
TEST(RouteRepair, LegalizationStartsAdoptedWiresAtTheirExistingPins) {
  const auto def = write("adopt.def", frame(kMux, kNets));
  Router r;
  r.setup(lefs(), def);
  const int net = net_index(r, "a2");
  ASSERT_GE(net, 0);
  r.resize_touched();
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  ASSERT_TRUE(r.route_net(net)) << r.nets[net].fail_why;
  const auto output = (tmp_dir() / "adopt-routed.def").string();
  r.write_def(def, output);

  Router retry;
  retry.opt.adopt = true;
  retry.opt.prelegal = true;
  retry.setup(lefs(), output);
  ASSERT_EQ(retry.stat["adopt_nets"], 1);
  for (const auto& pin : retry.nets[net].pins) {
    ASSERT_GE(pin.comp, 0);
    const auto& cell = retry.cinfo[pin.comp];
    EXPECT_TRUE(cell.settled);
    EXPECT_TRUE(cell.movable);
    EXPECT_FALSE(cell.fixed_wire);
    EXPECT_FALSE(pin.cands.empty());
  }
}

TEST(RouteRules, PartialRouteProtectsCellPinsOutsideTheCohort) {
  auto libraries = lefs();
  libraries.push_back(write("outside.lef", R"(VERSION 5.8 ;
MACRO outside
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
  PIN A
    DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER met1 ; RECT 0.07 2.14 1.31 2.34 ;
    END
  END A
END outside
END LIBRARY
)"));
  const auto def = write("outside.def", frame("COMPONENTS 2 ;\n- a outside + PLACED ( 4600 0 ) N ;\n- b outside + PLACED ( 9200 0 ) N ;\nEND COMPONENTS\n",
                                               "NETS 1 ;\n- crossing ( a A ) ( b A ) ;\nEND NETS\n"));
  Router r;
  r.opt.only = write("empty-cohort.txt", "");
  r.setup(libraries, def);
  ASSERT_TRUE(r.nets.at(0).skip);
  const int l = layer_index(r, "met1");
  ASSERT_GE(l, 0);
  const int t = r.find(r.L[l].tc, 2210);
  ASSERT_GE(t, 0);
  int lo, hi;
  EXPECT_FALSE(r.free_range(l, t, 0, 5200, lo, hi));
}

TEST(RouteRules, InteriorSupplyStrapBelongsToTheCellAndDoesNotBlockTheRow) {
  auto libraries = lefs();
  libraries.push_back(write("island.lef", R"(VERSION 5.8 ;
MACRO island
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.38 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
  PIN VPWR
    DIRECTION INOUT ; USE POWER ;
    PORT
      LAYER met1 ; RECT 0 2.48 1.38 2.96 ;
    END
  END VPWR
  PIN KAPWR
    DIRECTION INOUT ; USE POWER ;
    PORT
      LAYER met1 ; RECT 0.07 2.14 1.31 2.34 ;
    END
  END KAPWR
END island
END LIBRARY
)"));
  Router r;
  r.setup(libraries, write("island.def", frame("COMPONENTS 1 ;\n- a island + FIXED ( 4600 0 ) N ;\nEND COMPONENTS\n", "NETS 0 ;\nEND NETS\n")));
  ASSERT_TRUE(r.upper_metal(0));
  const int l = layer_index(r, "met1");
  ASSERT_GE(l, 0);
  const int t = r.find(r.L[l].tc, 2210);
  ASSERT_GE(t, 0);
  int lo, hi;
  EXPECT_FALSE(r.free_range(l, t, 0, 5200, lo, hi));
  EXPECT_TRUE(r.free_range(l, t, 0, 15100, lo, hi));
}

TEST(RouteRules, DoubleHeightCellRailsAreCarriedByTheRows) {
  auto libraries = lefs();
  libraries.push_back(write("double.lef", R"(VERSION 5.8 ;
MACRO double
  CLASS CORE ; ORIGIN 0 0 ; SIZE 1.38 BY 5.44 ; SYMMETRY X Y ; SITE unithd ;
  PIN VGND
    DIRECTION INOUT ; USE GROUND ;
    PORT
      LAYER met1 ; RECT 0 -0.24 1.38 0.24 ;
      LAYER met1 ; RECT 0 5.2 1.38 5.68 ;
    END
  END VGND
  PIN VPWR
    DIRECTION INOUT ; USE POWER ;
    PORT
      LAYER met1 ; RECT 0 2.48 1.38 2.96 ;
    END
  END VPWR
END double
END LIBRARY
)"));
  Router r;
  r.setup(libraries, write("double.def", frame("COMPONENTS 1 ;\n- a double + FIXED ( 4600 0 ) N ;\nEND COMPONENTS\n", "NETS 0 ;\nEND NETS\n")));
  EXPECT_FALSE(r.upper_metal(0));
}

TEST(RouteRules, UnusedUpperPinStrapIsNotAnIsolatedDefWire) {
  auto libraries = lefs();
  libraries.push_back(write("strap.lef", R"(VERSION 5.8 ;
MACRO strap
  CLASS CORE ; ORIGIN 0 0 ; SIZE 2.76 BY 2.72 ; SYMMETRY X Y ; SITE unithd ;
  PIN A
    DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER li1 ; RECT 0.15 0.5 0.75 2.2 ;
      LAYER met1 ; RECT 1.2 0.44 2.2 0.58 ;
    END
  END A
END strap
END LIBRARY
)"));
  const auto def = write("strap.def", frame("COMPONENTS 2 ;\n- a strap + PLACED ( 20240 2720 ) FS ;\n"
                                            "- b sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\nEND COMPONENTS\n",
                                            "NETS 1 ;\n- n ( a A ) ( b Y ) + USE SIGNAL ;\nEND NETS\n"));
  Router r;
  r.setup(libraries, def);
  const int net = net_index(r, "n");
  ASSERT_GE(net, 0);
  r.run();
  ASSERT_TRUE(r.nets[net].routed);
  ASSERT_EQ(r.own[net].size(), 1u);
  const auto output = (tmp_dir() / "strap_out.def").string();
  r.write_def(def, output);
  ASSERT_GT(r.nets[net].wire_dbu, 0);
  const auto first = r.stat;
  r.quality_stats();
  r.write_def(def, output);
  EXPECT_EQ(first, r.stat) << "rewriting a route must not count its wires, vias or quality twice";
  const auto routed = ph::read_def(output);
  EXPECT_TRUE(ph::check_route_connectivity(r.tech, routed, routed.nets.at(0)).connected);
  EXPECT_EQ(text(output).find("met1 ( 21440 4930 0 ) ( 22440 * 0 )"), std::string::npos);

  const auto& strap = r.own[net].front();
  const auto& pin = r.nets[net].pins[strap.pin];
  Cand contact;
  contact.L = strap.l;
  contact.t = strap.t;
  contact.x = strap.lo;
  EXPECT_EQ(r.contact_along(net, pin, contact), strap.lo + r.grid);
  contact.x = strap.hi;
  EXPECT_EQ(r.contact_along(net, pin, contact), strap.hi - r.grid);
  contact.cut = 1;
  EXPECT_EQ(r.contact_along(net, pin, contact), strap.hi);

  // Undoing an attempt to open a site must release the cell's net-owned strap as well
  // as the cell-owned obstructions. A later rip must not resurrect the old strap.
  const auto old = strap;
  const int cell = pin.comp;
  ASSERT_GE(cell, 0);
  const auto occupancy = r.tile_pins;
  r.rip(net);
  r.unsettle(cell);
  EXPECT_TRUE(r.own[net].empty());
  r.rip(net);
  EXPECT_FALSE(std::ranges::any_of(r.L[old.l].tr[old.t].s, [&](const auto& seg) { return seg.net == net; }));
  r.apply_site(cell, 20240, 2720);
  ASSERT_EQ(r.own[net].size(), 1u);
  EXPECT_EQ(r.tile_pins, occupancy);
  r.move_cell(cell, 20240, 2720);
  EXPECT_EQ(r.own[net].size(), 1u);
  EXPECT_EQ(r.tile_pins, occupancy);
  const int other = r.nets[net].pins.front().comp;  // driver, with no upper strap
  ASSERT_NE(other, cell);
  ASSERT_GE(other, 0);
  const auto pose = r.fp.components[other].place;
  r.move_cell(other, int(pose.x), int(pose.y));
  EXPECT_EQ(r.tile_pins, occupancy);
}

TEST(RouteRules, WidthViaMapDropsPinLandingsThatNeedAnotherVia) {
  // A2 is a 0.33 um wide li1 bar. The stack has one pin via, chosen for default-width metal.
  const auto landings = [](const std::string& name, const std::string& map) {
    auto libraries = lefs();
    libraries.push_back(
        write(name, "VERSION 5.8 ;\nPROPERTYDEFINITIONS\n LIBRARY LEF58_METALWIDTHVIAMAP STRING \"" + map + "\" ;\nEND PROPERTYDEFINITIONS\nEND LIBRARY\n"));
    Router r;
    r.setup(libraries, write("mux.def", frame(kMux, kNets)));
    EXPECT_EQ(r.CL[0].via, "L1M1_PR");
    const auto& pins = r.nets[net_index(r, "a2")].pins;
    const auto a2 = std::find_if(pins.begin(), pins.end(), [](const Pin& p) { return p.lef == "A2"; });
    return std::pair{a2->cands.size(), r.stat["pin_landings_width_via_map"]};
  };
  const auto plain = landings("via_map_plain.lef", "METALWIDTHVIAMAP VIA mcon 0.17 0.14 L1M1_PR ;");
  EXPECT_GT(plain.first, 0u);
  EXPECT_EQ(plain.second, 0);
  const auto wide = landings("via_map_wide.lef", "METALWIDTHVIAMAP VIA mcon 0.17 0.14 L1M1_PR VIA mcon 0.3 0.4 0.14 0.14 L1M1_PR_C ;");
  EXPECT_EQ(wide.first, 0u);
  EXPECT_GT(wide.second, 0);
}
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
    r.resize_touched();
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

// route.detour_waive_after: the bound holds in pass 0 and the retry however often the net ended on it; in a repair pass a
// net that already ended on it that many times is routed without it (an open net is worse than a long way).
TEST(RouteRules, DetourBoundIsWaivedForANetThatKeepsEndingOnIt) {
  const std::string comps
      = "COMPONENTS 2 ;\n- u0 sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
        "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
  const std::string nets = "NETS 1 ;\n- a ( u0 A ) ( u1 Y ) + USE SIGNAL ;\nEND NETS\n";
  for (const int waive_after : {0, 2}) {
    SCOPED_TRACE(waive_after);
    Router r;
    r.opt.detour_max = 0.2;
    r.opt.detour_waive_after = waive_after;
    r.setup(lefs(), write("detour_waive.def", frame(comps, nets)));
    r.resize_touched();
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int a = net_index(r, "a");
    ASSERT_GE(a, 0);
    for (int attempt = 0; attempt < 3; ++attempt) {  // pass 0: the bound holds
      EXPECT_FALSE(r.route_net(a));
      EXPECT_EQ(r.nets[a].fail_why, "detour");
    }
    EXPECT_EQ(r.nets[a].detour_fails, 3);
    EXPECT_EQ(r.stat["detour_waived"], 0);
    r.route_phase = rb_ripup;  // a repair pass after the retry
    const bool routed = r.route_net(a);
    EXPECT_EQ(routed, waive_after > 0) << r.nets[a].fail_why;
    EXPECT_EQ(r.stat["detour_waived"] > 0, waive_after > 0);
  }
}
}  // namespace

namespace {
TEST(RouteRules, TerminalStopFitsAFullWidthJogOrKeepsTheNarrowLanding) {
  EXPECT_EQ(terminal_stop(100, 140, 40, 5), 120);
  EXPECT_EQ(terminal_stop(101, 160, 40, 5), 125);
  EXPECT_EQ(terminal_stop(-159, -100, 40, 5), -135);
  EXPECT_EQ(terminal_stop(101, 109, 40, 5), 105);
  EXPECT_GT(terminal_stop(101, 104, 40, 5), 104);
}

TEST(RouteRules, CoordinatedRouteReachesAPinBetweenCrossingTracks) {
  const std::string pins
      = "COMPONENTS 0 ;\nEND COMPONENTS\nPINS 2 ;\n"
        "- a + NET n + DIRECTION INPUT + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 5780 ) N ;\n"
        "- b + NET n + DIRECTION OUTPUT + LAYER met3 ( -60 -150 ) ( 0 150 ) + PLACED ( 30360 5780 ) N ;\nEND PINS\n";
  const auto def = write("terminal_between_tracks.def", frame(pins, "NETS 1 ;\n- n ( PIN a ) ( PIN b ) ;\nEND NETS\n"));
  for (bool repair : {false, true}) {
    Router r;
    r.opt.gcell_repair = repair;
    r.setup(lefs(), def);
    const auto& pin = r.nets.at(net_index(r, "n")).pins.at(1);
    ASSERT_EQ(pin.name, "b");
    if (!repair) {
      EXPECT_TRUE(pin.cands.empty());
      continue;
    }
    ASSERT_FALSE(pin.cands.empty());
    for (const auto& c : pin.cands) {
      EXPECT_GE(c.x, 30300);
      EXPECT_LE(c.x, 30360);
      EXPECT_EQ(r.L[c.L].stop_up[c.s], -1);
      EXPECT_EQ(r.L[c.L].stop_dn[c.s], -1);
    }
  }
  // A partial worker and its final repair do not load global routing hints.
  for (bool worker : {true, false}) {
    Router r;
    if (worker) {
      r.opt.only = write("terminal-cohort.txt", "n\n");
    } else {
      r.opt.reserve = true;
    }
    r.setup(lefs(), def);
    const auto& pin = r.nets.at(net_index(r, "n")).pins.at(1);
    ASSERT_FALSE(pin.cands.empty());
    for (const auto& c : pin.cands) {
      EXPECT_GE(c.x, 30300);
      EXPECT_LE(c.x, 30360);
      EXPECT_EQ(r.L[c.L].stop_up[c.s], -1);
      EXPECT_EQ(r.L[c.L].stop_dn[c.s], -1);
    }
  }
}

// Two bars on adjacent tracks need a detour: two cuts at the same column would
// violate the cut spacing. A slightly dearer arrival can finish the connection.
TEST(RouteRules, NearbyTerminalsRetryDistinctViaApproachesInTheLocalWindow) {
  const std::string pins
      = "COMPONENTS 0 ;\nEND COMPONENTS\nPINS 2 ;\n"
        "- a + NET n + DIRECTION INPUT + USE SIGNAL + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 5780 ) N ;\n"
        "- b + NET n + DIRECTION OUTPUT + USE SIGNAL + LAYER met3 ( -300 -150 ) ( 300 150 ) + PLACED ( 300 6460 ) N ;\nEND PINS\n";
  const auto def = write("terminal_pair.def", frame(pins, "NETS 1 ;\n- n ( PIN a ) ( PIN b ) ;\nEND NETS\n"));
  for (bool retry : {false, true}) {
    SCOPED_TRACE(retry);
    Router r;
    r.opt.port_access_retry = retry;
    r.opt.ladder = 2;
    r.opt.budget_retry_mult = 10;
    r.opt.max_expand = 1;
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
    r.resize_touched();
    r.probe_skip.assign(r.nets.size(), 0);
    r.keep_tracks.resize(r.nets.size());
    const int ni = net_index(r, "n");
    ASSERT_GE(ni, 0);
    EXPECT_EQ(r.route_net(ni), retry) << r.nets[ni].fail_why;
    EXPECT_EQ(r.stat["terminal_exact_retries"], int(retry));
  }
}

// With RECTONLY, a jog on a blocked port track would join the bar and landing into a nonrectangular polygon.
// Exercise the same edge pin with and without the layer rule.
TEST(RouteRules, TwoPortJogsDoNotEncloseASliverBetweenTheSamePairOfTracks) {
  const std::string comps
      = "COMPONENTS 1 ;\n- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n"
        "PINS 1 ;\n- p + NET p + DIRECTION INPUT + USE SIGNAL + LAYER met2 ( -70 -245 ) ( 70 245 ) + PLACED ( 4830 245 ) N ;\nEND PINS\n";
  Router r;
  r.setup(lefs(), write("two_jogs.def", frame(comps, "NETS 1 ;\n- p ( PIN p ) ( u1 A ) + USE SIGNAL ;\nEND NETS\n")));
  const int ni = net_index(r, "p");
  ASSERT_GE(ni, 0);
  const auto& pins = r.nets[ni].pins;
  const auto port = std::ranges::find_if(pins, [](const Pin& p) { return p.comp < 0; });
  ASSERT_NE(port, pins.end());
  const int pi = int(port - pins.begin());
  ASSERT_FALSE(r.tech.layers.at("met2").rules.min_enclosed_area.empty());
  ASSERT_TRUE(r.port_jog(ni, pi));
  ASSERT_TRUE(r.port_jog(ni, pi));
  const auto& a = r.jogs.front();
  const auto& b = r.jogs.back();
  EXPECT_NE(std::min(a.t, a.ta), std::min(b.t, b.ta));
}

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
    Router r;
    r.setup({tlef_path, lefs()[1]}, write("port.def", frame(comps, nets)));
    const int m3 = layer_index(r, "met3");
    ASSERT_GE(m3, 0);
    EXPECT_EQ(r.L[m3].rect_only, rect_only);
    const int ni = net_index(r, "p");
    ASSERT_GE(ni, 0);
    const auto port = std::find_if(r.nets[ni].pins.begin(), r.nets[ni].pins.end(), [](const Pin& p) { return p.comp < 0; });
    ASSERT_NE(port, r.nets[ni].pins.end());
    const int pi = int(port - r.nets[ni].pins.begin());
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
// A port bar does not end on a track band: a met1 bar 0.595 um down from the top edge ends 15 nm under the band of
// its last track. The track segments that stand for it start at the band, 0.14 um from the M1M2 pad of a via on the
// next track, while the bar itself is 0.125 um from that pad.
TEST(RouteRules, PortBarKeepsTheSpacingFromAViaPadOfAnotherNetOnTheNextTrack) {
  const std::string comps
      = "COMPONENTS 1 ;\n- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n"
        "PINS 1 ;\n- p + NET p + DIRECTION INPUT + USE SIGNAL + LAYER met1 ( -70 -595 ) ( 70 0 ) + PLACED ( 4830 10880 ) N ;\n"
        "END PINS\n";
  Router r;
  r.setup(lefs(), write("port_bar.def", frame(comps, "NETS 1 ;\n- p ( PIN p ) ( u1 A ) + USE SIGNAL ;\nEND NETS\n")));
  const int m1 = layer_index(r, "met1");
  ASSERT_EQ(m1, 0);
  const auto& ly = r.L[m1];
  ASSERT_GT(ly.bump, 0);
  const int ni = net_index(r, "p");
  ASSERT_GE(ni, 0);
  r.nets.resize(r.nets.size() + 1);  // another net, by index only
  const int other = int(r.nets.size()) - 1;
  const int inside = 10370, next = 10030;  // the last track inside the bar (band from 10300, bar from 10285), the one under it
  ASSERT_NE(std::find(ly.tc.begin(), ly.tc.end(), inside), ly.tc.end());
  ASSERT_NE(std::find(ly.tc.begin(), ly.tc.end(), next), ly.tc.end());
  EXPECT_FALSE(r.cut_ok(1, 4830, next, other)) << "the pad would end 0.125 um under the bar";
  EXPECT_TRUE(r.cut_ok(1, 4830, next - ly.pitch, other)) << "one track further";
  EXPECT_TRUE(r.cut_ok(1, 4830 + 2 * 460, next, other)) << "past the spacing along the track";
}
}  // namespace

namespace {
// When the cell comes after the via, the met1 tab at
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
  const int t = 10, x = 4830, below = ly.tc[t], above = ly.tc[t + 1];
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
// The verify's metal spacing and RECTONLY checks on violations written into a DEF, one per family the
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
  const std::vector<std::vector<std::string>> configurations{
      {},
      {"--verify"},
      {"--verify", "--verify-repair", "1"}
  };
  for (const auto& args : configurations) {
    ph::Floorplan parsed;
    auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings(args), &parsed);
    ASSERT_EQ(parsed.nets.size(), 1U);
    ASSERT_FALSE(parsed.nets.front().wires.empty()) << result.stats;
    EXPECT_NO_THROW(ph::verify_def_roundtrip(ph::read_def(request.output_def), parsed));
  }
}

bool same_floorplan(const ph::Floorplan& a, const ph::Floorplan& b) {
  return a.design == b.design && a.dbu == b.dbu && a.die == b.die && a.rows == b.rows && a.tracks == b.tracks && a.components == b.components
         && a.terminals == b.terminals && a.nets == b.nets && a.blockages == b.blockages && a.vias == b.vias && a.special_nets == b.special_nets
         && a.gcell_grid == b.gcell_grid && a.nondefault_rules == b.nondefault_rules && a.snapshot_blockages == b.snapshot_blockages
         && a.snapshot_ndr == b.snapshot_ndr;
}
// The router reads the DEF it delivered from memory and hands its verify's parse on: the routed floorplan route_frame
// returns is the one read_def gives for the written file, field by field, in every configuration. A BLOCKAGES section
// is read apart by a snapshot read, so that parse is not handed on as read_def's.
TEST(RouteVerify, DeliveredReadsAreThoseOfTheWrittenFile) {
  for (const bool blocked : {false, true}) {
    livehd::routing::Frame request;
    request.lefs = lefs();
    const std::string blockage = blocked ? "BLOCKAGES 1 ;\n- PLACEMENT RECT ( 0 8160 ) ( 2300 10880 ) ;\nEND BLOCKAGES\n" : "";
    request.input_def = write("delivered.def", frame(kMux + blockage, kNets));
    request.output_def = (tmp_dir() / "delivered_out.def").string();
    const std::vector<std::vector<std::string>> configurations{
        {},
        {"--verify"},
        {"--verify", "--via-reduce", "0"},
        {"--verify", "--verify-repair", "1"},
        {"--verify", "--via-reduce", "2", "--via-reduce-min-vias", "0", "--via-reduce-cost", "4", "--via-reduce-work", "0"},
    };
    const auto tech = ph::read_lef(request.lefs);
    for (const auto& args : configurations) {
      ph::Floorplan parsed;
      const auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings(args), &parsed);
      const auto file = ph::read_def(request.output_def);
      ASSERT_EQ(file.blockages.size(), blocked ? 1U : 0U);
      EXPECT_TRUE(same_floorplan(file, parsed)) << blocked << ' ' << result.stats;
      const auto written = text(request.output_def);
      EXPECT_TRUE(same_floorplan(ph::read_def_text(written, request.output_def), file));
      auto snapshot = ph::read_def_snapshot_text(written, request.output_def, &tech);
      EXPECT_TRUE(same_floorplan(snapshot, ph::read_def_snapshot(request.output_def, &tech)));
      EXPECT_EQ(ph::snapshot_as_full_read(snapshot), !blocked);
      EXPECT_TRUE(same_floorplan(snapshot, blocked ? ph::read_def_snapshot(request.output_def, &tech) : file));
    }
  }
  // empty text reads as an empty file does
  const auto empty = write("delivered_empty.def", "");
  const auto outcome = [](const auto& read) -> std::string {
    try {
      return "read " + read().design;
    } catch (const std::exception& e) {
      return e.what();
    }
  };
  EXPECT_EQ(outcome([&] { return ph::read_def_text("", empty); }), outcome([&] { return ph::read_def(empty); }));
}
// A caller that reads the routed DEF later takes the router's own read of it: read_def's floorplan while the file
// still holds what the router wrote, and the file's when a later step rewrote it or the name differs.
TEST(RouteVerify, HandedOnReadIsThatOfTheFileWhenTaken) {
  for (const bool blocked : {false, true}) {
    livehd::routing::Frame request;
    request.lefs = lefs();
    const std::string blockage = blocked ? "BLOCKAGES 1 ;\n- PLACEMENT RECT ( 0 8160 ) ( 2300 10880 ) ;\nEND BLOCKAGES\n" : "";
    request.input_def = write("handed_on.def", frame(kMux + blockage, kNets));
    request.output_def = (tmp_dir() / "handed_on_out.def").string();
    for (const auto& args : std::vector<std::vector<std::string>>{
             {},
             {"--verify"},
             {"--verify", "--via-reduce", "0"}
    }) {
      livehd::routing::Delivered_def delivered;
      const auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings(args), nullptr, &delivered);
      ASSERT_TRUE(delivered.text) << result.stats;
      EXPECT_EQ(*delivered.text, text(request.output_def));
      EXPECT_EQ(bool(delivered.parse), args.size() > 0);
      EXPECT_TRUE(same_floorplan(delivered.take(request.output_def), ph::read_def(request.output_def))) << blocked << ' ' << result.stats;
      EXPECT_FALSE(delivered.text || delivered.parse);  // given up once taken
    }
    livehd::routing::Delivered_def delivered;
    livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), nullptr, &delivered);
    const auto other = write("handed_on_other.def", text(request.output_def));
    EXPECT_TRUE(same_floorplan(delivered.take(other), ph::read_def(other)));
    livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), nullptr, &delivered);
    write("handed_on_out.def", text(request.input_def));  // a later step rewrote the delivered DEF
    EXPECT_TRUE(same_floorplan(delivered.take(request.output_def), ph::read_def(request.input_def)));
  }
}
// The file is compared with the kept text block by block: a change in the first or the last block, or a byte more
// or less, makes it another file, read as such.
TEST(RouteVerify, HandedOnReadComparesTheWholeFile) {
  livehd::routing::Frame request;
  request.lefs = lefs();
  std::string padding;  // comment lines put the components and nets past the first blocks of the comparison
  for (int i = 0; i < 40000; ++i) {
    padding += "# a comment line that spreads the text over more than one block of the comparison\n";
  }
  request.input_def = write("handed_blocks.def", frame(padding + kMux, kNets));
  request.output_def = (tmp_dir() / "handed_blocks_out.def").string();
  for (int change = 0; change < 5; ++change) {
    SCOPED_TRACE(change);
    livehd::routing::Delivered_def delivered;
    const auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), nullptr, &delivered);
    ASSERT_TRUE(delivered.text && delivered.parse) << result.stats;
    auto changed = *delivered.text;
    ASSERT_GT(changed.size(), size_t{3} << 20);
    if (change == 1) {
      changed += "\n";
    } else if (change == 2) {
      changed.pop_back();
    } else if (change == 3) {  // a placement, in the last block
      const auto at = changed.rfind("PLACED ( ");
      ASSERT_NE(at, std::string::npos);
      changed.insert(at + 9, "1");
    } else if (change == 4) {  // the design name, in the first block
      const auto at = changed.find("DESIGN t ;");
      ASSERT_NE(at, std::string::npos);
      changed.replace(at, 10, "DESIGN u ;");
    }
    write("handed_blocks_out.def", changed);
    const auto file = ph::read_def(request.output_def);
    EXPECT_EQ(change == 3 || change == 4, !same_floorplan(file, ph::read_def_text(*delivered.text, request.output_def)));
    EXPECT_TRUE(same_floorplan(delivered.take(request.output_def), file));
  }
}

TEST(RouteVerify, MaxSpacingCountsTheViasLeftAlone) {
  // LEF58_MAXSPACING on the one via of a cut layer does not stop the router: it counts the vias that end up with no
  // other cut of the layer within the distance.
  const auto counts = [](const char* spacing) {
    auto tlef = text("inou/lefdef/tests/data/sky130hd.tlef");
    const std::string definitions = "PROPERTYDEFINITIONS\n", layer = "LAYER via\n  TYPE CUT ;\n";
    tlef.insert(tlef.find(definitions) + definitions.size(), "  LAYER LEF58_MAXSPACING STRING ;\n");
    tlef.insert(tlef.find(layer) + layer.size(), std::string("  PROPERTY LEF58_MAXSPACING \"MAXSPACING ") + spacing + " ;\" ;\n");
    livehd::routing::Frame request;
    request.lefs = {write(std::string("maxspacing_") + spacing + ".tlef", tlef), lefs().at(1)};
    request.input_def = write("maxspacing.def", frame(kMux, kNets));
    request.output_def = (tmp_dir() / "maxspacing_out.def").string();
    ph::Floorplan parsed;
    const auto stats = livehd::routing::route_frame(request, livehd::routing::parse_settings({}), &parsed).stats;
    const auto value = [&](const std::string& key) -> int64_t {
      const auto at = stats.find("\"" + key + "\": ");
      return at == std::string::npos ? 0 : std::stoll(stats.substr(at + key.size() + 4));
    };
    return std::array<int64_t, 3>{value("vias_via"), value("vias_alone_via"), value("cut_rules_not_enforced")};
  };
  const auto far = counts("0.001"), near = counts("100");
  EXPECT_GE(far[0], 2);
  EXPECT_EQ(far[1], far[0]) << "no cut lies within 1 nm of another";
  EXPECT_EQ(far[2], 1);
  EXPECT_EQ(near[0], far[0]);
  EXPECT_EQ(near[1], 0) << "every cut of the frame lies within 100 um";
}

TEST(RouteVerify, PadBesideAnotherNetsPadOnTheNextTrack) {
  const std::string none = "COMPONENTS 0 ;\nEND COMPONENTS\n";
  // The two adjacent met1 tracks straddle the 2720 DBU verification bin boundary.
  const std::string bad = "NETS 2 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR ;\n- b + ROUTED met1 ( 6210 2890 ) L1M1_PR ;\nEND NETS\n";
  const std::string good = "NETS 2 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR ;\n- b + ROUTED met1 ( 6210 3230 ) L1M1_PR ;\nEND NETS\n";
  const std::string same = "NETS 1 ;\n- a + ROUTED met1 ( 6210 2550 ) M1M2_PR\n  NEW met1 ( 6210 2890 ) L1M1_PR ;\nEND NETS\n";
  {
    Router r;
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
    Router r;
    const auto def = write("pads_good.def", frame(none, *nets));
    r.setup(lefs(), def);
    EXPECT_EQ(verify_count(r, def, "verify_metal_spacing"), 0);
    EXPECT_EQ(r.stat["verify_metal_short"], 0);
  }
}
TEST(RouteVerify, PadBesideCellMetal) {
  // mux4_1 in row 0 (N): its met1 obstruction strip lies on the track at 850 with tabs to 965; VPWR's rail starts at 2480
  const std::string comps = "COMPONENTS 1 ;\n- u0 sky130_fd_sc_hd__mux4_1 + PLACED ( 4600 0 ) N ;\nEND COMPONENTS\n";
  const auto run = [&](const char* name, int y_pad, int y_rail_pad) {
    std::ostringstream n;
    n << "NETS 2 ;\n- a + ROUTED met1 ( 6215 " << y_pad << " ) M1M2_PR ;\n- b + ROUTED met1 ( 13000 " << y_rail_pad << " ) M1M2_PR ;\nEND NETS\n";
    Router r;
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
    const auto tlef_path = write(rect_only ? "v_rect_only.tlef" : "v_plain.tlef", tlef);
    // met3 runs along x on tracks at 340 + 680 k; the jog leaves the wire's end for the next track
    const std::string nets
        = "NETS 2 ;\n- a + ROUTED met3 ( 3000 4420 ) ( 9000 4420 )\n  NEW met3 ( 9000 4420 ) ( 9000 5100 ) ;\n"
          "- b + ROUTED met3 ( 3000 7140 ) ( 9000 7140 ) ;\nEND NETS\n";
    Router r;
    const auto def = write("jog.def", frame("COMPONENTS 0 ;\nEND COMPONENTS\n", nets));
    r.setup({tlef_path, lefs()[1]}, def);
    EXPECT_EQ(verify_count(r, def, "verify_rect_only"), rect_only ? 1 : 0);
    EXPECT_EQ(r.stat["verify_metal_spacing"], 0) << "one net's own metal";
  }
}
// A port's metal is metal of its net for the minimum enclosed area: three met2 wires of a net close a 0.067 um^2 hole
// (met2: 0.14) with the net's port bar only. The ports are listed apart from their nets' order, with a net without
// wires before, between and after.
TEST(RouteVerify, PortMetalClosesASmallHole) {
  const auto ring = [](const std::string& net, int x) {  // the port bar spans x - 70 .. x + 70 and y 1000 .. 1490
    const auto at = [](int px, int py) { return "( " + std::to_string(px) + " " + std::to_string(py) + " )"; };
    return "- " + net + " ( PIN " + net + " ) + ROUTED met2 " + at(x, 1420) + " " + at(x + 460, 1420) + "\n  NEW met2 " + at(x + 460, 1420) + " "
           + at(x + 460, 1070) + "\n  NEW met2 " + at(x + 460, 1070) + " " + at(x, 1070) + " ;\n";
  };
  const auto port = [](const std::string& name, const std::string& net, int x) {
    return "- " + name + " + NET " + net + " + DIRECTION INPUT + USE SIGNAL + LAYER met2 ( -70 -245 ) ( 70 245 ) + PLACED ( " + std::to_string(x)
           + " 1245 ) N ;\n";
  };
  const std::string nets = "NETS 5 ;\n- w0 ( PIN w0 ) ;\n" + ring("p", 4830) + "- w1 ( PIN w1 ) ;\n" + ring("q", 9430) + "- w2 ( PIN w2 ) ;\nEND NETS\n";
  for (const bool own : {true, false}) {
    SCOPED_TRACE(own);
    // without their own ports the bars belong to nets without wires: the rings stay open
    const std::string comps = "COMPONENTS 0 ;\nEND COMPONENTS\nPINS 5 ;\n" + port("w2", "w2", 20010) + port("q", own ? "q" : "w1", 9430)
                              + port("w0", "w0", 23010) + port("p", own ? "p" : "w0", 4830) + port("w1", "w1", 26010) + "END PINS\n";
    Router r;
    const auto def = write(own ? "port_hole.def" : "port_no_hole.def", frame(comps, nets));
    r.setup(lefs(), def);
    EXPECT_EQ(verify_count(r, def, "verify_min_enclosed_area"), own ? 2 : 0);
    std::vector<std::string> holes;
    for (const auto& f : r.verify_found) {
      if (f.kind == "minimum-enclosed-area") {
        holes.push_back(f.nets + " " + std::to_string(f.xl) + " " + std::to_string(f.yl) + " " + std::to_string(f.xh) + " " + std::to_string(f.yh));
      }
    }
    const std::vector<std::string> expected{"p 4900 1140 5220 1350", "q 9500 1140 9820 1350"};
    EXPECT_EQ(holes, own ? expected : std::vector<std::string>{});
  }
}
}  // namespace

namespace {
// legalize_frame: off-site cells, two overlapping, take legal sites, no wire is routed, and the handed-over frame is unchanged.
TEST(RouteLegalize, LegalizeFrameSeatsEveryCellWithoutWires) {
  const std::string comps
      = "COMPONENTS 3 ;\n- u0 sky130_fd_sc_hd__inv_1 + PLACED ( 4613 2900 ) N ;\n"
        "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 4700 3000 ) N ;\n"
        "- u2 sky130_fd_sc_hd__inv_1 + PLACED ( 20111 5500 ) N ;\nEND COMPONENTS\n";
  const std::string nets = "NETS 2 ;\n- a ( u0 Y ) ( u1 A ) + USE SIGNAL ;\n- b ( u1 Y ) ( u2 A ) + USE SIGNAL ;\nEND NETS\n";
  livehd::routing::Frame request;
  request.input_def = write("legalize.def", frame(comps, nets));
  request.lefs = lefs();
  const auto input = ph::read_def(request.input_def);
  auto settings = livehd::routing::parse_settings({"--prelegal"});
  ph::Floorplan legal;
  auto stats = livehd::routing::legalize_frame(request, settings, legal);
  EXPECT_EQ(stats["legalize_only_settled"], 3);
  EXPECT_EQ(stats["legalize_only_unsettled"], 0);
  for (const bool abacus : {false, true}) {  // targets for the cells of a route that take a site when a net needs them
    Router r;
    r.opt = settings;
    r.opt.abacus = abacus;
    r.setup(request.lefs, request.input_def);
    EXPECT_EQ(r.stat["abacus_targets"], abacus ? 3 : 0);
  }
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
  const std::vector<std::pair<int, int>> cells{
      {-8, 4},
      { 1, 9},
      {13, 4},
      {17, 2},
      {33, 3}
  };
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
            if ((x - origin) % r.site == 0
                && (y != 0 || std::ranges::none_of(cells, [&](const auto& placed) { return x < placed.first + placed.second && placed.first < x + width; }))) {
              want.push_back(x);
            }
          }
          EXPECT_EQ(got, want);
        }
      }
    }
  }
}

TEST(RouteSites, ShiftCannotUseAnImportedPoseBetweenRows) {
  Router r;
  r.opt.shift = 3;
  r.cinfo.resize(1);
  r.cinfo[0].movable = r.cinfo[0].settled = true;
  r.fp.components.resize(1);
  r.fp.components[0].place.y = 15;
  r.plan_pos = {-1};
  r.plan_y = {0};
  Pin pin;
  pin.comp = 0;
  EXPECT_TRUE(r.shift_repair(0, pin).empty());
  EXPECT_EQ(r.cinfo[0].moves, 0);
  EXPECT_FALSE(r.probing);
}

// The aims of a row's floating cells are not in the row's order: a cell may be planned past a placed neighbour that
// its aim is short of. A cell that takes a site joins the plan between the placed cells on either side of that site,
// and among the floating cells planned there by their aims. plan_bounds reads a cell's room from that order.
// Inserting it on the wrong side of a placed neighbour can slide one cell over the other.
TEST(RouteSites, ACellTakingASiteJoinsThePlanBetweenItsPlacedNeighbours) {
  Router r;
  r.site = 1;
  enum { before, placed_left, planned_past_a, planned_past_b, placed_right, seated, later, count };
  const std::array<int, count> at{50, 200, 100, 120, 400, 110, 250};  // sites of the placed cells, aims of the others
  r.cinfo.resize(count);
  r.fp.components.resize(count);
  r.plan_pos.assign(count, -1);
  r.plan_y.assign(count, 0);
  for (int c = 0; c < count; ++c) {
    r.cinfo[c].w = 10;
    r.cinfo[c].gx = at[c];
    r.cinfo[c].settled = false;
    r.fp.components[c].place.x = at[c];
  }
  for (int c : {placed_left, placed_right}) {
    r.cinfo[c].settled = true;
    r.row_cells[0].push_back(c);
  }
  r.row_span[0] = {0, 500};
  r.plan[0] = {before, placed_left, planned_past_a, planned_past_b, placed_right};
  r.reindex(0);

  r.plan_move(seated, 0, at[seated]);  // a site left of placed_left, though two aims planned right of it are lower
  EXPECT_EQ(r.plan[0], (std::vector<int>{before, seated, placed_left, planned_past_a, planned_past_b, placed_right}));
  r.cinfo[seated].settled = true;
  r.row_cells[0].insert(r.row_cells[0].begin(), seated);
  int lo = 0, hi = 0;
  r.plan_bounds(seated, lo, hi);
  EXPECT_EQ(lo, 10) << "the floating cell planned before it keeps its width";
  EXPECT_EQ(hi, 200) << "the placed cell on its right bounds it";

  r.plan_move(later, 0, at[later]);  // between the two placed cells: after the floating cells whose aims are lower
  EXPECT_EQ(r.plan[0], (std::vector<int>{before, seated, placed_left, planned_past_a, planned_past_b, later, placed_right}));
}

// Owner rule 2026-12-02: no routed result may depend on time. The routing loop's cutoff is counted in search
// expansions (work_limit), so the same frame gives the same nets and the same DEF on any machine and load; the old
// CPU-seconds option is refused; the watchdog fails loudly and never returns a quiet partial result.
TEST(RouteWork, CutoffIsCountedNotTimed) {
  livehd::routing::Frame request;
  request.input_def = write("work.def", frame(kMux, kNets));
  request.lefs = lefs();
  std::string first_def;
  for (int run = 0; run < 2; ++run) {
    request.output_def = (tmp_dir() / ("work_out" + std::to_string(run) + ".def")).string();
    const auto out = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--work-limit", "1"}));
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
  auto r = mux_router();
  r.opt.watchdog_s = 0;
  r.watch_t0 = now_s() - 1e6;
  EXPECT_NO_THROW(r.watchdog("route-first"));  // off
  r.opt.watchdog_s = 5;
  r.watch_t0 = now_s();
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

namespace {
// A nangate45-like stack (FreePDK45 numbers, a site name the profiles do not know, so the stack comes from the LEF):
// metal1 is called horizontal but the pins are vertical bars, and the first routed layer, metal2, runs across the
// rows. Two vias join metal1 and metal2; the one whose metal1 landing is narrow across the pin bars must be chosen.
std::vector<std::string> n45_lefs() {
  const auto out = tmp_dir() / "n45_like.lef";
  if (!fs::exists(out)) {
    std::ofstream f(out);
    f << "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\nUNITS\n DATABASE MICRONS 2000 ;\nEND UNITS\n"
         "MANUFACTURINGGRID 0.005 ;\nSITE n45like\n SIZE 0.19 BY 1.4 ;\n CLASS CORE ;\n SYMMETRY Y ;\nEND n45like\n";
    const auto metal = [&](const char* name, const char* dir, double width, double pitch) {
      f << "LAYER " << name << "\n TYPE ROUTING ;\n DIRECTION " << dir << " ;\n PITCH " << pitch << " ;\n OFFSET 0.095 0.07 ;\n"
        << " WIDTH " << width << " ;\n SPACING " << (width < .1 ? .07 : .14) << " ;\nEND " << name << "\n";
    };
    const auto cut = [&](const char* name, double width, double spacing) {
      f << "LAYER " << name << "\n TYPE CUT ;\n SPACING " << spacing << " ;\n WIDTH " << width << " ;\n RESISTANCE 5 ;\nEND " << name << "\n";
    };
    metal("metal1", "HORIZONTAL", .07, .14);
    cut("via1", .07, .08);
    metal("metal2", "VERTICAL", .07, .19);
    cut("via2", .07, .09);
    metal("metal3", "HORIZONTAL", .07, .14);
    cut("via3", .07, .09);
    metal("metal4", "VERTICAL", .14, .28);
    const auto via = [&](const char* name, const char* lo, const char* c, const char* hi, double lx, double ly, double ux, double uy) {
      f << "VIA " << name << " DEFAULT\n LAYER " << c << " ;\n  RECT -0.035 -0.035 0.035 0.035 ;\n LAYER " << lo << " ;\n  RECT " << -lx << ' ' << -ly << ' '
        << lx << ' ' << ly << " ;\n LAYER " << hi << " ;\n  RECT " << -ux << ' ' << -uy << ' ' << ux << ' ' << uy << " ;\nEND " << name << "\n";
    };
    via("via1_7", "metal1", "via1", "metal2", .07, .035, .035, .07);  // metal1 landing across the pin bars: too wide
    via("via1_4", "metal1", "via1", "metal2", .035, .07, .035, .07);
    via("via2_5", "metal2", "via2", "metal3", .035, .07, .07, .035);
    via("via3_2", "metal3", "via3", "metal4", .07, .035, .07, .07);
    f << "MACRO INV_X1\n CLASS CORE ;\n ORIGIN 0 0 ;\n SIZE 0.38 BY 1.4 ;\n SYMMETRY X Y ;\n SITE n45like ;\n"
         " PIN A\n  DIRECTION INPUT ;\n  USE SIGNAL ;\n  PORT\n   LAYER metal1 ;\n    RECT 0.06 0.525 0.165 0.7 ;\n  END\n END A\n"
         " PIN ZN\n  DIRECTION OUTPUT ;\n  USE SIGNAL ;\n  PORT\n   LAYER metal1 ;\n    RECT 0.23 0.15 0.325 1.25 ;\n  END\n END "
         "ZN\n"
         " PIN VDD\n  DIRECTION INOUT ;\n  USE POWER ;\n  SHAPE ABUTMENT ;\n  PORT\n   LAYER metal1 ;\n    RECT 0 1.315 0.38 1.485 "
         ";\n  END\n"
         " END VDD\n PIN VSS\n  DIRECTION INOUT ;\n  USE GROUND ;\n  SHAPE ABUTMENT ;\n  PORT\n   LAYER metal1 ;\n"
         "    RECT 0 -0.085 0.38 0.085 ;\n  END\n END VSS\nEND INV_X1\nEND LIBRARY\n";
  }
  return {out.string()};
}
// Four rows of 40 sites on a 7.6 x 5.6 um die and the LEF's track grid.
std::string n45_frame(const std::string& components, const std::string& nets) {
  std::ostringstream d;
  d << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN t ;\nUNITS DISTANCE MICRONS 2000 ;\n"
    << "DIEAREA ( 0 0 ) ( 15200 11200 ) ;\n";
  for (int r = 0; r < 4; ++r) {
    d << "ROW ROW_" << r << " n45like 0 " << r * 2800 << (r % 2 ? " FS" : " N") << " DO 40 BY 1 STEP 380 0 ;\n";
  }
  for (const auto& [layer, step] : std::vector<std::pair<std::string, int>>{
           {"metal1", 280},
           {"metal2", 380},
           {"metal3", 280},
           {"metal4", 560}
  }) {
    d << "TRACKS X 190 DO " << (15200 - 190) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
    d << "TRACKS Y 140 DO " << (11200 - 140) / step + 1 << " STEP " << step << " LAYER " << layer << " ;\n";
  }
  d << components << nets << "END DESIGN\n";
  return d.str();
}
const std::string kN45Cells
    = "COMPONENTS 4 ;\n- u0 INV_X1 + PLACED ( 1520 0 ) N ;\n- u1 INV_X1 + PLACED ( 9880 5600 ) N ;\n"
      "- u2 INV_X1 + PLACED ( 3800 2800 ) FS ;\n- u3 INV_X1 + PLACED ( 2280 0 ) N ;\nEND COMPONENTS\n";
const std::string kN45Nets = "NETS 2 ;\n- a ( u0 ZN ) ( u1 A ) ( u2 A ) ;\n- b ( u3 ZN ) ( u2 ZN ) ( u0 A ) ;\nEND NETS\n";

TEST(RouteTech, PinShapesGiveThePinLayerDirection) {
  const auto tech = ph::read_lef(n45_lefs());
  EXPECT_DOUBLE_EQ(tech.cut_layers.at("via1").resistance, 5) << "the cut layer's RESISTANCE, the routed RC's via fallback";
  EXPECT_FALSE(livehd::routing::pin_shapes_horizontal(tech, "metal1")) << "the INV_X1 bars are taller than wide";
  auto tie = tech;
  tie.macros.clear();  // no pins: the LEF direction decides
  EXPECT_TRUE(livehd::routing::pin_shapes_horizontal(tie, "metal1"));
  const auto stack = livehd::routing::derive_tech_stack(tech, 2000, [](const std::string&, bool) { return true; });
  EXPECT_EQ(stack.pin_layer, "metal1");
  EXPECT_FALSE(stack.pin_horiz);
  ASSERT_EQ(stack.layers.size(), 3u);
  EXPECT_FALSE(stack.layers[0].horiz) << "metal2 crosses the rows";
  EXPECT_EQ(stack.cuts[0].via, "via1_4") << "the landing narrow across the vertical pin bars";
  EXPECT_EQ(stack.cuts[0].lower_pad, (ph::Rect{-70, -140, 70, 140}));
}

// The first routed layer across the rows: a pin is landed where a metal2 track runs over its bar, at the stops along
// it (the metal3 tracks and the positions half way), and both nets route without a verify finding.
TEST(RouteRules, FirstLayerAcrossTheRowsLandsAlongThePinBars) {
  Router r;
  r.setup(n45_lefs(), write("n45_pins.def", n45_frame(kN45Cells, kN45Nets)));
  ASSERT_EQ(r.L[0].name, "metal2");
  ASSERT_FALSE(r.L[0].horiz);
  EXPECT_EQ(r.stat["first_layer_across_rows"], 1);
  const int ni = net_index(r, "a");
  ASSERT_GE(ni, 0);
  for (const auto& p : r.nets[ni].pins) {
    ASSERT_FALSE(p.cands.empty()) << p.name;
    for (const auto& c : p.cands) {
      EXPECT_EQ(c.L, 0);
      EXPECT_EQ(c.x, r.L[0].tc[c.t]) << p.name << ": the via sits on the metal2 track";
      EXPECT_EQ(std::abs(c.y - r.L[0].stops[c.s]) < r.pin_step, true) << p.name;
    }
  }
  // u1 A spans y 0.525..0.7 um of the cell (6650..7000 DBU): a 280 DBU tall landing is covered for centres 6790..6860,
  // which holds one stop (the metal3 track at 6860), on the one metal2 track over the bar.
  const auto& a1 = r.nets[ni].pins[1].name == "u1/A" ? r.nets[ni].pins[1] : r.nets[ni].pins[2];
  ASSERT_EQ(a1.name, "u1/A");
  ASSERT_EQ(a1.cands.size(), 1u);
  EXPECT_EQ(a1.cands[0].x, 9880 + 190) << "the metal2 track over the bar (x 0.06..0.165 um of the cell)";
  EXPECT_EQ(a1.cands[0].y, 6860);
  livehd::routing::Frame request;
  request.lefs = n45_lefs();
  request.input_def = write("n45_route.def", n45_frame(kN45Cells, kN45Nets));
  request.output_def = (tmp_dir() / "n45_route_out.def").string();
  ph::Floorplan parsed;
  const auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), &parsed);
  ASSERT_EQ(parsed.nets.size(), 2U);
  for (const auto& n : parsed.nets) {
    EXPECT_FALSE(n.wires.empty()) << n.name.str() << ' ' << result.stats;
  }
  for (const auto& f : result.verify_findings) {
    ADD_FAILURE() << f.kind << " " << f.layer << " " << f.nets << " " << f.xl << "," << f.yl << " " << f.xh << "," << f.yh;
  }
}

TEST(RouteRules, UpperRowPinUsesItsTrackOrALegalViaToTheTrackBelow) {
  const auto run = [&](std::string tag, std::string rect, bool blocked, bool direct) {
    auto lef = text(n45_lefs().front());
    std::string obs = (blocked || direct) ? " OBS\n LAYER metal3 ;\n RECT 0 0 0.38 1.4 ;\n END\n" : "";
    if (tag == "upper_enclosed") {
      lef.insert(lef.find("END metal4"), " AREA 0.04 ;\n");
      obs = " OBS\n LAYER metal4 ;\n RECT 0 0 0.38 0.11 ;\n RECT 0 0.99 0.38 1.4 ;\n END\n";
    }
    lef.insert(lef.rfind("END LIBRARY"),
               "MACRO UPPER\n CLASS CORE ;\n SIZE 0.38 BY 1.4 ;\n SITE n45like ;\n"
               " PIN Z\n DIRECTION OUTPUT ;\n USE SIGNAL ;\n PORT\n LAYER metal4 ;\n RECT "
                   + rect + " ;\n END\n END Z\n" + obs + "END UPPER\n");
    livehd::routing::Frame frame;
    frame.lefs = {write(tag + ".lef", lef)};
    frame.input_def = write(tag + ".def", n45_frame("COMPONENTS 2 ;\n- u0 UPPER + FIXED ( 0 0 ) N ;\n"
                                                    "- u1 INV_X1 + FIXED ( 9880 5600 ) N ;\nEND COMPONENTS\n",
                                                    "NETS 1 ;\n- a ( u0 Z ) ( u1 A ) ;\nEND NETS\n"));
    Router r;
    r.setup(frame.lefs, frame.input_def);
    const auto ni = net_index(r, "a");
    ASSERT_GE(ni, 0);
    const auto pin = std::ranges::find(r.nets[ni].pins, "u0/Z", &Pin::name);
    ASSERT_NE(pin, r.nets[ni].pins.end());
    const std::set<std::string> expected_layers = blocked ? std::set<std::string>{}
                                                : direct  ? std::set<std::string>{"metal4"}
                                                          : std::set<std::string>{"metal3", "metal4"};
    EXPECT_EQ(r.access_layers(*pin), expected_layers);
    if (blocked) {
      EXPECT_TRUE(pin->cands.empty());
      return;
    }
    ASSERT_FALSE(pin->cands.empty());
    EXPECT_EQ(std::ranges::any_of(pin->cands, [](const auto& c) { return c.cut < 0; }), direct);
    if (direct) {
      EXPECT_TRUE(std::ranges::all_of(pin->cands, [](const auto& c) { return c.cut < 0; }));
      if (tag == "upper_between_stops") {
        EXPECT_TRUE(std::ranges::all_of(pin->cands, [&](const auto& c) { return c.y != r.L[c.L].stops[c.s]; }));
      }
    } else {
      for (const auto& c : pin->cands) {
        EXPECT_EQ(r.L[c.L].name, "metal3");
        EXPECT_EQ(r.CL.at(c.cut).via, "via3_2");
      }
    }
    frame.output_def = (tmp_dir() / (tag + "_out.def")).string();
    ph::Floorplan parsed;
    const auto result = livehd::routing::route_frame(frame, livehd::routing::parse_settings({"--verify"}), &parsed);
    ASSERT_EQ(parsed.nets.size(), 1u);
    EXPECT_FALSE(parsed.nets[0].wires.empty());
    ASSERT_EQ(result.access.size(), 1u) << result.stats;
    const auto& pins = result.access.front().pins;
    const auto reported = std::ranges::find(pins, "u0:Z", &livehd::routing::Pin_access::pin);
    ASSERT_NE(reported, pins.end());
    EXPECT_EQ(reported->layer, "metal4");
    for (const auto& finding : result.verify_findings) {
      ADD_FAILURE() << finding.kind << " " << finding.layer << " " << finding.nets;
    }
  };
  run("upper_direct", "0.01 0.10 0.23 0.50", false, true);
  run("upper_between_stops", "0.08 0.115 0.11 0.13", false, true);
  run("upper_via", "0.15 0.13 0.29 0.43", false, false);
  run("upper_enclosed", "0.025 0.25 0.165 0.85", false, false);
  run("upper_blocked", "0.15 0.13 0.29 0.43", true, false);
}

// No stretch of row 0 is as wide as a two-site cell (two-site cells with one free site between them): its neighbours
// slide apart to open one, rather than the cell going to an empty row 2.8 um away.
TEST(RouteSites, CellsSlideApartForACellWiderThanEveryGap) {
  std::ostringstream comps;
  comps << "COMPONENTS 14 ;\n";
  for (int i = 0; i < 13; ++i) {
    comps << "- f" << i << " INV_X1 + PLACED ( " << 3 * 380 * i << " 0 ) N ;\n";
  }
  comps << "- wide INV_X1 + PLACED ( 6080 0 ) N ;\nEND COMPONENTS\n";
  Router r;
  r.setup(n45_lefs(), write("n45_room.def", n45_frame(comps.str(), "NETS 0 ;\nEND NETS\n")));
  const int c = 13;
  ASSERT_EQ(r.fp.components[c].name.str(), "wide");
  r.unsettle(c);
  ASSERT_FALSE(r.cinfo[c].settled);
  const auto o = r.find_opening(c, -1, false, 8);
  ASSERT_NE(o.cost, INT64_MAX);
  EXPECT_EQ(o.y, 0) << "a slide of one site costs less than the next row";
  EXPECT_EQ(o.moves.size(), 1u);
  ASSERT_TRUE(r.make_room(c, -1));
  EXPECT_TRUE(r.cinfo[c].settled);
  EXPECT_EQ(r.stat["room_cells_slid"], 1);
  const auto& row = r.row_cells[0];
  ASSERT_EQ(row.size(), 14u);
  for (size_t i = 1; i < row.size(); ++i) {
    EXPECT_LE(r.fp.components[row[i - 1]].place.x + r.cinfo[row[i - 1]].w, r.fp.components[row[i]].place.x) << i;
  }
}

// The nangate45 width table by parallel run length on metal2-metal4, and a block whose obstruction covers metal1-metal4
// with a metal3 pin at its left edge (the fakeram SRAMs of HighTide). The obstruction is wide metal: a wire running
// beside it for 4 um keeps 1.5 um, but a via pad or short piece beside it needs only the short-run spacing.
std::vector<std::string> n45_macro_lefs() {
  const auto out = tmp_dir() / "n45_macro.lef";
  if (!fs::exists(out)) {
    auto lef = text(n45_lefs().front());
    const auto table = [](const char* name, bool thick) {
      std::ostringstream t;
      if (thick) {
        t << " SPACINGTABLE\n  PARALLELRUNLENGTH 0.0 0.9 1.8 2.7 4.0\n  WIDTH 0.0 0.14 0.14 0.14 0.14 0.14\n"
             "  WIDTH 0.27 0.14 0.27 0.27 0.27 0.27\n  WIDTH 0.5 0.14 0.27 0.5 0.5 0.5\n  WIDTH 0.9 0.14 0.27 0.5 0.9 0.9\n"
             "  WIDTH 1.5 0.14 0.27 0.5 0.9 1.5 ;\nEND "
          << name;
      } else {
        t << " SPACINGTABLE\n  PARALLELRUNLENGTH 0.0 0.3 0.9 1.8 2.7 4.0\n  WIDTH 0.0 0.07 0.07 0.07 0.07 0.07 0.07\n"
             "  WIDTH 0.09 0.07 0.09 0.09 0.09 0.09 0.09\n  WIDTH 0.27 0.07 0.09 0.27 0.27 0.27 0.27\n"
             "  WIDTH 0.5 0.07 0.09 0.27 0.5 0.5 0.5\n  WIDTH 0.9 0.07 0.09 0.27 0.5 0.9 0.9\n"
             "  WIDTH 1.5 0.07 0.09 0.27 0.5 0.9 1.5 ;\nEND "
          << name;
      }
      return t.str();
    };
    for (const auto& [name, thick] : std::vector<std::pair<std::string, bool>>{
             {"metal2", false},
             {"metal3", false},
             {"metal4",  true}
    }) {
      const std::string from = std::string(" SPACING ") + (thick ? "0.14" : "0.07") + " ;\nEND " + name;
      const auto at = lef.find(from);
      EXPECT_NE(at, std::string::npos) << name;
      lef.replace(at, from.size(), table(name.c_str(), thick));
    }
    lef.insert(lef.rfind("END LIBRARY"),
               "MACRO SRAM\n CLASS BLOCK ;\n ORIGIN 0 0 ;\n SIZE 3.04 BY 5.6 ;\n SYMMETRY X Y ;\n"
               " PIN rd\n  DIRECTION OUTPUT ;\n  USE SIGNAL ;\n  PORT\n   LAYER metal3 ;\n    RECT 0 2.695 0.21 2.765 ;\n  END\n END rd\n"
               " OBS\n  LAYER metal1 ;\n   RECT 0 0 3.04 5.6 ;\n  LAYER metal2 ;\n   RECT 0 0 3.04 5.6 ;\n"
               "  LAYER metal3 ;\n   RECT 0 0 3.04 5.6 ;\n  LAYER metal4 ;\n   RECT 0 0 3.04 5.6 ;\n END\nEND SRAM\n");
    std::ofstream(out) << lef;
  }
  return {out.string()};
}

TEST(CongestionGcell, SignalRowsOpenOnlyTheHaloAndKeepLiveBlockages) {
  const std::string comps = "COMPONENTS 2 ;\n- m0 SRAM + FIXED ( 9120 0 ) N ;\n- u0 INV_X1 + PLACED ( 1520 2800 ) FS ;\nEND COMPONENTS\n";
  auto fp = ph::read_def_text(n45_frame(comps, "NETS 1 ;\n- q ( m0 rd ) ( u0 A ) ;\nEND NETS\n"), "live.def");
  fp.blockages.push_back({false, {}, {{8360, 0, 8740, 2800}}});
  const auto closed = [&](bool clock, int x) {
    Router r;
    r.fp = fp;
    r.tech = ph::read_lef(n45_macro_lefs());
    if (clock) {
      r.opt.clock_stage = true;
      r.opt.macro_halo_x = 380;
      r.opt.macro_halos["m0"] = {1520, 0, 380, 0};
    }
    r.site_obstacles();
    return std::ranges::any_of(r.gap_width, [&](const auto& entry) {
      const auto& p = r.fp.components[entry.first].place;
      return p.y == 0 && p.x <= x && x < p.x + entry.second;
    });
  };
  EXPECT_TRUE(closed(true, 7980));
  EXPECT_FALSE(closed(false, 7980));
  EXPECT_TRUE(closed(false, 8360));
  EXPECT_TRUE(closed(false, 9120));
}

// The run-length spacing as the LEF states it, and the macro pin of a block with a full obstruction is reached: the
// crossing tracks next to the macro edge (metal2 0.25 um away, metal4 0.195 um away) are closed along the macro for
// long runs but open at the landing, and the route keeps every spacing (the verify reads the same table).
TEST(RouteRules, MacroEdgePinLandsBesideAWideObstructionByParallelRunLength) {
  const std::string comps = "COMPONENTS 2 ;\n- m0 SRAM + FIXED ( 9120 0 ) N ;\n- u0 INV_X1 + PLACED ( 1520 2800 ) FS ;\nEND COMPONENTS\n";
  const std::string nets = "NETS 1 ;\n- q ( m0 rd ) ( u0 A ) ;\nEND NETS\n";
  Router r;
  r.setup(n45_macro_lefs(), write("n45_macro.def", n45_frame(comps, nets)));
  const int m2 = layer_index(r, "metal2"), m4 = layer_index(r, "metal4");
  ASSERT_GE(m2, 0);
  ASSERT_GE(m4, 0);
  const auto& ly = r.L[m2];
  ASSERT_FALSE(ly.prl_len.empty());
  EXPECT_EQ(r.prl_spacing(ly, 11200, 280), 140) << "a pad 0.14 um long beside the 5.6 um wide obstruction";
  EXPECT_EQ(r.prl_spacing(ly, 11200, 3000), 540) << "a 1.5 um run: the 0.9 um column";
  EXPECT_EQ(r.prl_spacing(ly, 11200, 8000), 3000) << "a 4 um run: the widest entry";
  EXPECT_EQ(r.prl_run_max(ly, 11200, 500), 1800) << "0.25 um away: runs shorter than 0.9 um";
  EXPECT_EQ(r.prl_run_max(ly, 11200, 100), 0) << "closer than the short-run spacing";
  EXPECT_EQ(r.prl_run_max(ly, 11200, 3000), INT32_MAX);
  EXPECT_GT(r.stat["edge_pin_landings_opened"], 0);
  const int ni = net_index(r, "q");
  ASSERT_GE(ni, 0);
  int usable = 0;
  for (const auto& p : r.nets[ni].pins) {
    if (p.name != "m0/rd") {
      continue;
    }
    for (const auto& c : p.cands) {
      usable += r.cand_ok(ni, c);
    }
  }
  EXPECT_GT(usable, 0) << "a landing of the macro pin beside the obstruction";
  (void)m4;
  livehd::routing::Frame request;
  request.lefs = n45_macro_lefs();
  request.input_def = write("n45_macro_route.def", n45_frame(comps, nets));
  request.output_def = (tmp_dir() / "n45_macro_out.def").string();
  ph::Floorplan parsed;
  const auto result = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify"}), &parsed);
  ASSERT_EQ(parsed.nets.size(), 1U);
  EXPECT_FALSE(parsed.nets[0].wires.empty()) << result.stats;
  for (const auto& f : result.verify_findings) {
    ADD_FAILURE() << f.kind << " " << f.layer << " " << f.nets << " " << f.xl << "," << f.yl << " " << f.xh << "," << f.yh;
  }
}
// A route in two stages (the clock stage, then the signals): the first gives every macro edge pin its outward bar and
// routes around the bars; its wires are fixed metal for the second. Fitted anew beside such a wire a bar can come out
// shorter or find no room at all, leaving the pin without a landing. The second stage reuses the bars from the
// first stage (Frame::edge_stubs).
TEST(RouteRules, AMacroEdgePinTakesAgainTheBarAnEarlierStageGaveIt) {
  const std::string comps = "COMPONENTS 2 ;\n- m0 SRAM + FIXED ( 9120 0 ) N ;\n- u0 INV_X1 + PLACED ( 1520 2800 ) FS ;\nEND COMPONENTS\n";
  const std::string pin_net = "- q ( m0 rd ) ( u0 A ) ;\n";
  const auto bar_of = [](const Router& r) {
    const int ni = net_index(r, "q");
    return std::ranges::find_if(r.stubs, [&](const auto& s) { return s.net == ni && r.nets[ni].pins[s.pin].name == "m0/rd"; });
  };
  const auto landings = [](const Router& r) {
    const int ni = net_index(r, "q");
    size_t n = 0;
    for (const auto& p : r.nets[ni].pins) {
      n += p.name == "m0/rd" ? p.cands.size() : 0;
    }
    return n;
  };
  Router first;
  first.setup(n45_macro_lefs(), write("n45_bar_first.def", n45_frame(comps, "NETS 1 ;\n" + pin_net + "END NETS\n")));
  const auto bar = bar_of(first);
  ASSERT_NE(bar, first.stubs.end());
  ASSERT_LT(bar->lo, bar->pin_lo) << "the pin is on the macro's left edge: its bar runs left";
  ASSERT_GT(landings(first), 0U);
  // A bar is not fitted again when the earlier stage names one: here a shorter one than this frame alone would give.
  const auto& ly = first.L[bar->l];
  const int given = bar->lo + 2 * ly.pitch;
  ASSERT_LT(given, bar->pin_lo);
  Router kept;
  kept.kept_stubs[{"m0/rd", ly.name, bar->plo, bar->pin_lo}] = {given, bar->hi};
  kept.setup(n45_macro_lefs(), write("n45_bar_kept.def", n45_frame(comps, "NETS 1 ;\n" + pin_net + "END NETS\n")));
  const auto kept_bar = bar_of(kept);
  ASSERT_NE(kept_bar, kept.stubs.end());
  EXPECT_EQ(kept_bar->lo, given);
  EXPECT_EQ(kept_bar->hi, bar->hi);
  EXPECT_EQ(kept.stat["edge_pin_stubs_kept"], 1);
  EXPECT_EQ(kept.stat["edge_pin_stubs"], 1);
  EXPECT_EQ(kept.stat["edge_pin_stub_blocked"], 0);
  EXPECT_GT(landings(kept), 0U);

  // the handoff as the flow makes it: the first stage's outcome names the bar, the next frame carries it
  livehd::routing::Frame stage;
  stage.lefs = n45_macro_lefs();
  stage.input_def = write("n45_bar_stage.def", n45_frame(comps, "NETS 1 ;\n" + pin_net + "END NETS\n"));
  stage.output_def = (tmp_dir() / "n45_bar_stage_out.def").string();
  const auto outcome = livehd::routing::route_frame(stage, livehd::routing::parse_settings({}));
  ASSERT_EQ(outcome.edge_stubs.size(), 1U);
  EXPECT_EQ(outcome.edge_stubs[0].pin, "m0/rd");
  EXPECT_EQ(outcome.edge_stubs[0].layer, ly.name);
  EXPECT_EQ(outcome.edge_stubs[0].across, bar->plo);
  EXPECT_EQ(outcome.edge_stubs[0].pin_lo, bar->pin_lo);
  EXPECT_EQ(outcome.edge_stubs[0].lo, bar->lo);
  EXPECT_EQ(outcome.edge_stubs[0].hi, bar->hi);
}
}  // namespace

namespace {
// Post-route via reduction (route.via_reduce). Two inverters in one row: with free vias and dear met1/met2 the net
// climbs to met3 and back; routed again with vias at a high price it stays low.
const std::string kInvPair
    = "COMPONENTS 2 ;\n- u0 sky130_fd_sc_hd__inv_1 + PLACED ( 4600 2720 ) FS ;\n"
      "- u1 sky130_fd_sc_hd__inv_1 + PLACED ( 20240 2720 ) FS ;\nEND COMPONENTS\n";
const std::string kInvNet = "NETS 1 ;\n- a ( u0 A ) ( u1 Y ) + USE SIGNAL ;\nEND NETS\n";
// A router with net a routed with free vias over dear lower layers (many vias); the costs are back to normal after.
Router via_heavy_router(const char* name) {
  Router r;
  r.opt.via_cost = 0;
  r.opt.via_reduce_work = 0;  // no budget: the test net is tiny
  r.setup(lefs(), write(name, frame(kInvPair, kInvNet)));
  r.resize_touched();
  r.probe_skip.assign(r.nets.size(), 0);
  r.keep_tracks.resize(r.nets.size());
  const double m2 = r.L[0].cost, m3 = r.L[1].cost;
  r.L[0].cost = r.L[1].cost = 8;
  const int a = net_index(r, "a");
  EXPECT_GE(a, 0);
  r.nets[a].selected = true;
  EXPECT_TRUE(r.route_net(a)) << r.nets[a].fail_why;
  r.L[0].cost = m2;
  r.L[1].cost = m3;
  r.opt.via_cost = 120 * r.unit;
  return r;
}
std::vector<std::array<int, 4>> sorted_segs(const Router& r, int n) {
  auto s = r.save_route(n).segs;
  std::sort(s.begin(), s.end());
  return s;
}

TEST(RouteViaReduce, KeepsAFewerViaRouteWithinTheWireBound) {
  auto r = via_heavy_router("via_reduce_keep.def");
  const int a = net_index(r, "a");
  const auto v0 = r.nets[a].vias.size();
  const auto l0 = r.net_wire(a);
  ASSERT_GE(v0, 4U) << "the setup should climb above met1";
  r.opt.via_reduce = 2;
  r.opt.via_reduce_cost = 100;
  r.opt.via_reduce_min_vias = 1;
  r.via_reduce();
  EXPECT_TRUE(r.nets[a].routed);
  EXPECT_LT(r.nets[a].vias.size(), v0);
  EXPECT_EQ(r.stat["via_reduce_kept"], 1);
  EXPECT_EQ(r.stat["via_reduce_vias_removed"], int64_t(v0 - r.nets[a].vias.size()));
  EXPECT_LE(double(r.net_wire(a) - l0), double(v0 - r.nets[a].vias.size()) * r.opt.via_cost) << "one via cost of wire per removed via";
  EXPECT_DOUBLE_EQ(r.opt.via_cost, 120 * r.unit) << "the via price goes back after the pass";
  EXPECT_EQ(r.ladder_override, 0);
  EXPECT_EQ(r.stat["via_reduce_vias_after"], int64_t(r.nets[a].vias.size()));
}

TEST(RouteViaReduce, PutsBackARouteThatIsNotBetterExactly) {
  for (const int variant : {0, 1}) {
    SCOPED_TRACE(variant);
    auto r = via_heavy_router("via_reduce_back.def");
    const int a = net_index(r, "a");
    const auto segs = sorted_segs(r, a);
    const auto vias = r.nets[a].vias;
    r.opt.via_reduce = 1;
    r.opt.via_reduce_min_vias = 1;
    if (variant == 0) {
      r.opt.via_reduce_cost = 100;
      r.opt.via_reduce_wire = 0;
      r.opt.via_reduce_slack_ps = 0;
      r.nets[a].slack = -5;  // a critical net may not add wire, and here the lower route is longer or no better
    } else {
      r.opt.via_reduce_cost = 1;  // the dear lower layers keep it high: no fewer vias
      r.L[0].cost = r.L[1].cost = 8;
    }
    const int64_t l0 = r.net_wire(a);
    r.via_reduce();
    ASSERT_TRUE(r.nets[a].routed);
    if (r.stat["via_reduce_kept"] == 1) {  // allowed only with no added wire and fewer vias
      EXPECT_LE(r.net_wire(a), l0);
      EXPECT_LT(r.nets[a].vias.size(), vias.size());
      continue;
    }
    EXPECT_EQ(r.stat["via_reduce_tried"], 1);
    EXPECT_EQ(sorted_segs(r, a), segs);
    ASSERT_EQ(r.nets[a].vias.size(), vias.size());
    for (size_t i = 0; i < vias.size(); ++i) {
      EXPECT_EQ(std::tie(r.nets[a].vias[i].cl, r.nets[a].vias[i].x, r.nets[a].vias[i].y), std::tie(vias[i].cl, vias[i].x, vias[i].y));
    }
  }
}

TEST(RouteViaReduce, NeverTouchesClockOrFixedNets) {
  for (const bool clock : {true, false}) {
    auto r = via_heavy_router("via_reduce_clock.def");
    const int a = net_index(r, "a");
    (clock ? r.nets[a].clock : r.nets[a].skip) = true;
    const auto segs = sorted_segs(r, a);
    r.opt.via_reduce = 1;
    r.opt.via_reduce_cost = 100;
    r.opt.via_reduce_min_vias = 1;
    r.via_reduce();
    EXPECT_EQ(r.stat["via_reduce_tried"], 0);
    EXPECT_EQ(sorted_segs(r, a), segs);
  }
}

TEST(RouteRepair, RetainsEachConnectedNetAndRestoresItsReport) {
  Router before;
  before.nets.resize(2);
  before.nets[0].name = "a";
  before.nets[0].routed = true;
  before.nets[1].name = "b";
  before.verify_found.push_back({"no-wires", "", "b"});
  before.opt.verify_report = (tmp_dir() / "repair.tsv").string();
  auto trial = before;
  trial.nets[0].routed = false;
  trial.nets[1].routed = true;
  EXPECT_FALSE(preserves_connections(before, trial));
  trial.nets[0].routed = true;
  trial.verify_found = {
      {"open", "", "a (2 parts: disconnected)"}
  };
  // The explanation can contain words that are also net names.
  trial.nets[1].name = "parts:";
  EXPECT_EQ(verified_repair_nets(trial), std::set<int>{0});
  trial.nets[0].clock = true;
  EXPECT_TRUE(verified_repair_nets(trial).empty());
  trial.nets[0].clock = false;
  trial.nets[1].name = "b";
  EXPECT_FALSE(preserves_connections(before, trial));
  trial.write_verify_report();
  EXPECT_NE(text(before.opt.verify_report).find("disconnected"), std::string::npos);
  before.write_verify_report();
  EXPECT_EQ(text(before.opt.verify_report), "kind\tlayer\tnets\txl\tyl\txh\tyh\nno-wires\t\tb\t0\t0\t0\t0\n");
  trial.verify_found.clear();
  EXPECT_TRUE(preserves_connections(before, trial));
}

// End to end: with the verify the pass is a round judged on the written DEF; the delivered DEF reads back.
TEST(RouteViaReduce, RouteFrameWithTheVerifyKeepsOrUndoesTheRound) {
  livehd::routing::Frame request;
  request.lefs = lefs();
  request.input_def = write("via_reduce_frame.def", frame(kMux, kNets));
  request.output_def = (tmp_dir() / "via_reduce_frame_out.def").string();
  const auto off = livehd::routing::route_frame(request, livehd::routing::parse_settings({"--verify", "--via-reduce", "0"}));
  const auto off_def = text(request.output_def);
  EXPECT_EQ(off.stats.find("via_reduce"), std::string::npos) << "off: no trace of the pass";
  ph::Floorplan parsed;
  const auto on = livehd::routing::route_frame(
      request,
      livehd::routing::parse_settings({"--verify", "--via-reduce", "2", "--via-reduce-min-vias", "0", "--via-reduce-cost", "4", "--via-reduce-work", "0"}),
      &parsed);
  const auto value = [&](const std::string& key) -> int64_t {
    const auto at = on.stats.find("\"" + key + "\": ");
    return at == std::string::npos ? -1 : std::stoll(on.stats.substr(at + key.size() + 4));
  };
  EXPECT_EQ(value("via_reduce_round_kept") + value("via_reduce_round_undone"), 0) << "one of the two, set to 1: " << on.stats;
  EXPECT_GE(value("via_reduce_tried"), 2) << "both nets are candidates in the first pass";
  EXPECT_EQ(value("via_reduce_work_stops"), -1);
  EXPECT_LE(value("via_reduce_findings_after"), value("via_reduce_findings_before"));
  ASSERT_EQ(parsed.nets.size(), 2U);
  EXPECT_NO_THROW(ph::verify_def_roundtrip(ph::read_def(request.output_def), parsed));
  const auto routed = [](const std::string& stats) { return stats.substr(stats.find("\"nets_routed\"")).substr(0, 20); };
  EXPECT_EQ(routed(on.stats), routed(off.stats));
}
}  // namespace

namespace {
// Repair in parts (route.partial_ripup). Four rows of a made-up technology with these cells and nets.
std::string toy_frame(const std::vector<std::string>& cells, const std::vector<std::string>& nets, const std::string& pins = "") {
  std::ostringstream d;
  d << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN crowd ;\nUNITS DISTANCE MICRONS 1000 ;\n"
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
  d << "COMPONENTS " << cells.size() << " ;\n";
  for (const auto& cell : cells) {
    d << "- " << cell << " ;\n";
  }
  d << "END COMPONENTS\n" << pins << "NETS " << nets.size() << " ;\n";
  for (size_t i = 0; i < nets.size(); ++i) {
    d << "- n" << i << ' ' << nets[i] << " + USE SIGNAL ;\n";
  }
  d << "END NETS\nEND DESIGN\n";
  return d.str();
}
// The rows crowded: without repairs some nets are left.
std::string crowded_frame(unsigned seed, unsigned fanout) {
  const auto next = [&](size_t below) {
    seed = seed * 1103515245U + 12345U;
    return size_t((seed >> 16) & 0x7fffU) % below;
  };
  std::vector<std::string> cells, nets, inputs;
  for (int r = 0; r < 4; ++r) {
    int x = 0;
    for (int left = 9; left >= 0; --left) {
      const bool nand = next(2) != 0;
      const int width = nand ? 4 : 3, room = 40 - x - width - 4 * left;
      if (room < 0) {
        break;
      }
      x += int(next(size_t(room / (left + 1) + 1)));
      const auto name = "u" + std::to_string(nets.size());
      cells.push_back(name + (nand ? " toy_nand2" : " toy_inv") + " + PLACED ( " + std::to_string(x * 400) + ' ' + std::to_string(r * 3200) + " ) "
                      + (r % 2 ? "FS" : "N"));
      nets.push_back("( " + name + " Y )");
      inputs.push_back(" ( " + name + " A )");
      if (nand) {
        inputs.push_back(" ( " + name + " B )");
      }
      x += width;
    }
  }
  const auto count = nets.size();
  for (const auto& in : inputs) {
    nets[next(count / fanout)] += in;
  }
  std::erase_if(nets, [](const std::string& net) { return net.ends_with(" Y )"); });  // no load
  return toy_frame(cells, nets);
}
// Every wire and keep-out on the tracks, and the vias of every net.
std::vector<std::array<int, 5>> metal_of(const Router& r) {
  std::vector<std::array<int, 5>> out;
  for (size_t l = 0; l < r.L.size(); ++l) {
    for (size_t t = 0; t < r.L[l].tr.size(); ++t) {
      for (const auto& s : r.L[l].tr[t].s) {
        out.push_back({int(l), int(t), s.lo, s.hi, s.net});
      }
    }
  }
  for (size_t n = 0; n < r.nets.size(); ++n) {
    const auto first = out.size();
    for (const auto& v : r.nets[n].vias) {
      out.push_back({-1, int(n), v.cl, v.x, v.y});
    }
    std::sort(out.begin() + std::ptrdiff_t(first), out.end());
  }
  return out;
}

TEST(RouteRepair, InPartsConnectsEveryNetItTouchedOrPutsAllMetalBack) {
  int kept = 0, undone = 0, escapes = 0;
  int64_t through = 0;
  for (const auto& [seed, fanout] : std::vector<std::pair<unsigned, unsigned>>{
           { 36, 2},
           {146, 2},
           {  9, 1},
           { 45, 1},
           { 49, 1},
           { 61, 1}
  }) {
    SCOPED_TRACE(seed);
    Router r;
    r.opt.retry_passes = r.opt.final_passes = 1;
    r.opt.retry_failed_branch = true;
    r.opt.detour_max = 1.5;
    r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"}, write("crowd.def", crowded_frame(seed, fanout)));
    r.run();
    for (int n = 0; n < int(r.nets.size()); ++n) {
      if (r.nets[n].routed) {
        continue;
      }
      for (const auto& pin : r.nets[n].pins) {  // the ways out of its cells are kept for it
        escapes += r.reserve_cell(pin.comp);
      }
      std::vector<char> routed;
      for (const auto& net : r.nets) {
        routed.push_back(net.routed);
      }
      const auto failures = [&] {  // what counts against a net in later tries
        std::vector<std::pair<int, bool>> out;
        for (const auto& net : r.nets) {
          out.emplace_back(net.detour_fails, net.guide_failed);
        }
        return out;
      };
      const auto before = metal_of(r);
      const auto counted = failures();
      const auto skipped = r.stat["blocked_sink_retries_skipped"];
      const bool ok = r.repair_in_parts(n);
      EXPECT_EQ(r.stat["blocked_sink_retries_skipped"], skipped);  // the pins that can be reached get their wires first
      if (!ok) {
        ++undone;
        EXPECT_EQ(metal_of(r), before);
        EXPECT_EQ(failures(), counted);
        EXPECT_FALSE(r.nets[n].routed);
        continue;
      }
      ++kept;
      EXPECT_TRUE(r.nets[n].routed);
      for (int m = 0; m < int(r.nets.size()); ++m) {
        if (m == n || routed[m]) {
          EXPECT_TRUE(r.nets[m].routed) << r.nets[m].name;
          EXPECT_EQ(r.parts_left(m), 1) << r.nets[m].name;
        }
      }
    }
    through += r.stat["partial_joins_through"];
  }
  EXPECT_GT(kept, 0);
  EXPECT_GT(undone, 0);
  EXPECT_GT(through, 0);
  EXPECT_GT(escapes, 0);
}

TEST(RouteRepair, InPartsKeepsToTheBoundsOfEveryRepair) {
  int64_t tried = 0, longest = 0;
  for (const unsigned seed : {26U, 36U, 89U, 107U, 146U}) {
    SCOPED_TRACE(seed);
    const auto run = [&](double total, double detour, double one = 8, int64_t limit = 0) {
      Router r;
      r.opt.partial_ripup = true;
      r.opt.final_passes = 5;
      r.opt.recover_total = total;
      r.opt.recover_expand = one;
      r.opt.work_limit = limit;
      r.opt.detour_max = detour;
      r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"}, write("crowd.def", crowded_frame(seed, 2)));
      r.run();
      return r.stat;
    };
    auto free = run(0, 0), few = run(1e-9, 0), near = run(0, 1.2), poor = run(0, 0, 1e-9), brief = run(0, 0, 8, free["pass_1_end_expansions"]);
    tried += free["partial_tried"];
    EXPECT_EQ(poor["partial_expansions"], 0);   // no net may search for its repairs
    EXPECT_EQ(brief["partial_expansions"], 0);  // the run has no search left when the repairs begin
    longest = std::max(longest, free["detour_ratio_max_x1000"]);
    EXPECT_LE(few["partial_tried"], 1);  // the first repair spends the search of them all
    EXPECT_LE(near["detour_ratio_max_x1000"], 1200);
  }
  EXPECT_GT(tried, 5);
  EXPECT_GT(longest, 1200);
}

TEST(RouteRepair, InPartsLeavesNoOpenNetAndNoSpacingFinding) {
  int tried = 0;
  for (const unsigned seed : {26U, 36U, 89U, 107U, 146U}) {
    SCOPED_TRACE(seed);
    livehd::routing::Frame request;
    request.lefs = {"inou/lefdef/tests/data/cut_rules_toy.lef"};
    request.input_def = write("crowd_in.def", crowded_frame(seed, 2));
    request.output_def = write("crowd_out.def", "");
    const auto outcome = livehd::routing::route_frame(
        request, livehd::routing::parse_settings({"--verify", "--retry-passes", "1", "--final-passes", "5", "--ripup", "3", "--partial-ripup"}));
    for (const auto& [kind, count] : outcome.findings) {
      ADD_FAILURE() << count << ' ' << kind;
    }
    tried += outcome.stats.find("\"partial_tried\": ") != std::string::npos;
  }
  EXPECT_GT(tried, 0);
}

TEST(RouteRepair, InPartsKeepsLegalWiresThatOnlyTheTilePlanRefused) {
  // Net 0 has to cross from the left column of tiles to the right one. The plan has one track for that in each of the 16
  // rows, and each is reserved for a net that waits (without pins here) and has no other way.
  std::vector<std::string> nets(17);
  nets[0] = "( u0 Y ) ( u1 A )";
  auto plan = std::make_shared<livehd::gcell::Hints>();
  plan->cols = 2;
  plan->rows = 16;
  plan->tile_w = 8000;
  plan->tile_h = 800;
  plan->site_capacity.assign(32, 80);
  for (int row = 0; row < 16; ++row) {
    plan->edge_capacity.insert(plan->edge_capacity.end(), {1, 100, 1, 100});  // east and north of both tiles
    plan->nets["n" + std::to_string(row + 1)].edges = {2 * row, 2 * row + 1};
  }
  const auto def = write("plan.def", toy_frame({"u0 toy_inv + PLACED ( 1200 3200 ) FS", "u1 toy_inv + PLACED ( 12000 6400 ) N"}, nets));
  // With passes to spare, the run goes back to its best state, which may be one from before the transactions.
  for (const auto& [on, passes] : std::vector<std::pair<bool, int>>{
           {false, 2},
           { true, 2},
           { true, 5}
  }) {
    SCOPED_TRACE(passes);
    Router r;
    r.opt.gcell_bind = r.opt.gcell_repair = true;
    r.opt.partial_ripup = on;
    r.opt.final_passes = passes;
    r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"}, def);
    r.hints = plan;
    r.run();
    EXPECT_GT(r.stat["gcell_requests_rejected"], 0);
    EXPECT_EQ(r.nets[0].routed, on);
    EXPECT_EQ(r.stat["partial_over_plan"], on);
    if (on) {
      EXPECT_EQ(r.parts_left(0), 1);
      EXPECT_EQ(r.nets[0].routed_by, rb_txn);
    } else {
      EXPECT_EQ(r.nets[0].fail_why, "global-edge-capacity");
    }
  }
}

TEST(RouteRepair, MovesAPassingNetInTheTilePlanToLetAPinOut) {
  // Four by four tiles. The driver of net 0 is in tile 5, whose one way out, the edge to tile 6, has one track. Net 1 only
  // passes through tile 5 and routes first, as planned. With room in the row above it moves there, in the plan and then in
  // metal, and net 0 gets the track. Without, net 0 takes a second track there: the plan's one is an estimate, its wires fit.
  auto plan = std::make_shared<livehd::gcell::Hints>();
  plan->cols = plan->rows = 4;
  plan->tile_w = 4000;
  plan->tile_h = 3200;
  plan->site_capacity.assign(16, 40);
  plan->nets["n1"].edges = {8, 10};
  const auto def = write("passing.def", toy_frame({"u0 toy_inv + PLACED ( 4400 3200 ) FS", "u1 toy_inv + PLACED ( 14400 3200 ) FS",
                                                   "u2 toy_inv + PLACED ( 2400 3200 ) FS", "u3 toy_inv + PLACED ( 8800 3200 ) FS"},
                                                  {"( u0 Y ) ( u1 A )", "( u2 Y ) ( u3 A )"}));
  for (const bool room : {false, true}) {
    SCOPED_TRACE(room);
    plan->edge_capacity.assign(32, 4);
    plan->edge_capacity[8] = plan->edge_capacity[10] = 1;
    plan->edge_capacity[3] = plan->edge_capacity[11] = 0;
    for (int row : {0, 2, 3}) {
      plan->edge_capacity[2 * (4 * row + 1)] = room && row == 2 ? 4 : 0;
    }
    Router r;
    r.opt.gcell_bind = r.opt.gcell_repair = r.opt.partial_ripup = true;
    r.opt.final_passes = 2;
    r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"}, def);
    r.hints = plan;
    r.run();
    for (int n : {0, 1}) {
      EXPECT_TRUE(r.nets[n].routed) << r.nets[n].fail_why;
      EXPECT_EQ(r.parts_left(n), 1);
    }
    EXPECT_EQ(r.stat["plan_kept"], room);
    const auto recorded = [&] {  // the ledger has the nets where their wires are
      EXPECT_EQ(r.route_ledger->path(1).size(), room ? 4u : 2u);
      EXPECT_EQ(r.route_ledger->users(10), room ? std::set<int>{0} : (std::set<int>{0, 1}));
    };
    recorded();
    r.run(true);  // it reads the plan again, in which net 1 has its old path
    recorded();
  }
}

TEST(RouteRepair, AMovedNetRoutesAlongItsNewPath) {
  // Four columns and eight rows of tiles. Net 1 has its guide in row 3, and net 0 needs the one track there. Only row 6 leads
  // around: that is out of reach of a search along the old guide.
  auto plan = std::make_shared<livehd::gcell::Hints>();
  plan->cols = 4;
  plan->rows = 8;
  plan->tile_w = 4000;
  plan->tile_h = 1600;
  plan->site_capacity.assign(32, 40);
  auto& old = plan->nets["n1"];
  old.edges = {12, 13, 13, 14};
  old.gcells = {12, 13, 14};
  old.pins = 2;
  for (int tile = 0; tile < 32; ++tile) {
    const int row = tile / 4;
    plan->edge_capacity.push_back(row == 6 || tile == 14 ? 4 : row == 3 ? 1 : 0);  // east
    plan->edge_capacity.push_back(tile == 9 || tile == 13 ? 0 : 4);                // north: none from the driver of net 0
  }
  const auto def = write("moved.def", toy_frame({"u0 toy_inv + PLACED ( 4400 3200 ) FS", "u1 toy_inv + PLACED ( 14400 3200 ) FS",
                                                 "u2 toy_inv + PLACED ( 2400 3200 ) FS", "u3 toy_inv + PLACED ( 8800 3200 ) FS"},
                                                {"( u0 Y ) ( u1 A )", "( u2 Y ) ( u3 A )"}));
  const std::vector<int> around{17, 25, 29, 33, 37, 41, 45, 48, 50};  // its wires begin in row 2
  for (const bool full : {false, true}) {
    SCOPED_TRACE(full);
    Router r;
    r.opt.gcell_bind = r.opt.gcell_repair = r.opt.partial_ripup = true;
    r.opt.gcell_margin = 0;
    r.opt.retry_passes = r.opt.final_passes = 1;
    r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"}, def);
    r.hints = plan;
    r.run();
    ASSERT_FALSE(r.nets[0].routed);
    ASSERT_TRUE(r.nets[1].routed) << r.nets[1].fail_why;
    const auto now = r.route_ledger->path(1);
    for (int l = 0; full && l < int(r.L.size()); ++l) {  // the track of net 1 is the only one there is
      for (int k = 0; k < int(r.L[l].tr.size()); ++k) {
        if (std::ranges::none_of(r.L[l].tr[k].s, [](const auto& s) { return s.net == 1; })) {
          r.block(l, k, 0, 16000, -2);
        }
      }
    }
    const auto metal = metal_of(r);
    for (const int64_t most : {1, 100000}) {  // to look for new paths is search too, counted by the time it takes
      const auto before = r.expansions;
      r.stat["plan_tiles_visited"] = 0;
      r.txn_begin();
      EXPECT_EQ(r.replan(0, r.packed_edges(0), 2, before + most).empty(), most == 1);
      r.txn_undo();
      EXPECT_GE(r.stat["plan_tiles_visited"], Router::plan_tiles);
      EXPECT_LE(r.stat["plan_tiles_visited"], most * Router::plan_tiles);
      EXPECT_EQ(r.expansions - before, r.stat["plan_tiles_visited"] / Router::plan_tiles);
      EXPECT_EQ(r.route_ledger->path(1), now);
      EXPECT_EQ(metal_of(r), metal);
    }
    EXPECT_EQ(r.repair_by_plan(0), !full);
    EXPECT_EQ(r.nets[0].routed, !full) << r.nets[0].fail_why;
    EXPECT_TRUE(r.nets[1].routed) << r.nets[1].fail_why;
    EXPECT_EQ(r.stat["plan_nets_moved"], 1);
    EXPECT_EQ(r.stat["plan_paths_routed"], full ? 1 : 2);
    EXPECT_EQ(r.route_ledger->path(1), full ? now : around);
    EXPECT_EQ(r.net_hint[1], &old);
    EXPECT_FALSE(r.nets[1].guide_failed);
    if (full) {
      EXPECT_EQ(metal_of(r), metal);
    }
  }
}

TEST(RouteRepair, ThePlanJoinsARoutedNetWhereItsWiresBegin) {
  // Pins on M1, wires from M2 up. The pins of net 1 reach over a border between two rows of tiles: their middle is in the
  // upper one, which has no tracks here, and the wires begin in the lower one. There net 1 has the one track that net 0
  // needs. It can go through the bottom row, but no way leads to the upper one.
  auto plan = std::make_shared<livehd::gcell::Hints>();
  plan->cols = plan->rows = 4;
  plan->tile_w = 4000;
  plan->tile_h = 4000;
  plan->y0 = -3400;
  plan->site_capacity.assign(16, 40);
  plan->nets["n1"].edges = {8, 10};
  plan->edge_capacity.assign(32, 4);
  plan->edge_capacity[8] = plan->edge_capacity[10] = 1;
  plan->edge_capacity[3] = 0;
  for (int tile = 4; tile < 16; ++tile) {
    plan->edge_capacity[2 * tile + 1] = 0;
    plan->edge_capacity[2 * tile] = tile < 8 ? plan->edge_capacity[2 * tile] : 0;
  }
  Router r;
  r.opt.layers = "M2:M4";
  r.opt.gcell_bind = r.opt.gcell_repair = r.opt.partial_ripup = true;
  r.opt.final_passes = 2;
  r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"},
          write("border.def", toy_frame({"u0 toy_inv + PLACED ( 4400 0 ) N", "u1 toy_inv + PLACED ( 14400 0 ) N", "u2 toy_inv + PLACED ( 2400 3200 ) FS",
                                         "u3 toy_inv + PLACED ( 8800 3200 ) FS"},
                                        {"( u0 Y ) ( u1 A )", "( u2 Y ) ( u3 A )"})));
  r.hints = plan;
  r.run();
  EXPECT_TRUE(r.nets[0].routed) << r.nets[0].fail_why;
  EXPECT_TRUE(r.nets[1].routed) << r.nets[1].fail_why;
  EXPECT_EQ(r.stat["plan_kept"], 1);
  EXPECT_EQ(r.stat["partial_over_plan"], 0);
}

TEST(RouteRepair, InPartsLeavesANetWithAFloatingCellAlone) {
  // Its cells would keep the sites that a repair gave them when the repair is undone, and their neighbours would not.
  Router r;
  r.opt.prelegal = true;
  r.setup({"inou/lefdef/tests/data/cut_rules_toy.lef"},
          write("floating.def", toy_frame({"u0 toy_inv + PLACED ( 1200 3200 ) FS", "u1 toy_inv + PLACED ( 12000 6400 ) N"}, {"( u0 Y ) ( u1 A )"})));
  ASSERT_FALSE(r.cinfo[r.nets[0].pins[0].comp].settled);
  EXPECT_FALSE(r.repair_in_parts(0));
  EXPECT_EQ(r.stat["partial_tried"], 0);
  EXPECT_FALSE(r.cinfo[r.nets[0].pins[0].comp].settled);
}

TEST(RouteRepair, ANetThatStepsAsideTwiceComesBackWhole) {
  // The way of net 1 runs over the metal of a pin of net 0, which cannot leave. Both tries fail and both find net 0 there.
  Router r;
  r.opt.retry_passes = r.opt.final_passes = 1;
  r.setup(
      {"inou/lefdef/tests/data/cut_rules_toy.lef"},
      write("aside.def", toy_frame({"u0 toy_inv + PLACED ( 1200 3200 ) FS", "u2 toy_inv + PLACED ( 4000 9600 ) FS", "u3 toy_inv + PLACED ( 8000 9600 ) FS"},
                                   {"( u0 Y ) ( PIN p )", "( u2 Y ) ( u3 A )"},
                                   "PINS 1 ;\n- p + NET n0 + DIRECTION OUTPUT + USE SIGNAL + LAYER M3 ( -70 -1000 ) ( 70 1000 ) + PLACED ( 11400 8000 ) N ;\n"
                                   "END PINS\n")));
  r.run();
  ASSERT_TRUE(r.nets[0].routed);
  ASSERT_FALSE(r.own[0].empty());
  const auto bar = r.own[0].front();
  std::vector<int64_t> path;
  Cand start;
  start.L = bar.l;
  start.t = bar.t;
  for (size_t s = 0; s < r.L[bar.l].stops.size(); ++s) {
    if (r.L[bar.l].stops[s] > bar.lo && r.L[bar.l].stops[s] < bar.hi) {
      path.push_back(r.sid(bar.l, bar.t, int(s)));
      start.s = int(s);
    }
  }
  r.xy(start.L, start.t, start.s, start.x, start.y);
  ASSERT_GT(path.size(), 1u);
  const auto accesses = [&] {
    std::vector<std::pair<int, bool>> out;
    for (const auto& pin : r.nets[0].pins) {
      out.emplace_back(pin.used, pin.conn);
    }
    return out;
  };
  const auto metal = metal_of(r);
  const auto pins = accesses();
  r.rippable.assign(r.nets.size(), 1);
  std::vector<int> cut;
  EXPECT_FALSE(r.take_way(1, path, &start, nullptr, cut));
  EXPECT_TRUE(cut.empty());
  EXPECT_EQ(metal_of(r), metal);
  EXPECT_EQ(accesses(), pins);
}
}  // namespace
