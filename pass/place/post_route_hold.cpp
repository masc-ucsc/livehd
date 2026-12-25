// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_hold.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>

#include "attrs.hpp"
#include "clock_hold.hpp"
#include "debug_env.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "node_util.hpp"
#include "placement_technology.hpp"
#include "repair_internal.hpp"
#include "routed_rc.hpp"
#include "row_occupancy.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
namespace gu = graph_util;
constexpr double kInf = std::numeric_limits<double>::infinity();

double chain_delay(const std::vector<Delay_cell>& cells, const std::vector<size_t>& chain) {
  double d = 0;
  for (const auto i : chain) {
    d += cells[i].delay_ps;
  }
  return d;
}
// The delay a chain costs setup: its cells' setup delay (their hold delay when none is given).
double chain_setup_delay(const std::vector<Delay_cell>& cells, const std::vector<size_t>& chain) {
  double d = 0;
  for (const auto i : chain) {
    d += cells[i].setup_delay_ps > 0 ? cells[i].setup_delay_ps : cells[i].delay_ps;
  }
  return d;
}
double chain_area(const std::vector<Delay_cell>& cells, const std::vector<size_t>& chain) {
  double a = 0;
  for (const auto i : chain) {
    a += cells[i].area_um2;
  }
  return a;
}
}  // namespace

std::vector<size_t> choose_delay_chain(const std::vector<Delay_cell>& cells, double need_ps, double room_ps, unsigned max_chain) {
  constexpr double eps = 1e-9;
  std::vector<size_t> best_cover, best_fit;
  double cover_area = kInf, fit_delay = -1, fit_area = kInf;
  const auto consider = [&](std::vector<size_t> chain) {
    const double d = chain_delay(cells, chain), a = chain_area(cells, chain);
    if (chain.empty() || chain_setup_delay(cells, chain) > room_ps + eps) {
      return;
    }
    if (d + eps >= need_ps) {
      if (a < cover_area - eps || (std::abs(a - cover_area) <= eps && d < chain_delay(cells, best_cover) - eps)) {
        cover_area = a;
        best_cover = std::move(chain);
      }
    } else if (d > fit_delay + eps || (std::abs(d - fit_delay) <= eps && a < fit_area - eps)) {
      fit_delay = d;
      fit_area = a;
      best_fit = std::move(chain);
    }
  };
  // Chains of one master, and of one master with its last cell of another (finer steps).
  for (size_t i = 0; i < cells.size(); ++i) {
    if (!(cells[i].delay_ps > 0)) {
      continue;
    }
    for (unsigned k = 1; k <= max_chain; ++k) {
      consider(std::vector<size_t>(k, i));
      for (size_t j = 0; j < cells.size() && k > 1; ++j) {
        if (j != i && cells[j].delay_ps > 0) {
          auto chain = std::vector<size_t>(k - 1, i);
          chain.push_back(j);
          consider(std::move(chain));
        }
      }
    }
  }
  return best_cover.empty() ? best_fit : best_cover;
}

std::vector<Hold_fix> plan_post_route_hold(const std::vector<Hold_net>& nets, const std::vector<Hold_end>& ends, const std::vector<Delay_cell>& cells,
                                           const Hold_plan_options& options) {
  std::vector<Hold_fix> fixes;
  std::vector<char> covered(ends.size(), 0), net_used(nets.size(), 0), start_tried(nets.size(), 0);
  const auto need_of = [&](const Hold_end& e) { return options.target_ps - e.hold_ps; };
  const auto room_of = [&](size_t net) {
    double room = kInf;
    for (const auto s : nets[net].sink_setup_ps) {
      room = std::min(room, s);
    }
    return room - options.setup_margin_ps;
  };
  // Shared chains: the start net that serves the most uncovered failing endpoints.
  std::vector<std::vector<size_t>> served(nets.size());
  std::vector<size_t> uncovered(nets.size(), 0);
  for (size_t e = 0; e < ends.size(); ++e) {
    for (const auto s : ends[e].starts) {
      if (s < nets.size()) {
        served[s].push_back(e);
        ++uncovered[s];
      }
    }
  }
  const auto cover = [&](size_t e) {
    if (!covered[e]) {
      covered[e] = 1;
      for (const auto s : ends[e].starts) {
        if (s < nets.size()) {
          --uncovered[s];
        }
      }
    }
  };
  const auto share = [&](size_t min_share) {
    for (;;) {
      size_t best = nets.size();
      for (size_t s = 0; s < nets.size(); ++s) {
        if (!start_tried[s] && !net_used[s] && !nets[s].fixed_wires && uncovered[s] >= min_share && (best == nets.size() || uncovered[s] > uncovered[best])) {
          best = s;
        }
      }
      if (best == nets.size()) {
        break;
      }
      start_tried[best] = 1;
      std::erase_if(served[best], [&](size_t e) { return covered[e]; });
      double need = 0;
      for (const auto e : served[best]) {
        need = std::max(need, need_of(ends[e]));
      }
      const double room = room_of(best);
      auto chain = room > 0 ? choose_delay_chain(cells, need, room, options.max_chain) : std::vector<size_t>{};
      if (chain.empty()) {
        continue;
      }
      Hold_fix fix{best, nets[best].sinks, std::move(chain), 0, need, room, {}, true};
      fix.delay_ps = chain_delay(cells, fix.chain);
      for (const auto e : served[best]) {
        cover(e);
        fix.endpoints.push_back(ends[e].label);
      }
      net_used[best] = 1;
      fixes.push_back(std::move(fix));
    }
  };
  share(std::max(1u, options.min_share));
  // At the endpoint: the uncovered failing sinks of each net behind one chain.
  std::map<size_t, std::vector<size_t>> by_net;
  for (size_t e = 0; e < ends.size(); ++e) {
    if (!covered[e] && ends[e].net < nets.size() && !net_used[ends[e].net] && !nets[ends[e].net].fixed_wires) {
      by_net[ends[e].net].push_back(e);
    }
  }
  // Each endpoint branch can be delayed independently. A sibling with too little
  // setup slack keeps its direct connection to the original driver.
  double min_setup_delay = kInf;
  for (const auto& cell : cells) {
    if (cell.delay_ps > 0) {
      min_setup_delay = std::min(min_setup_delay, cell.setup_delay_ps > 0 ? cell.setup_delay_ps : cell.delay_ps);
    }
  }
  std::vector<Hold_fix> local;
  for (const auto& [net, list] : by_net) {
    double need = 0, room = kInf;
    Hold_fix fix{net, {}, {}, 0, 0, 0, {}, false};
    std::vector<size_t> served_here;
    for (const auto e : list) {
      double setup = ends[e].setup_ps;
      for (size_t k = 0; k < nets[net].sinks.size(); ++k) {
        if (nets[net].sinks[k] == ends[e].label && k < nets[net].sink_setup_ps.size()) {
          setup = std::min(setup, nets[net].sink_setup_ps[k]);
        }
      }
      const double available = setup - options.setup_margin_ps;
      if (available <= 0 || available + 1e-9 < min_setup_delay) {
        continue;
      }
      need = std::max(need, need_of(ends[e]));
      room = std::min(room, available);
      fix.sinks.push_back(ends[e].label);
      fix.endpoints.push_back(ends[e].label);
      served_here.push_back(e);
    }
    if (fix.sinks.empty()) {
      continue;
    }
    fix.chain = choose_delay_chain(cells, need, room, options.max_chain);
    if (fix.chain.empty()) {
      continue;
    }
    fix.need_ps = need;
    fix.room_ps = room;
    fix.delay_ps = chain_delay(cells, fix.chain);
    std::ranges::for_each(served_here, cover);
    local.push_back(std::move(fix));
  }
  // The worst first, so a cell cap keeps the largest deficits.
  const auto worse = [](const Hold_fix& a, const Hold_fix& b) { return a.need_ps > b.need_ps; };
  std::ranges::stable_sort(local, worse);
  fixes.insert(fixes.end(), std::make_move_iterator(local.begin()), std::make_move_iterator(local.end()));
  // The endpoints left have no room at their own pin: their start net can have it, however few of them it serves. Alone:
  // a chain at a start net and one at an endpoint behind it would spend the same setup slack.
  if (options.last_resort) {
    std::vector<Hold_fix> ordinary;
    ordinary.swap(fixes);
    share(1);
    for (auto& f : fixes) {
      f.last_resort = true;
    }
    std::ranges::stable_sort(fixes, worse);
    if (fixes.empty()) {
      fixes.swap(ordinary);
    }
  }
  if (options.max_cells) {
    std::vector<Hold_fix> capped;
    size_t used = 0;
    for (auto& f : fixes) {
      if (used + f.chain.size() > options.max_cells) {
        continue;
      }
      used += f.chain.size();
      capped.push_back(std::move(f));
    }
    fixes = std::move(capped);
  }
  return fixes;
}

