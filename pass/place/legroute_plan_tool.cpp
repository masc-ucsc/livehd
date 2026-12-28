// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// legroute_plan_tool DEF SHARE [--layers LOW:HIGH] [--replay-routed NETS.tsv] LEF...: the placement planner's global route on a placed DEF, for
// comparing its capacity model against another router's result on the same placement.
// Replay pools regular signal centerlines across layers and checks a one-tile margin around the fresh guides.
// It preserves snapshot rules but does not charge additional tracks for nondefault widths or spacing.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "legroute.hpp"
#include "legroute_replay.hpp"
#include "steiner_topology.hpp"

int main(int argc, char** argv) {
  const bool layers = argc > 3 && std::string_view(argv[3]) == "--layers";
  const int mode = layers ? 5 : 3;
  const bool replay = argc > mode && std::string_view(argv[mode]) == "--replay-routed";
  const int first_lef = mode + (replay ? 2 : 0);
  if (argc <= first_lef) {
    std::fprintf(stderr, "usage: legroute_plan_tool DEF CAPACITY_SHARE [--layers LOW:HIGH] [--replay-routed NETS.tsv] LEF...\n");
    return 2;
  }
  if (replay && (std::getenv("TREE_LEDGER") || std::getenv("PIN_SPREAD_DEF") || std::getenv("LHD_REPAIR_DEF"))) {
    std::fprintf(stderr, "route replay is incompatible with TREE_LEDGER, PIN_SPREAD_DEF and LHD_REPAIR_DEF\n");
    return 2;
  }
  namespace ph = livehd::physical;
  std::vector<std::string> lefs(argv + first_lef, argv + argc);
  const auto tech = ph::read_lef(lefs);
  auto fp = replay ? ph::read_def_snapshot(argv[1], &tech) : ph::read_def(argv[1]);
  if (const char* path = std::getenv("TREE_LEDGER")) {
    // The wire ledger's trees, TREE_LEDGER=gcell.hints: per signal net of the DEF, a TSV row on stdout
    // with its HPWL, the tree the global route followed (from the hints; empty for a maze tree), the Prim-Dijkstra tree
    // (alpha 0.3, driver first) and FLUTE's shortest tree on the same pins, and the global route's length (edges times
    // the gcell side), all in DBU. Pins are LEF pin shape 0 centres; nothing is routed.
    livehd::gcell::Hints hints;  // TREE_LEDGER=none: no hints, the global-route columns stay -1
    if (std::string_view(path) != "none") {
      std::ifstream in(path);
      hints = livehd::gcell::read_hints(in);
    }
    livehd::placement::initialize_flute_tables();
    std::unordered_map<std::string_view, const ph::Component*> comps;
    std::unordered_map<std::string_view, const ph::Terminal*> terms;
    for (const auto& c : fp.components) {
      comps.emplace(std::string_view(c.name), &c);
    }
    for (const auto& t : fp.terminals) {
      terms.emplace(std::string_view(t.name), &t);
    }
    const auto length = [](const livehd::placement::Steiner_topology& st) {
      int64_t sum = 0;
      for (const auto& [a, b] : st.edges) {
        sum += std::llabs(st.locations[a].first - st.locations[b].first) + std::llabs(st.locations[a].second - st.locations[b].second);
      }
      return sum;
    };
    std::printf("net\tpins\tclock\thpwl\tbuilt_tree\tpd_tree\tflute_tree\tgr_len\tgr_kind\tno_pattern\n");
    for (const auto& net : fp.nets) {
      if (net.connections.size() < 2 || (!net.use.empty() && net.use != "SIGNAL" && net.use != "CLOCK")) {
        continue;
      }
      std::vector<livehd::placement::Steiner_location> pins;
      size_t driver = 0;
      bool clock = net.use == "CLOCK";
      for (const auto& conn : net.connections) {
        if (std::string_view(conn.instance) == "PIN") {
          const auto t = terms.find(std::string_view(conn.pin));
          if (t == terms.end()) {
            continue;
          }
          if (t->second->direction == "INPUT") {
            driver = pins.size();
          }
          pins.emplace_back(t->second->x, t->second->y);
          continue;
        }
        const auto c = comps.find(std::string_view(conn.instance));
        if (c == comps.end()) {
          continue;
        }
        double x = double(c->second->place.x), y = double(c->second->place.y);
        const auto m = tech.macros.find(c->second->macro.str());
        if (m != tech.macros.end()) {
          const auto p = m->second.pins.find(conn.pin.str());
          if (p != m->second.pins.end() && !p->second.shapes.empty()) {
            const auto [ox, oy] = ph::oriented_center(m->second, p->second.shapes.front().rect, c->second->place.orientation);
            x += ox * double(fp.dbu);
            y += oy * double(fp.dbu);
            clock = clock || p->second.use == "CLOCK";
            if (p->second.direction == "OUTPUT") {
              driver = pins.size();
            }
          }
        }
        pins.emplace_back(int64_t(std::llround(x)), int64_t(std::llround(y)));
      }
      if (pins.size() < 2) {
        continue;
      }
      int64_t xl = INT64_MAX, yl = INT64_MAX, xh = INT64_MIN, yh = INT64_MIN;
      for (const auto& [x, y] : pins) {
        xl = std::min(xl, x);
        xh = std::max(xh, x);
        yl = std::min(yl, y);
        yh = std::max(yh, y);
      }
      // relative coordinates keep the topology's integer range (as legroute does with the grid origin)
      std::vector<livehd::placement::Steiner_location> rel = pins;
      for (auto& [x, y] : rel) {
        x -= xl;
        y -= yl;
      }
      int64_t pd = -1, flute = -1;
      try {
        pd = length(livehd::placement::timing_steiner_topology(rel, driver));
      } catch (const std::exception&) {
      }
      try {
        flute = length(livehd::placement::steiner_topology(rel));
      } catch (const std::exception&) {
      }
      int64_t built = -1, gr = -1;
      int kind = -1, no_pattern = 0;
      if (const auto h = hints.nets.find(std::string(net.name)); h != hints.nets.end()) {
        const auto& hn = h->second;
        kind = hn.kind;
        no_pattern = hn.no_pattern;
        if (!hn.tree_edges.empty()) {
          built = 0;
          for (size_t e = 0; e + 1 < hn.tree_edges.size(); e += 2) {
            const size_t a = size_t(hn.tree_edges[e]) * 2, b = size_t(hn.tree_edges[e + 1]) * 2;
            if (a + 1 < hn.tree_xy.size() && b + 1 < hn.tree_xy.size()) {
              built += std::llabs(hn.tree_xy[a] - hn.tree_xy[b]) + std::llabs(hn.tree_xy[a + 1] - hn.tree_xy[b + 1]);
            }
          }
        }
        gr = 0;
        for (size_t e = 0; e + 1 < hn.edges.size(); e += 2) {
          gr += std::abs(hn.edges[e] - hn.edges[e + 1]) == 1 ? hints.tile_w : hints.tile_h;
        }
      }
      std::printf("%s\t%zu\t%d\t%lld\t%lld\t%lld\t%lld\t%lld\t%d\t%d\n", net.name.str().c_str(), pins.size(), int(clock), (long long)(xh - xl + yh - yl),
                  (long long)built, (long long)pd, (long long)flute, (long long)gr, kind, no_pattern);
    }
    return 0;
  }
  if (std::getenv("GAPS")) {
    std::vector<ph::Rect> gaps;
    (void)ph::rectangular_placement_frame(fp, tech, &gaps);
    std::printf("routing gaps %zu\n", gaps.size());
    double area = 0;
    for (const auto& r : gaps) {
      area += (r.xh - r.xl) * (r.yh - r.yl);
    }
    std::printf("gap area %.4g of die %.4g\n", area, (fp.die.xh - fp.die.xl) * (fp.die.yh - fp.die.yl));
    std::sort(gaps.begin(), gaps.end(), [](const auto& a, const auto& b) { return (a.xh - a.xl) > (b.xh - b.xl); });
    for (size_t i = 0; i < gaps.size() && i < 12; ++i) {
      std::printf("gap %.0f %.0f %.0f %.0f (w %.1f um h %.1f um)\n", gaps[i].xl, gaps[i].yl, gaps[i].xh, gaps[i].yh, (gaps[i].xh - gaps[i].xl) / fp.dbu,
                  (gaps[i].yh - gaps[i].yl) / fp.dbu);
    }
    size_t n = 0;
    for (const auto& c : fp.components) {
      const auto m = tech.macros.find(c.macro.str());
      if (m != tech.macros.end() && ph::hard_macro(m->second) && n++ < 6) {
        std::printf("macro %s %s status %d at %.0f %.0f\n", c.name.str().c_str(), c.macro.str().c_str(), int(c.place.status), double(c.place.x),
                    double(c.place.y));
      }
    }
  }
  livehd::placement::Legroute_options lopt;
  if (layers) {
    lopt.route_layers = argv[4];
  }
  const char* pin_spread_def = std::getenv("PIN_SPREAD_DEF");
  lopt.spread_full_pins = pin_spread_def != nullptr;
  if (pin_spread_def && std::ranges::any_of(fp.nets, [](const auto& net) { return !net.wires.empty(); })) {
    std::fprintf(stderr, "pin spread requires a placement without routed regular nets\n");
    return 2;
  }
  // LHD_REPAIR_DEF=path: the gate's final local repair (place.legroute.repair_moves, default 20000 here, or
  // LHD_REPAIR_MOVES; LHD_REPAIR_REACH gcells; LHD_RESCUE_POPS for the rescue):
  // the proposed moves applied and written to path
  const char* repair_def = std::getenv("LHD_REPAIR_DEF");
  if (repair_def) {
    lopt.repair_moves = std::getenv("LHD_REPAIR_MOVES") ? unsigned(std::atoi(std::getenv("LHD_REPAIR_MOVES"))) : 20000u;
    if (const char* v = std::getenv("LHD_REPAIR_REACH")) {
      lopt.repair_reach = unsigned(std::atoi(v));
    }
  }
  if (const char* v = std::getenv("LHD_RESCUE_POPS")) {
    lopt.rescue_pops = size_t(std::atoll(v));  // place.legroute.rescue_pops
  }
  lopt.capacity_share = std::stod(argv[2]);
  lopt.global_pattern = true;
  if (replay) {
    lopt.keep_edge_capacity = true;
  }
  if (const char* v = std::getenv("PIN_CHARGE")) {
    lopt.pin_charge = std::atof(v);  // pin-aware capacity (default 1, 0 off)
  }
  if (const char* v = std::getenv("HARD_PIN_LIMIT")) {
    lopt.hard_pin_limit = std::atof(v);
  }
  if (const char* v = std::getenv("DENSITY_LIMIT")) {
    lopt.cell_density_limit = std::atof(v);  // per-gcell limits (0 off)
  }
  if (const char* v = std::getenv("INTERNAL_PIN_LIMIT")) {
    lopt.internal_pin_limit = std::atof(v);
  }
  if (const char* v = std::getenv("EXTERNAL_PIN_LIMIT")) {
    lopt.external_pin_limit = std::atof(v);  // hard pins per gcell (default 12, -1 auto, 0 off)
  }
  // place.legroute.local_soft (flow default keep_hard_pins): LOCAL_SOFT unset = false, keep_hard_pins, else true
  lopt.local_soft = std::getenv("LOCAL_SOFT") != nullptr;
  lopt.local_soft_keep_hard = lopt.local_soft && std::string_view(std::getenv("LOCAL_SOFT")) == "keep_hard_pins";
  if (const char* v = std::getenv("TILE_ROWS")) {
    lopt.tile_rows = unsigned(std::atoi(v));  // gcell size (defaults 2 x 2)
  }
  if (const char* v = std::getenv("TILE_FLOPS")) {
    lopt.tile_flops = unsigned(std::atoi(v));
  }
  lopt.clock_charge = std::getenv("NO_CLOCK") == nullptr;
  lopt.exclusions_block_routing = std::getenv("EXCL") != nullptr;
  lopt.route_escape = argc > 0 && std::getenv("NO_ESCAPE") == nullptr;  // the flow routes on the escape layer too
  // place.legroute.capacity_model=real (p5g): PG shapes take tracks by length, the routed share from the profile
  // (CAPACITY_SHARE argument ignored then); REAL_SHARE: the real capacity check's share (default: the profile's)
  lopt.pg_partial_tracks = std::getenv("MODEL_REAL") != nullptr || std::getenv("PG_PARTIAL") != nullptr;
  lopt.share_from_profile = std::getenv("MODEL_REAL") != nullptr || std::getenv("SHARE_PROFILE") != nullptr;
  if (const char* v = std::getenv("REAL_SHARE")) {
    lopt.real_share = std::atof(v);
  }
  if (const char* v = std::getenv("RIP_WINDOW")) {
    lopt.global_rip_window = unsigned(std::atoi(v));  // place.legroute.global_rip_window
  }
  if (const char* v = std::getenv("HALO_DBU")) {  // the flow's macro halo in DBU, "x,y" (the gate plans with it)
    lopt.macro_halo_x_dbu = std::atoll(v);
    const char* comma = std::strchr(v, ',');
    lopt.macro_halo_y_dbu = comma ? std::atoll(comma + 1) : lopt.macro_halo_x_dbu;
  }
  if (const char* path = std::getenv("FEEDBACK")) {  // the router's gcell report: FEEDBACK_K tracks cut per failed net
    const int k = std::getenv("FEEDBACK_K") ? std::atoi(std::getenv("FEEDBACK_K")) : 1;
    std::ifstream in(path);
    std::string line;
    size_t cut = 0;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#' || line.rfind("col", 0) == 0) {
        continue;
      }
      std::istringstream ls(line);
      int col = 0, row = 0, gcell = 0, count = 0;
      std::string kind;
      if (ls >> col >> row >> gcell >> kind >> count && gcell >= 0 && kind != "no_site" && kind != "unattempted") {
        lopt.gcell_cuts.emplace_back(gcell, k * count);
        cut += size_t(k * count);
      }
    }
    std::printf("feedback %zu gcells, %zu tracks cut\n", lopt.gcell_cuts.size(), cut);
  }
  livehd::placement::Legroute_congestion cg;
  livehd::placement::Legroute_cut_check cut;
  livehd::gcell::Hints hints;  // env HINTS=path: the gcell hints file for `lhd route --set route.gcell_hints=path`
  const auto plan = livehd::placement::legroute_plan(tech, fp, livehd::timing::Feedback{}, lopt, {}, ph::detect_tech_profile(tech), 100000, &cg, nullptr,
                                                     replay || std::getenv("HINTS") ? &hints : nullptr, &cut);
  if (replay) {
    std::ofstream nets(argv[mode + 1]);
    const auto r = livehd::placement::replay_routes(fp, hints, nets);
    nets.close();
    if (!nets) {
      std::fprintf(stderr, "could not write route replay to %s\n", argv[mode + 1]);
      return 2;
    }
    std::printf(
        "replay {\"x0\":%lld,\"y0\":%lld,\"tile_w\":%lld,\"tile_h\":%lld,\"cols\":%d,\"rows\":%d,"
        "\"wired\":%zu,\"unwired\":%zu,\"excluded\":%zu,\"crossings_h\":%zu,\"crossings_v\":%zu,\"zero_capacity_crossings\":%zu,"
        "\"overflow_edges\":%zu,\"overflow_tracks\":%zu,\"compared_nets\":%zu,\"compared_crossings\":%zu,\"guide_edges\":%zu,"
        "\"shared_edges\":%zu,\"outside_margin1_nets\":%zu,\"outside_margin1_crossings\":%zu}\n",
        (long long)hints.x0, (long long)hints.y0, (long long)hints.tile_w, (long long)hints.tile_h, hints.cols, hints.rows, r.wired, r.unwired, r.excluded,
        r.crossings_h, r.crossings_v, r.zero_capacity_crossings, r.overflow_edges, r.overflow_tracks, r.compared_nets, r.compared_crossings, r.guide_edges,
        r.shared_edges, r.outside_margin1_nets, r.outside_margin1_crossings);
  }
  std::printf("signal cut: %zu nets across %s %d, %zu admitted tracks, ratio %.3f\n", cut.cut_nets, cut.cut_vertical ? "column" : "row", cut.cut_index,
              cut.cut_tracks, cut.cut_ratio);
  if (pin_spread_def) {
    for (const auto& move : plan.pin_moves) {
      fp.components.at(move.component).place.x = move.x;
      fp.components.at(move.component).place.y = move.y;
    }
    ph::write_def(fp, pin_spread_def);
    std::printf("pin spread: %zu cells in proposal\n", plan.pin_moves.size());
  }
  if (repair_def) {
    for (const auto& move : plan.repairs) {
      fp.components.at(move.component).place.x = move.x;
      fp.components.at(move.component).place.y = move.y;
    }
    ph::write_def(fp, repair_def);
    std::printf("repair: %zu cells moved, %zu gcells left over by its count\n", plan.repairs.size(), plan.repair_left);
  }
  for (int h : {1, 0}) {
    const auto& dem = h ? cg.demand_h : cg.demand_v;
    const auto& lim = h ? cg.limit_h : cg.limit_v;
    double sd = 0, sl = 0;
    size_t n = 0, over = 0;
    std::vector<double> util;
    for (size_t i = 0; i < dem.size() && i < lim.size(); ++i) {
      if (lim[i] <= 0 && dem[i] == 0) {
        continue;
      }
      sd += double(dem[i]);
      sl += double(lim[i]);
      ++n;
      over += dem[i] > size_t(std::max(0, lim[i]));
      util.push_back(lim[i] > 0 ? double(dem[i]) / lim[i] : 9);
    }
    std::sort(util.begin(), util.end());
    auto q = [&](double f) { return util.empty() ? 0.0 : util[size_t(f * (util.size() - 1))]; };
    std::printf("%s edges %zu mean demand %.2f mean limit %.2f over %zu util p50 %.2f p90 %.2f p99 %.2f max %.2f\n", h ? "H" : "V", n, n ? sd / n : 0,
                n ? sl / n : 0, over, q(.5), q(.9), q(.99), q(1));
  }
  std::printf("%s\n", livehd::placement::legroute_plan_json(plan).c_str());
  {  // the B5 stop rule on this placement, as the flow would judge it with no core growth left
    const auto failure = livehd::placement::legroute_failure(plan, false, std::getenv("MODEL_REAL") ? "real" : "comfort");
    std::printf("failure %s\n%s\n", failure.json().c_str(), failure.line().c_str());
  }
  if (std::getenv("FAILS")) {
    for (size_t i = 0; i < plan.failures.size() && i < 400; ++i) {
      std::printf("FAIL %s\n", plan.failures[i].net_name.c_str());
    }
  }
  if (const char* path = std::getenv("HINTS")) {
    std::ofstream f(path);
    livehd::gcell::write_hints(hints, f);
    std::printf("hints %zu nets %zu cells -> %s\n", hints.nets.size(), hints.cells.size(), path);
  }
  if (const char* dump = std::getenv("DUMP")) {  // cols rows, then limit_h and limit_v per tile (grid order)
    FILE* f = std::fopen(dump, "w");
    std::fprintf(f, "%d %d %lld %lld %lld %lld\n", plan.cols, plan.rows, (long long)cg.bounds.xl, (long long)cg.bounds.yl, (long long)plan.tile_width_dbu,
                 (long long)plan.tile_height_dbu);
    for (int v : cg.limit_h) {
      std::fprintf(f, "%d ", v);
    }
    std::fprintf(f, "\n");
    for (int v : cg.limit_v) {
      std::fprintf(f, "%d ", v);
    }
    std::fprintf(f, "\n");
    for (auto v : cg.demand_h) {
      std::fprintf(f, "%zu ", v);  // x-major, like the limits
    }
    std::fprintf(f, "\n");
    for (auto v : cg.demand_v) {
      std::fprintf(f, "%zu ", v);
    }
    std::fprintf(f, "\n");
    for (double v : cg.pin_utilization) {
      std::fprintf(f, "%.4g ", v);
    }
    std::fprintf(f, "\n");
    std::fprintf(f, "\n");  // the layered route's line (retired): empty, so the readers keep their line numbers
    for (double v : cg.hard_pin_use) {
      std::fprintf(f, "%.4g ", v);  // the gcell limits: hard pins, density, pins (x-major)
    }
    std::fprintf(f, "\n");
    std::fclose(f);
  }
  std::printf("rescue: %zu search-limited nets searched again, %zu connected\n", plan.rescue_attempts, plan.rescue_connected);
  std::printf("maze (no pattern fit) %zu of %zu nets that cross a gcell edge, %zu gcells with a tenth or more of such edges\n", plan.maze_nets,
              plan.crossing_nets, plan.maze_gcells);
  std::printf("signals %zu unrouted %zu disconnected %zu overflow edges %zu tracks %zu (H %zu V %zu) tiles %dx%d tile %lldx%lld dbu\n", plan.signals,
              plan.unrouted, plan.topology_disconnected, plan.overflow_edges, plan.overflow_tracks, plan.overflow_tracks_h, plan.overflow_tracks_v, plan.cols,
              plan.rows, (long long)plan.tile_width_dbu, (long long)plan.tile_height_dbu);
  return 0;
}