namespace {
size_t unrouted_nets(const ph::Floorplan& fp) {
  size_t n = 0;
  for (const auto& net : fp.nets) {
    n += net.connections.size() >= 2 && net.wires.empty() && (net.use.empty() || net.use == "SIGNAL" || net.use == "CLOCK");
  }
  return n;
}
// Findings a route introduces: per (kind, sorted nets), more than the baseline had (as post_route_size counts them).
std::pair<std::string, std::vector<std::string>> finding_key(const Verify_record& f) {
  std::vector<std::string> names;
  std::istringstream in(f.nets);
  for (std::string t; in >> t;) {
    if (t.front() == '(') {
      break;
    }
    names.push_back(t);
  }
  std::sort(names.begin(), names.end());
  std::string key = f.kind;
  for (const auto& n : names) {
    key += ' ' + n;
  }
  return {key, names};
}
struct Applied {  // one inserted cell in the graph, to undo it
  hhds::Node_class cell;
  std::vector<hhds::Node_class> helpers;
  std::vector<detail::Physical_rewire> moved;
};
}  // namespace

size_t hold_failing_pins(const Timing_feedback& timing, double target_ps) {
  size_t n = 0;
  timing.for_each_pin(
      [&](const std::string&, const Timing_feedback::Pin& p) { n += p.hold_slack && !p.clock && *p.hold_slack * timing.time_unit_ps < target_ps; });
  return n;
}

bool hold_deficit_unfixable(double hold_wns_ps, double target_ps, unsigned max_chain, double delay_ps) {
  return delay_ps > 0 && target_ps - hold_wns_ps > double(std::max(1u, max_chain)) * delay_ps;
}

bool hold_round_stalled(double wns_before_ps, double wns_after_ps, size_t failing_before, size_t failing_after, double min_gain_ps, double min_gain_frac) {
  if (!(min_gain_ps > 0) && !(min_gain_frac > 0)) {
    return false;
  }
  const double cut = failing_before > failing_after ? double(failing_before - failing_after) : 0.;
  return wns_after_ps - wns_before_ps < min_gain_ps && cut < min_gain_frac * double(failing_before);
}

Post_route_hold_result post_route_hold(Result& placed, const Options& options, const Evaluate& evaluate, ph::Floorplan routed,
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before, const Post_route_hold_io& io) {
  Post_route_hold_result out;
  out.timing = before;
  // A route that left nets unrouted fails anyway: its hold repair costs router calls and changes nothing that decides the
  // result (synth.dr.hold_on_incomplete=true repairs it).
  if (!io.on_incomplete) {
    if (const auto left = unrouted_nets(routed); left > 0) {
      out.report = std::format(R"({{"stop":"route incomplete","unrouted":{}}})", left);
      out.routed = std::move(routed);
      return out;
    }
  }
  const auto& tech = options.technology().lef;
  const auto cells = detail::inventory(options, tech, &routed);
  // The delay cell: the named master, else the smallest-area single-input buffer the Liberty and the LEF both have.
  const detail::Buffer* buffer = nullptr;
  for (const auto& [name, cell] : cells) {
    if (cell.inputs.size() != 1 || !detail::identity(cell) || !tech.macros.contains(name) || detail::matches_dont_use(name, options)) {
      continue;
    }
    if (io.buffer != "auto" ? name == io.buffer : (!buffer || std::tie(cell.area, cell.name) < std::tie(buffer->area, buffer->name))) {
      buffer = &cell;
    }
  }
  std::string report = "{";
  if (!buffer) {
    out.report = R"({"stop":"no delay cell"})";
    out.routed = std::move(routed);
    return out;
  }
  double cin = 0;
  for (const auto c : buffer->input_capacitance_ff) {
    cin = std::max(cin, c);
  }
  // A chain cell drives the next one and a short wire: its estimated delay (the timer decides after the route). Against setup
  // a chain is charged 1.3 times that.
  const double estimate = buffer->intrinsic_ps + buffer->resistance_ohm * (cin + 0.5) * 1e-3;
  const std::vector<Delay_cell> delay_cells{
      {buffer->name, estimate, buffer->area, 1.3 * estimate}
  };
  pcrs::Clock_driver driver;
  driver.master = buffer->name;
  driver.input = buffer->inputs.front();
  driver.output = buffer->output;
  report += std::format(R"("buffer":"{}","delay_estimate_ps":{:.2f},)", buffer->name, delay_cells.front().delay_ps);

  const auto ps = [](const Timing_feedback& t, double v) { return v * t.time_unit_ps; };
  const auto hold_tns = [&](const Timing_feedback& t) {
    double s = 0;
    t.for_each_pin([&](const std::string&, const Timing_feedback::Pin& p) {
      if (p.hold_slack && !p.clock) {
        s += std::min(0., ps(t, *p.hold_slack));
      }
    });
    return s;
  };
  const auto hold_fails = [&](const Timing_feedback& t, double below) {
    size_t n = 0;
    t.for_each_pin([&](const std::string&, const Timing_feedback::Pin& p) { n += p.hold_slack && !p.clock && ps(t, *p.hold_slack) < below; });
    return n;
  };
  std::unordered_map<std::string, hhds::Node_class> nodes;
  for (auto n : placed.graph->body().nodes()) {
    if (!n.get_name().empty()) {
      nodes.emplace(std::string(n.get_name()), n);
    }
  }
  unsigned padding = options.terminal_legalize_options.padding_sites;
  int64_t halo_x = 0, halo_y = 0;
  // synth.dr.hold_skip_unfixable: a deficit beyond the longest chain is a clock-latency problem; decided on the routed
  // timing, before any re-timing.
  if (io.skip_unfixable && before.hold_wns && hold_deficit_unfixable(ps(before, *before.hold_wns), io.plan.target_ps, io.plan.max_chain, estimate)) {
    out.report = std::format(R"({{"stop":"unfixable","hold_wns_ps":{:.2f},"target_ps":{:g},"max_chain_ps":{:.2f}}})", ps(before, *before.hold_wns),
                             io.plan.target_ps, double(std::max(1u, io.plan.max_chain)) * estimate);
    out.routed = std::move(routed);
    return out;
  }
  // Timed again here: the start nets come from the engine state of the last evaluation, which must be this one.
  Timing_feedback score = io.starts ? evaluate(placed) : before;
  // synth.dr.hold_keep_wns: a delayed pin keeps at least the design's setup WNS of before the repair (the clock period
  // the design reaches does not change), and never less than the margin.
  auto plan = io.plan;
  if (io.keep_wns && score.wns) {
    plan.setup_margin_ps = std::max(plan.setup_margin_ps, ps(score, *score.wns));
  }
  // synth.dr.hold_max_area_frac: the delay cells may add at most this share of the placed standard-cell area.
  double cell_area_um2 = 0;
  for (const auto& c : routed.components) {
    if (const auto m = tech.macros.find(c.macro.str()); m != tech.macros.end() && m->second.klass.starts_with("CORE")) {
      cell_area_um2 += m->second.width * m->second.height;
    }
  }
  const double area_budget = io.max_area_frac > 0 ? io.max_area_frac * cell_area_um2 : kInf;
  report += std::format(R"("setup_floor_ps":{:.2f},"cell_area_um2":{:.1f},"area_budget_um2":{:.1f},"rounds":[)", plan.setup_margin_ps, cell_area_um2,
                        std::isfinite(area_budget) ? area_budget : -1.);
  size_t added_cells = 0;
  double added_area = 0;
  bool first_round = true;
  std::set<std::string> blocked;  // nets of the fixes that cost setup or were rejected: not planned on again
  std::set<std::string> shared_delay_endpoints;
  // After rollback the timer still describes the rejected graph. Keep the original fixes
  // whose delayed pins met the setup floor, using net indices from the restored frame.
  std::vector<Hold_fix> retry_fixes;
  unsigned retries_left = io.rounds;  // at most io.rounds timed batches more, in all
  size_t entries = 0;                 // objects in the report's rounds array
  // min_share leaves an endpoint alone that has no setup room at its own pin and shares its start net with no other. When
  // the ordinary rounds end, up to io.rounds more serve those endpoints at their start nets, and then what that leaves.
  // They only add to the ordinary result: no hold figure gets worse, and setup keeps the floor it had when they started.
  unsigned round_limit = io.rounds;
  bool last_resort_used = false;
  double last_resort_wns = kInf;  // ps, the setup WNS when they started
  const auto last_resort = [&](unsigned next_round) {
    if (plan.last_resort || plan.min_share <= 1 || io.rounds == 0) {
      return false;
    }
    plan.last_resort = true;
    last_resort_wns = ps(score, score.wns.value_or(0));
    retry_fixes.clear();
    round_limit = next_round + io.rounds;
    return true;
  };
  bool timer_stale = false;  // the timer describes a rejected graph
  for (unsigned round = 0; round < round_limit; ++round) {
    if (timer_stale && io.starts && retry_fixes.empty()) {
      static_cast<void>(evaluate(placed));  // the start nets come from the timer; score is the accepted timing
      timer_stale = false;
    }
    // --- the failing endpoints on the current routed RC, and the physical net of every pin
    const ph::Route_components components_before(routed);
    std::map<std::string, std::string> terminal_dir;
    for (const auto& t : routed.terminals) {
      terminal_dir.emplace(t.name, t.direction);
    }
    const auto is_driver = [&](const ph::Route_components& components, const ph::Connection& c) {
      if (c.instance == "PIN") {
        const auto it = terminal_dir.find(c.pin.str());
        return it != terminal_dir.end() && it->second == "INPUT";
      }
      const auto comp = components.find(c.instance.str());
      if (comp == components.end()) {
        return false;
      }
      const auto m = tech.macros.find(comp->second->macro.str());
      if (m == tech.macros.end()) {
        return false;
      }
      const auto p = m->second.pins.find(c.pin);
      return p != m->second.pins.end() && p->second.direction == "OUTPUT";
    };
    std::unordered_map<std::string, size_t> sink_net, driver_net;  // label -> floorplan net
    std::set<std::string> kept_metal;
    for (size_t i = 0; i < routed.nets.size(); ++i) {
      const auto& net = routed.nets[i];
      if (net.use == "CLOCK" || net.use == "POWER" || net.use == "GROUND" || net.connections.size() < 2) {
        continue;
      }
      size_t loads = 0;
      for (const auto& c : net.connections) {
        const bool drives_net = is_driver(components_before, c);
        (drives_net ? driver_net : sink_net).emplace(ph::connection_label(c), i);
        loads += !drives_net;
      }
      if (io.protect_fanout && loads >= io.protect_fanout && !net.wires.empty()) {
        kept_metal.insert(net.name.str());
      }
    }
    std::vector<std::string> failing;
    score.for_each_pin([&](const std::string& label, const Timing_feedback::Pin& p) {
      if (p.hold_slack && !p.clock && ps(score, *p.hold_slack) < plan.target_ps && sink_net.contains(label)) {
        failing.push_back(label);
      }
    });
    report += std::format(R"({}{{"round":{},"failing":{},"hold_wns_ps":{:.2f},"hold_tns_ps":{:.1f},"setup_wns_ps":{:.2f})", entries++ ? "," : "", round,
                          failing.size(), ps(score, score.hold_wns.value_or(0)), hold_tns(score), ps(score, score.wns.value_or(0)));
    if (plan.last_resort) {
      report += R"(,"last_resort":true)";
    }
    if (io.protect_fanout) {
      report += std::format(R"(,"protected_broadcasts":{})", kept_metal.size());
    }
    if (failing.empty()) {
      report += R"(,"stop":"hold met"})";
      break;
    }
    // --- planner view: endpoint nets and start nets, every sink with its setup slack
    std::vector<Hold_net> pnets;
    std::vector<size_t> frame_net;
    std::unordered_map<size_t, size_t> pnet_of;  // floorplan net -> planner net
    const auto view = [&](size_t fp_net) {
      if (const auto it = pnet_of.find(fp_net); it != pnet_of.end()) {
        return it->second;
      }
      Hold_net hn{routed.nets[fp_net].name.str(), {}, {}};
      hn.fixed_wires = kept_metal.contains(hn.name);
      for (const auto& c : routed.nets[fp_net].connections) {
        if (is_driver(components_before, c)) {
          continue;
        }
        const auto label = ph::connection_label(c);
        const auto* p = score.find_label(label);
        hn.sinks.push_back(label);
        hn.sink_setup_ps.push_back(p && p->slack ? ps(score, *p->slack) : kInf);
      }
      pnet_of.emplace(fp_net, pnets.size());
      frame_net.push_back(fp_net);
      pnets.push_back(std::move(hn));
      return pnets.size() - 1;
    };
    std::vector<Hold_end> ends;
    std::vector<Hold_fix> fixes;
    const bool retrying = !retry_fixes.empty();
    if (retrying) {
      fixes.swap(retry_fixes);
      for (auto& fix : fixes) {
        fix.net = view(fix.net);
      }
    } else {
      const auto starts = io.starts ? io.starts(failing) : std::vector<std::vector<std::string>>{};
      for (size_t i = 0; i < failing.size(); ++i) {
        const auto* p = score.find_label(failing[i]);
        if (blocked.contains(routed.nets[sink_net.at(failing[i])].name.str())) {
          continue;
        }
        Hold_end e{failing[i], view(sink_net.at(failing[i])), ps(score, *p->hold_slack), p->slack ? ps(score, *p->slack) : kInf, {}};
        if (i < starts.size() && !shared_delay_endpoints.contains(e.label)) {
          for (const auto& s : starts[i]) {
            if (const auto d = driver_net.find(s); d != driver_net.end() && !blocked.contains(routed.nets[d->second].name.str())) {
              e.starts.push_back(view(d->second));
            }
          }
        }
        ends.push_back(std::move(e));
      }
      if (std::isfinite(area_budget)) {
        const auto left = static_cast<size_t>(std::max(0., (area_budget - added_area) / std::max(1e-9, delay_cells.front().area_um2)));
        plan.max_cells = plan.max_cells ? std::min(plan.max_cells, left) : left;
        if (left == 0) {
          report += R"(,"stop":"area budget"})";
          break;
        }
      }
      fixes = plan_post_route_hold(pnets, ends, delay_cells, plan);
      if (plan.last_resort && !last_resort_used) {
        last_resort_used = std::ranges::any_of(fixes, &Hold_fix::last_resort);
        if (!last_resort_used) {
          fixes.clear();  // nothing the ordinary rounds did not have; after a last resort the worst paths are others
        }
      }
    }
    if (debug::env<"LHD_HOLD_DUMP">()) {  // the planner's view and choice, per round (debugging)
      std::filesystem::create_directories(io.dir);
      std::ofstream d(io.dir + std::format("/post_hold_plan_{}.tsv", round));
      for (const auto& e : ends) {
        d << "end\t" << e.label << '\t' << pnets[e.net].name << '\t' << e.hold_ps << '\t' << e.setup_ps;
        for (const auto st : e.starts) {
          d << '\t' << pnets[st].name;
        }
        d << '\n';
      }
      for (const auto& n : pnets) {
        double room = kInf;
        for (const auto v : n.sink_setup_ps) {
          room = std::min(room, v);
        }
        d << "net\t" << n.name << '\t' << n.sinks.size() << '\t' << room << '\n';
      }
      for (const auto& f : fixes) {
        d << "fix\t" << pnets[f.net].name << '\t' << f.shared << '\t' << f.sinks.size() << '\t' << f.endpoints.size() << '\t' << f.chain.size() << '\t'
          << f.need_ps << '\t' << f.room_ps << '\n';
      }
    }
    // --- resolve each fix in the graph: single-bit sinks with one driver
    std::vector<std::vector<detail::Physical_sink>> fix_sinks(fixes.size());
    std::vector<std::string> fix_source(fixes.size());
    for (size_t f = 0; f < fixes.size(); ++f) {
      bool ok = true;
      for (const auto& label : fixes[f].sinks) {
        try {
          const auto s = detail::physical_pin(*placed.graph, label, nodes, false);
          ok = ok && (s.width == 1 || s.indexed) && !s.pin.get_driver_pin().is_invalid();
          fix_sinks[f].push_back(s);
        } catch (const std::exception&) {
          ok = false;
        }
      }
      const auto& net = routed.nets[frame_net[fixes[f].net]];
      for (const auto& c : net.connections) {
        if (is_driver(components_before, c)) {
          fix_source[f] = ph::connection_label(c);
        }
      }
      if (!ok || fix_source[f].empty()) {
        fix_sinks[f].clear();
      }
    }
    size_t planned_cells = 0, shared = 0;
    for (size_t f = 0; f < fixes.size(); ++f) {
      if (!fix_sinks[f].empty()) {
        planned_cells += fixes[f].chain.size();
        shared += fixes[f].shared;
      }
    }
    report += std::format(R"(,"fixes":{},"shared":{},"cells":{})", fixes.size(), shared, planned_cells);
    if (planned_cells == 0) {
      report += R"(,"stop":"no fix with setup room"})";
      if (last_resort(round + 1)) {
        continue;
      }
      break;
    }
    if (first_round && !routed.rows.empty()) {
      std::tie(halo_x, halo_y) = placement_cell_halo(options, tech.sites.at(routed.rows.front().site), routed.dbu);
      first_round = false;
    }
    // --- build and route a candidate; fixes blamed by a new finding are dropped and the batch routed once more
    std::vector<char> active(fixes.size(), 0);
    for (size_t f = 0; f < fixes.size(); ++f) {
      active[f] = !fix_sinks[f].empty();
    }
    const auto block_batch = [&] {  // a rejected batch is not planned again after the last resort
      for (const auto& fix : fixes) {
        blocked.insert(pnets[fix.net].name);
      }
    };
    std::vector<std::vector<Hold_delay>> edits;
    std::vector<std::set<std::string>> fix_nets;
    std::set<std::string> only;
    ph::Floorplan result;
    std::vector<Verify_record> fresh;
    size_t route_calls = 0;
    const auto base_count = [&] {
      std::map<std::string, int64_t> m;
      for (const auto& f : baseline) {
        ++m[finding_key(f).first];
      }
      return m;
    }();
    // The clock and the setup-critical nets (driver slack within 30 ps of the floor) keep their metal: no new cell goes under
    // their wires on the two lowest routing layers (its pins could not be reached there without moving them), and they are
    // never routed again for a new cell. A reroute of a critical net is a detour on the worst path.
    std::set<std::string> fix_net_names;
    for (const auto& f : fixes) {
      fix_net_names.insert(pnets[f.net].name);
    }
    for (const auto& net : routed.nets) {
      if (net.use == "CLOCK" && !net.wires.empty()) {
        kept_metal.insert(net.name.str());
      }
    }
    for (const auto& [label, idx] : driver_net) {
      const auto* p = score.find_label(label);
      if (p && p->slack && ps(score, *p->slack) < plan.setup_margin_ps + 30 && !fix_net_names.contains(routed.nets[idx].name.str())) {
        kept_metal.insert(routed.nets[idx].name.str());
      }
    }
    std::vector<ph::Rect> clock_keepout;
    {
      std::set<std::string> low;
      // The cell-pin metal and the one above it (a LEF can list a backside stack below them).
      const auto pin = ph::routing_stack_base(tech);
      for (size_t i = pin; i < std::min(pin + 2, tech.routing_layers.size()); ++i) {
        low.insert(tech.routing_layers[i]);
      }
      for (const auto& net : routed.nets) {
        if (!kept_metal.contains(net.name.str()) || net.wires.empty()) {
          continue;
        }
        try {
          ph::visit_route_geometry(tech, routed, net, [&](const ph::Shape& sh) {
            if (low.contains(sh.layer)) {
              clock_keepout.push_back(sh.rect);
            }
          });
        } catch (const std::exception&) {
        }
      }
    }
    const auto unrouted_before = unrouted_nets(routed);
    size_t unrouted_after = unrouted_before;
    bool routed_ok = false;
    while (!routed_ok && route_calls < io.route_attempts) {
      auto cand = routed;
      edits.assign(fixes.size(), {});
      fix_nets.assign(fixes.size(), {});
      only.clear();
      auto rows = unoccupied_rows(tech, cand, padding, halo_x, halo_y);
      for (const auto& r : clock_keepout) {
        reserve_gaps(rows, r);
      }
      Hold_fp_index cand_index(cand);  // every chain of this candidate goes into cand: its lookups are built once
      bool rebuild = false;
      for (size_t f = 0; f < fixes.size() && !rebuild; ++f) {
        if (!active[f]) {
          continue;
        }
        const auto idx = frame_net[fixes[f].net];
        cand.nets[idx].wires.clear();
        Hold_batch_target target;
        target.net = idx;
        for (const auto& c : cand.nets[idx].connections) {
          if (std::ranges::find(fixes[f].sinks, ph::connection_label(c)) != fixes[f].sinks.end()) {
            target.sinks.push_back(c);
          }
        }
        target.chain.assign(fixes[f].chain.size(), &driver);
        edits[f] = insert_hold_chain(cand, tech, target, rows, padding, &cand_index);
        if (edits[f].size() != fixes[f].chain.size()) {
          active[f] = 0;  // a chain cut short (no free site): built again without it
          rebuild = true;
          continue;
        }
        fix_nets[f].insert(cand.nets[idx].name.str());
        for (const auto& e : edits[f]) {
          fix_nets[f].insert(e.new_net);
        }
      }
      if (std::ranges::none_of(active, [](char a) { return a != 0; })) {
        break;
      }
      if (rebuild) {
        continue;  // each rebuild drops one fix, so this ends
      }
      // Nets with metal over a new cell (its footprint, one pitch around it) on the layers of its pins and obstructions
      // and the routing layer above them (where its pins are reached) are routed again with the fixes.
      std::map<std::string, double> margin;
      std::vector<std::pair<std::string, ph::Rect>> zone;
      std::vector<size_t> zone_fix;
      for (size_t f = 0; f < fixes.size(); ++f) {
        for (const auto& e : edits[f]) {
          const auto& m = tech.macros.at(e.cell.macro.str());
          std::set<std::string> layers;
          const auto add_layer = [&](const std::string& layer) {
            const auto it = std::ranges::find(tech.routing_layers, layer);
            if (it == tech.routing_layers.end()) {
              return;
            }
            layers.insert(layer);
            if (std::next(it) != tech.routing_layers.end()) {
              layers.insert(*std::next(it));
            }
          };
          for (const auto& [pn, pin] : m.pins) {
            for (const auto& sh : pin.shapes) {
              add_layer(sh.layer);
            }
          }
          for (const auto& sh : m.obstructions) {
            add_layer(sh.layer);
          }
          const ph::Rect box{double(e.cell.place.x), double(e.cell.place.y), e.cell.place.x + m.width * cand.dbu, e.cell.place.y + m.height * cand.dbu};
          for (const auto& layer : layers) {
            zone.emplace_back(layer, box);
            zone_fix.push_back(f);
            if (!margin.contains(layer)) {
              const auto& ly = tech.layers.at(layer);
              margin[layer] = std::max({ly.pitch_x, ly.pitch_y, 2 * ly.width}) * cand.dbu;
            }
          }
        }
      }
      // The zone by layer, its rectangles grown by the layer's margin and sorted by their left edge: a shape is tested
      // only against the rectangles whose left edge lies within the widest one of its own left edge (the same overlap
      // test on the same rectangles as a scan of the whole zone; the hits are a set).
      struct Zone_rect {
        ph::Rect rect;
        size_t fix;
      };
      struct Zone_layer {
        std::vector<Zone_rect> rects;
        double widest = 0;
      };
      std::unordered_map<std::string, Zone_layer> zone_layers;
      for (size_t z = 0; z < zone.size(); ++z) {
        const auto mg = margin.at(zone[z].first);
        const auto& r = zone[z].second;
        auto& zl = zone_layers[zone[z].first];
        zl.rects.push_back({
            ph::Rect{r.xl - mg, r.yl - mg, r.xh + mg, r.yh + mg},
            zone_fix[z]
        });
        zl.widest = std::max(zl.widest, zl.rects.back().rect.xh - zl.rects.back().rect.xl);
      }
      for (auto& [layer, zl] : zone_layers) {
        std::ranges::stable_sort(zl.rects, {}, [](const Zone_rect& z) { return z.rect.xl; });
      }
      for (auto& net : cand.nets) {
        // the clock and the critical nets keep their metal (a new cell over it that cannot reach its pins is a router
        // finding: the fix goes back)
        if (net.wires.empty() || net.use == "POWER" || net.use == "GROUND" || kept_metal.contains(net.name.str())) {
          continue;
        }
        std::set<size_t> hit;
        try {
          ph::visit_route_geometry(tech, cand, net, [&](const ph::Shape& s) {
            const auto zl = zone_layers.find(s.layer);
            if (zl == zone_layers.end()) {
              return;
            }
            const auto& rects = zl->second.rects;
            // every rectangle with xl in [s.xl - widest - 1, s.xh + 1] (a superset of those that can overlap the shape)
            auto it = std::ranges::lower_bound(rects, s.rect.xl - zl->second.widest - 1, {}, [](const Zone_rect& z) { return z.rect.xl; });
            for (; it != rects.end() && it->rect.xl <= s.rect.xh + 1; ++it) {
              if (it->rect.overlaps(s.rect)) {
                hit.insert(it->fix);
              }
            }
          });
        } catch (const std::exception&) {
        }
        if (!hit.empty()) {
          net.wires.clear();
          for (const auto f : hit) {
            fix_nets[f].insert(net.name.str());
          }
        }
      }
      for (size_t f = 0; f < fixes.size(); ++f) {
        if (active[f]) {
          only.insert(fix_nets[f].begin(), fix_nets[f].end());
        }
      }
      std::filesystem::create_directories(io.dir);
      const auto list = io.dir + std::format("/post_hold_{}.nets", round);
      const auto def = io.dir + std::format("/post_hold_{}.def", round);
      {
        std::ofstream lf(list);
        for (const auto& n : only) {
          lf << n << '\n';
        }
      }
      Route_check check;
      try {
        check = io.route(std::move(cand), list, def);
        ++route_calls;
        result = check.take_floorplan(def);
      } catch (const std::exception& e) {
        report += std::format(R"(,"stop":"route: {}"}})", e.what());
        if (out.changed) {
          ph::write_def(routed, out.routed_def);
          placed.graph->get_input_node().attr(attrs::placement_rc).set(ph::serialize_parasitics(*placed.parasitics));
        }
        out.report = report + "]}";
        out.timing = std::move(score);
        out.routed = std::move(routed);
        return out;
      }
      if (!debug::env<"LHD_HOLD_DUMP">()) {
        std::error_code ec;
        std::filesystem::remove(def, ec);
      }
      fresh.clear();
      std::map<std::string, int64_t> seen;
      for (const auto& f : check.findings) {
        const auto k = finding_key(f).first;
        if (++seen[k] > (base_count.contains(k) ? base_count.at(k) : 0)) {
          fresh.push_back(f);
        }
      }
      unrouted_after = unrouted_nets(result);
      if (fresh.empty() && unrouted_after <= unrouted_before) {
        routed_ok = true;
        break;
      }
      // blame: the fixes owning a net a new finding names (an unrouted net is a "no-wires" finding)
      std::set<size_t> bad;
      for (const auto& f : fresh) {
        for (const auto& n : finding_key(f).second) {
          for (size_t k = 0; k < fixes.size(); ++k) {
            if (active[k] && fix_nets[k].contains(n)) {
              bad.insert(k);
            }
          }
        }
      }
      if (bad.empty() || bad.size() >= static_cast<size_t>(std::ranges::count(active, 1))) {
        break;
      }
      for (const auto k : bad) {
        active[k] = 0;
      }
    }
    const auto kept_fixes = static_cast<size_t>(std::ranges::count(active, 1));
    report += std::format(R"(,"route_calls":{},"kept_fixes":{},"new_findings":{},"unrouted_before":{},"unrouted_after":{})", route_calls, kept_fixes,
                          fresh.size(), unrouted_before, unrouted_after);
    if (!routed_ok || kept_fixes == 0) {
      report += R"(,"findings":[)";
      for (size_t i = 0; i < std::min<size_t>(fresh.size(), 8); ++i) {
        std::string nets_text;
        for (const char ch : fresh[i].nets) {
          nets_text += ch == '"' || ch == '\\' ? ' ' : ch;
        }
        report += std::format(R"({}{{"kind":"{}","nets":"{}","box":[{},{},{},{}]}})", i ? "," : "", fresh[i].kind, nets_text, fresh[i].xl, fresh[i].yl,
                              fresh[i].xh, fresh[i].yh);
      }
      report += R"(],"kept":false,"stop":"route"})";
      if (last_resort(round + 1)) {
        block_batch();
        continue;
      }
      break;
    }
    // --- the netlist: each chain cell between the sinks and their driver
    std::vector<Applied> applied;
    size_t round_cells = 0;
    double round_area = 0;
    for (size_t f = 0; f < fixes.size(); ++f) {
      if (!active[f]) {
        continue;
      }
      hhds::Pin_class root;
      std::vector<hhds::Node_class> helpers;
      {
        const auto source = detail::physical_pin(*placed.graph, fix_source[f], nodes, true);
        root = source.pin;
        if (source.width > 1) {
          auto mask = gu::create_get_mask(*placed.graph, root, static_cast<int>(source.bit));
          helpers.push_back(mask);
          root = mask.get_driver_pin(0);
          gu::set_bits(root, 1);
        }
      }
      std::optional<hhds::Node_class> owner;  // the first moved sink's cell: its color goes to the chain
      if (const auto colon = fixes[f].sinks.front().rfind(':'); colon != std::string::npos) {
        if (const auto it = nodes.find(fixes[f].sinks.front().substr(0, colon)); it != nodes.end()) {
          owner = it->second;
        }
      }
      for (size_t k = 0; k < edits[f].size(); ++k) {
        const auto& e = edits[f][k];
        auto cell = gu::create_typed_node(*placed.graph, Ntype_op::Sub);
        cell.set_subnode(detail::buffer_io(*placed.graph, *buffer));
        cell.set_name(e.cell.name.str());
        if (owner) {
          cell.attr(attrs::color).set(gu::node_color_of(*owner));
        }
        cell.attr(attrs::place).set(e.cell.place);
        cell.create_sink_pin(buffer->inputs.front()).connect_driver(root);
        auto out_pin = cell.create_driver_pin(buffer->output);
        gu::set_bits(out_pin, 1);
        Applied a{cell, k == 0 ? helpers : std::vector<hhds::Node_class>{}, {}};
        if (k + 1 == edits[f].size()) {
          for (const auto& s : fix_sinks[f]) {
            a.moved.push_back(detail::connect_bit(*placed.graph, s, out_pin));
          }
        }
        root = out_pin;
        nodes.emplace(e.cell.name.str(), cell);
        for (const auto& pin_name : {buffer->inputs.front(), buffer->output}) {
          const auto [x, y] = placement_pin_offset(tech.macros.at(buffer->name), pin_name, e.cell.place.orientation, routed.dbu);
          placed.pin_locations[ph::connection_label(e.cell.name.str(), pin_name)]
              = std::pair<double, double>{double(e.cell.place.x) + x, double(e.cell.place.y) + y};
        }
        applied.push_back(std::move(a));
        ++round_cells;
        round_area += e.area_um2;
      }
    }
    // --- RC of the nets routed again (and of the new ones) from their wires
    auto saved_rc = placed.parasitics;
    auto rc = std::make_shared<ph::Parasitics>(*placed.parasitics);
    std::string extract_error;
    size_t star_nets = 0;
    if (io.extract_rcx) {
      // The extractor matches DEF nets by driver. Register the new outputs
      // only on the trial copy. A missing wire cannot inherit an old tree.
      for (const auto& edit : applied) {
        rc->nets.emplace_back().driver = ph::connection_label(std::string(edit.cell.get_name()), buffer->output);
      }
      io.extract_rcx(result, *rc);
      if (rc->approximate) {
        extract_error = "incomplete trial RCX";
      }
      report += std::format(R"(,"trial_rc":"{}")", rc->identity);
    } else {
      std::unordered_map<std::string, size_t> net_of_driver;
      for (size_t i = 0; i < rc->nets.size(); ++i) {
        net_of_driver.emplace(rc->nets[i].driver.str(), i);
      }
      double r_um = 0, c_um = 0;  // mean characterized layer RC, ohm/um and fF/um
      {
        size_t n = 0;
        for (const auto& [layer, lrc] : io.model.layers) {
          if (lrc.r > 0 && lrc.c > 0) {
            r_um += lrc.r;
            c_um += lrc.c;
            ++n;
          }
        }
        if (n) {
          r_um /= double(n);
          c_um /= double(n);
        }
      }
      const ph::Route_components components_after(result);
      const auto star_estimate = [&](const ph::Net& net, const std::string& drv) {
        ph::Rc_net star;
        const auto where = [&](const ph::Connection& c) -> std::optional<std::pair<double, double>> {
          if (c.instance == "PIN") {
            const auto t = std::ranges::find(result.terminals, c.pin.view(), &ph::Terminal::name);
            return t == result.terminals.end() ? std::nullopt
                                               : std::optional<std::pair<double, double>>{
                                                     {double(t->x), double(t->y)}
            };
          }
          const auto it = components_after.find(c.instance.str());
          if (it == components_after.end() || !tech.macros.contains(it->second->macro.str())) {
            return std::nullopt;
          }
          const auto* comp = it->second;
          const auto [dx, dy] = placement_pin_offset(tech.macros.at(comp->macro.str()), c.pin.str(), comp->place.orientation, result.dbu);
          return std::pair<double, double>{double(comp->place.x) + dx, double(comp->place.y) + dy};
        };
        std::optional<std::pair<double, double>> root;
        for (const auto& c : net.connections) {
          if (ph::connection_label(c) == drv) {
            root = where(c);
          }
        }
        if (!root) {
          return star;
        }
        star.driver = Pin_label(drv);
        star.nodes.push_back({Pin_label(drv), 0});
        for (const auto& c : net.connections) {
          const auto label = ph::connection_label(c);
          if (label == drv) {
            continue;
          }
          const auto at = where(c);
          const double um = at ? (std::abs(at->first - root->first) + std::abs(at->second - root->second)) / double(result.dbu) : 0;
          star.nodes.front().capacitance_ff += .5 * um * c_um;
          star.nodes.push_back({Pin_label(label), .5 * um * c_um});
          star.edges.push_back({0, static_cast<unsigned>(star.nodes.size() - 1), std::max(1e-3, um * r_um)});
          star.wire_length_um += um;
        }
        return star;
      };
      {
        // synth.route.timing_coupling: the re-extracted nets see the occupancy of the routed result, as the route's own
        // extraction did
        std::optional<Route_tracks> tracks;
        if (!io.model.coupling_ff_um.empty()) {
          tracks = route_tracks(tech, result);
        }
        for (const auto& net : result.nets) {
          if (!only.contains(net.name.str()) || net.wires.empty()) {
            continue;
          }
          std::string drv;
          for (const auto& c : net.connections) {
            if (is_driver(components_after, c)) {
              drv = ph::connection_label(c);
            }
          }
          if (drv.empty()) {
            continue;
          }
          ph::Rc_net rc_net;
          try {
            const auto pins = derive_route_pins(tech, result, net, &components_after);
            rc_net = routed_rc(tech, result, net, drv, pins, io.model, &components_after, nullptr, tracks ? &*tracks : nullptr);
            ph::validate_rc_tree(rc_net);
          } catch (const std::exception& e) {
            // As the route's own extraction does, a net the routed RC cannot read is timed on an estimate: a star from the
            // driver over the pins' Manhattan distances, with the mean layer RC of the platform file.
            ++star_nets;
            rc_net = star_estimate(net, drv);
          }
          if (rc_net.nodes.empty()) {
            extract_error = net.name.str() + ": no RC";
            break;
          }
          if (const auto it = net_of_driver.find(drv); it != net_of_driver.end()) {
            rc->nets[it->second] = std::move(rc_net);
          } else {
            net_of_driver.emplace(drv, rc->nets.size());
            rc->nets.push_back(std::move(rc_net));
          }
        }
      }
    }
    placed.parasitics = rc;
    Timing_feedback after;
    if (extract_error.empty()) {
      after = evaluate(placed);
    }
    constexpr double eps = 1e-3;  // ps
    const double wns_before = ps(score, score.wns.value_or(0)), wns_after = ps(after, after.wns.value_or(0));
    // A reroute of the neighbours moves setup by a fraction of a ps; more than io.setup_tolerance_ps is a loss.
    const double floor = std::min(plan.last_resort ? last_resort_wns : wns_before, plan.setup_margin_ps) - io.setup_tolerance_ps;
    const double h_before = hold_tns(score), h_after = extract_error.empty() ? hold_tns(after) : 0;
    const double hold_gain = extract_error.empty() && after.hold_wns ? ps(after, *after.hold_wns) - ps(score, score.hold_wns.value_or(0)) : -kInf;
    const bool hold_up
        = std::isfinite(hold_gain) && (hold_gain > eps || h_after > h_before + eps) && (!plan.last_resort || (hold_gain >= -eps && h_after >= h_before - eps));
    const bool setup_ok = extract_error.empty() && (!score.wns || (after.wns && wns_after >= floor));
    const bool keep = hold_up && setup_ok;
    report += std::format(R"(,"added_cells":{},"added_area_um2":{:.3f},"star_rc_nets":{})", round_cells, round_area, star_nets);
    if (extract_error.empty()) {
      report += std::format(R"(,"hold_wns_after_ps":{:.2f},"hold_tns_after_ps":{:.1f},"setup_wns_after_ps":{:.2f},"failing_after":{})",
                            ps(after, after.hold_wns.value_or(0)), h_after, wns_after, hold_fails(after, plan.target_ps));
    } else {
      report += std::format(R"(,"extract_error":"{}")", extract_error);
    }
    report += std::format(R"(,"kept":{}}})", keep);
    timer_stale = !keep;
    if (!keep) {
      for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
        detail::undo_bit_connections(it->moved);
        const auto cell_name = std::string(it->cell.get_name());
        for (const auto& pin : {buffer->inputs.front(), buffer->output}) {
          placed.pin_locations.erase(ph::connection_label(cell_name, pin));
        }
        nodes.erase(cell_name);
        it->cell.del_node();
        for (auto& h : it->helpers) {
          h.del_node();
        }
      }
      placed.parasitics = saved_rc;
      // Removing one set of fixes can expose a different limiting path. Each retry must
      // remove at least one active fix and spend one of the run's remaining retry slots.
      if (hold_up && !setup_ok && after.wns && retries_left > 0) {
        size_t culprits = 0;
        for (size_t f = 0; f < fixes.size(); ++f) {
          if (!active[f]) {
            continue;
          }
          const bool lost = std::ranges::any_of(fixes[f].sinks, [&](const std::string& label) {
            const auto* p = after.find_label(label);
            return p && p->slack && ps(after, *p->slack) < floor;
          });
          if (lost) {
            blocked.insert(pnets[fixes[f].net].name);
            ++culprits;
          } else {
            retry_fixes.push_back(fixes[f]);
            retry_fixes.back().net = frame_net[fixes[f].net];
          }
        }
        if (culprits && !retry_fixes.empty()) {
          report += std::format(R"(,{{"retry_without":{}}})", culprits);
          --retries_left;
          --round;
          continue;
        }
      }
      if (last_resort(round + 1)) {
        block_batch();
        continue;
      }
      break;
    }
    // --- accepted: the routed frame, the placement frame and the totals follow
    for (size_t f = 0; f < fixes.size(); ++f) {
      if (!active[f]) {
        continue;
      }
      if (io.capture_after_shared && fixes[f].shared) {
        shared_delay_endpoints.insert(fixes[f].endpoints.begin(), fixes[f].endpoints.end());
      }
      for (const auto& e : edits[f]) {
        auto edit = e;
        const auto it = std::ranges::find(placed.floorplan.nets, Name(edit.source_net), &ph::Net::name);
        if (it == placed.floorplan.nets.end()) {
          continue;
        }
        edit.net_index = static_cast<size_t>(it - placed.floorplan.nets.begin());
        try {
          insert_hold_delay(placed.floorplan, edit);
        } catch (const std::exception&) {
        }
      }
    }
    const bool stalled = hold_round_stalled(ps(score, score.hold_wns.value_or(0)), ps(after, after.hold_wns.value_or(0)), hold_fails(score, plan.target_ps),
                                            hold_fails(after, plan.target_ps), io.min_gain_ps, io.min_gain_frac);
    routed = std::move(result);
    score = std::move(after);
    added_cells += round_cells;
    added_area += round_area;
    out.changed = true;
    out.routed_def = io.dir + "/post_hold_kept.def";
    if (stalled && round + 1 < round_limit) {
      report += R"(,{"stop":"min gain"})";
      break;
    }
    if (!stalled && round + 1 == round_limit) {
      last_resort(round + 1);
    }
  }
  if (out.changed) {
    ph::write_def(routed, out.routed_def);
    placed.graph->get_input_node().attr(attrs::placement_rc).set(ph::serialize_parasitics(*placed.parasitics));
  }
  report += std::format(R"(],"added_cells":{},"added_area_um2":{:.3f},"hold_wns_ps":{:.2f},"hold_tns_ps":{:.1f},"setup_wns_ps":{:.2f}}})", added_cells,
                        added_area, ps(score, score.hold_wns.value_or(0)), hold_tns(score), ps(score, score.wns.value_or(0)));
  out.report = report;
  out.routed = std::move(routed);
  out.timing = std::move(score);
  return out;
}
}  // namespace livehd::placement
