// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_hold.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "attrs.hpp"
#include "core/json_util.hpp"
#include "debug_env.hpp"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "node_util.hpp"
#include "placement_technology.hpp"
#include "power_grid.hpp"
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
                                           const Hold_plan_options& options, const std::function<std::vector<size_t>(size_t)>& behind) {
  std::vector<Hold_fix> fixes;
  std::vector<char> covered(ends.size(), 0), net_used(nets.size(), 0);
  const auto need_of = [&](const Hold_end& e) { return options.target_ps - e.hold_ps; };
  const auto closed = [&](const std::vector<size_t>& group, double delay) {
    return std::ranges::count_if(group, [&](size_t e) { return ends[e].hold_ps < 0 && ends[e].hold_ps + delay >= 0; });
  };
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
  // Covering endpoints only lowers the scores of other starts. Refresh a
  // stale score when it reaches the top, preserving net order on ties.
  using Start = std::pair<size_t, size_t>;  // uncovered endpoints, net
  const auto later = [](const Start& a, const Start& b) { return a.first != b.first ? a.first < b.first : a.second > b.second; };
  std::priority_queue<Start, std::vector<Start>, decltype(later)> starts(later);
  for (size_t s = 0; s < nets.size(); ++s) {
    if (uncovered[s] && !nets[s].fixed_wires) {
      starts.emplace(uncovered[s], s);
    }
  }
  const auto share = [&](size_t min_share) {
    while (!starts.empty() && starts.top().first >= min_share) {
      const auto [count, best] = starts.top();
      starts.pop();
      if (net_used[best] || !uncovered[best]) {
        continue;
      }
      if (count != uncovered[best]) {
        starts.emplace(uncovered[best], best);
        continue;
      }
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
      fix.closed = closed(served[best], fix.delay_ps);
      for (const auto e : served[best]) {
        cover(e);
        fix.endpoints.push_back(ends[e].label);
      }
      net_used[best] = 1;
      fixes.push_back(std::move(fix));
    }
  };
  share(std::max(1u, options.min_share));
  // What the shared chains leave of the setup slack of a sink behind them. A path starts at one net, so it has one of them at most, and
  // no path from a net has less slack than the net shows.
  std::vector<std::vector<size_t>> slowed(nets.size());
  if (behind) {
    for (size_t f = 0; f < fixes.size(); ++f) {
      for (const auto n : behind(fixes[f].net)) {
        slowed[n].push_back(f);
      }
    }
  }
  const auto setup_left = [&](size_t net, double setup) {
    double left = setup;
    for (const auto f : slowed[net]) {
      const double at_start = fixes[f].room_ps + options.setup_margin_ps;
      left = std::min(left, std::max(at_start, setup) - chain_setup_delay(cells, fixes[f].chain));
    }
    return left;
  };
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
      const double available = setup_left(net, setup) - options.setup_margin_ps;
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
    fix.closed = closed(served_here, fix.delay_ps);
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
    // A start-only repair can expose a different launch path to many endpoints.
    // Do not spend the remaining round on a positive-slack pin just shy of the
    // requested margin when an ordinary repair can address a real violation.
    const auto violates = [&](const Hold_fix& f) { return f.need_ps > options.target_ps; };
    if (fixes.empty() || (options.after_last_resort && !violates(fixes.front()) && std::ranges::any_of(ordinary, violates))) {
      fixes.swap(ordinary);
    }
  }
  if (options.max_cells) {
    // Keep the worst affordable deficit first. For the remaining slots
    // prefer fixes predicted to close more actual violations per cell.
    // Margin-only and setup-limited partial fixes still get spare slots.
    if (options.by_coverage && !options.last_resort) {
      size_t total = 0;
      auto worst = fixes.end();
      for (auto it = fixes.begin(); it != fixes.end(); ++it) {
        total += it->chain.size();
        if (it->chain.size() <= options.max_cells && (worst == fixes.end() || worse(*it, *worst))) {
          worst = it;
        }
      }
      if (total > options.max_cells && worst != fixes.end()) {
        std::rotate(fixes.begin(), worst, worst + 1);
        std::stable_sort(fixes.begin() + 1, fixes.end(),
                         [](const Hold_fix& a, const Hold_fix& b) { return a.closed * b.chain.size() > b.closed * a.chain.size(); });
      }
    }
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
// Every shape of a net's metal. A net the reader refuses has none; the router's check of the written design covers it.
void each_metal(const ph::Technology& tech, const ph::Floorplan& fp, const ph::Net& net, const std::function<void(const ph::Shape&)>& visit) {
  try {
    ph::visit_route_geometry(tech, fp, net, visit);
  } catch (const std::exception&) {
  }
}
// How far from metal of this layer another net's metal can break a spacing rule, in DBU.
double spacing_reach(const ph::Technology& tech, const ph::Signal_metal_rules& rules, const std::string& layer, int64_t dbu) {
  if (const auto l = tech.layers.find(layer); l != tech.layers.end()) {
    const auto& ly = l->second;
    return double(rules.clearance(layer).value_or(std::llround(std::max({ly.pitch_x, ly.pitch_y, 2 * ly.width}) * double(dbu))));
  }
  if (const auto c = tech.cut_layers.find(layer); c != tech.cut_layers.end()) {
    try {
      return double(ph::signal_cut_spacing(c->second, dbu));
    } catch (const std::invalid_argument&) {
      return 2 * c->second.width * double(dbu);
    }
  }
  return 0;
}
// Rectangles by layer, each grown by its reach and with an owner. They are sorted by their left edge: a shape is tested only against
// those whose left edge lies within the widest one of its own left edge.
class Metal_index {
  struct Item {
    ph::Rect rect;
    size_t owner;
  };
  struct Layer {
    std::vector<Item> items;
    double widest = 0;
  };
  std::unordered_map<std::string, Layer> layers_;

public:
  void add(const std::string& layer, const ph::Rect& rect, double reach, size_t owner) {
    auto& l = layers_[layer];
    l.items.push_back({rect.expanded(reach), owner});
    l.widest = std::max(l.widest, l.items.back().rect.xh - l.items.back().rect.xl);
  }
  void sort() {
    for (auto& [layer, l] : layers_) {
      std::ranges::stable_sort(l.items, {}, [](const Item& i) { return i.rect.xl; });
    }
  }
  // The owner of every grown rectangle the shape overlaps, until `visit` returns false.
  template <class Visit>
  void overlaps(const ph::Shape& s, Visit&& visit) const {
    const auto l = layers_.find(s.layer);
    if (l == layers_.end()) {
      return;
    }
    const auto& items = l->second.items;
    auto it = std::ranges::lower_bound(items, s.rect.xl - l->second.widest - 1, {}, [](const Item& i) { return i.rect.xl; });
    for (; it != items.end() && it->rect.xl <= s.rect.xh + 1; ++it) {
      if (it->rect.overlaps(s.rect) && !visit(it->owner)) {
        return;
      }
    }
  }
};
}  // namespace

std::set<std::string> back_out_hold_fixes(const ph::Technology& tech, const ph::Floorplan& before, Hold_trial& trial, const std::set<std::string>& failed) {
  auto& fp = trial.floorplan;
  // The chains that go, and the nets that get their old metal back: the failed ones, and the net that each of those chains cut.
  std::unordered_set<std::string> cells, chain_nets;
  std::unordered_map<std::string, std::vector<const Hold_delay*>> cut;  // a net with a chain that goes -> the chain's first cell
  std::set<std::string> restore = failed, over;
  const auto held = [&](const std::string& n) { return std::ranges::any_of(trial.fixes, [&](const auto& f) { return f.active && f.nets.contains(n); }); };
  std::set<std::string> loose;  // failed with no fix left that moved it: a cell on its old metal is in the way
  std::ranges::copy_if(failed, std::inserter(loose, loose.end()), [&](const std::string& n) { return !held(n); });
  for (auto& fix : trial.fixes) {
    if (!fix.active) {
      continue;
    }
    fix.active = std::ranges::none_of(failed, [&](const std::string& n) { return fix.nets.contains(n) || (fix.over.contains(n) && loose.contains(n)); });
    if (fix.active) {
      over.insert(fix.over.begin(), fix.over.end());
      continue;
    }
    for (const auto& e : fix.edits) {
      cells.insert(e.cell.name.str());
      chain_nets.insert(e.new_net);
    }
    cut[fix.edits.front().source_net].push_back(&fix.edits.front());
    restore.insert(fix.edits.front().source_net);
  }
  for (auto& port : fp.terminals) {
    if (chain_nets.contains(port.net)) {
      port.net = std::ranges::find(before.terminals, port.name, &ph::Terminal::name)->net;
    }
  }
  std::erase_if(fp.components, [&](const ph::Component& c) { return cells.contains(c.name.str()); });
  std::erase_if(fp.nets, [&](const ph::Net& n) { return chain_nets.contains(n.name.str()); });
  for (const auto& n : chain_nets) {
    fp.snapshot_ndr.net_rules.erase(n);
    trial.moved.erase(n);
    restore.erase(n);
  }
  std::unordered_map<std::string_view, const ph::Net*> original;
  for (const auto& net : before.nets) {
    original.emplace(net.name.view(), &net);
  }
  const ph::Signal_metal_rules rules(tech, before);
  std::set<std::string> again;
  std::vector<ph::Shape> metal;
  Metal_index near;
  for (auto& net : fp.nets) {
    const auto name = net.name.str();
    if (!restore.contains(name)) {
      continue;
    }
    if (const auto c = cut.find(name); c != cut.end()) {
      for (const auto* e : c->second) {
        std::erase(net.connections, ph::Connection{e->cell.name, Name(e->input)});
        net.connections.insert(net.connections.end(), e->sinks.begin(), e->sinks.end());
      }
    }
    const auto& old = *original.at(net.name.view());
    // Another chain still cuts it, or stands on its old metal: it needs a new way.
    if (over.contains(name) || held(name)) {
      net.wires.clear();
      trial.moved.insert(name);
      again.insert(name);
      continue;
    }
    net = old;
    trial.moved.erase(name);
    each_metal(tech, fp, net, [&](const ph::Shape& s) {
      near.add(s.layer, s.rect, spacing_reach(tech, rules, s.layer, before.dbu), metal.size());
      metal.push_back(s);
    });
  }
  near.sort();
  // Old metal never meets old metal: only what the trial has routed since can be in the way, and that is routed once more.
  for (auto& net : fp.nets) {
    if (net.wires.empty() || !trial.moved.contains(net.name.str())) {
      continue;
    }
    bool hit = false;
    each_metal(tech, fp, net, [&](const ph::Shape& s) {
      if (!hit) {
        near.overlaps(s, [&](size_t m) {
          hit = !tech.layers.contains(s.layer) || !rules.spacing(s, metal[m]).legal;
          return !hit;
        });
      }
    });
    if (hit) {
      net.wires.clear();
      again.insert(net.name.str());
    }
  }
  return again;
}

static bool touches_conflict(const Hold_trial_fix& fix, const std::set<std::string>& conflicts) {
  const auto touches = [&](const std::string& net) { return conflicts.contains(net); };
  return std::ranges::any_of(fix.nets, touches) || std::ranges::any_of(fix.over, touches);
}

size_t hold_failing_pins(const Timing_feedback& timing, double target_ps) {
  size_t n = 0;
  timing.for_each_pin([&](const auto&, const Timing_feedback::Pin& p) { n += p.hold_slack && !p.clock && *p.hold_slack * timing.time_unit_ps < target_ps; });
  return n;
}

bool hold_deficit_unfixable(double hold_wns_ps, double target_ps, unsigned max_chain, double delay_ps) {
  return delay_ps > 0 && target_ps - hold_wns_ps > double(std::max(1u, max_chain)) * delay_ps;
}

std::vector<Hold_fix> smaller_hold_batch(const std::vector<Hold_fix>& fixes, const Hold_trial& trial, const std::vector<size_t>& frame_net, Hold_retry reason,
                                         const std::set<std::string>& conflicts) {
  // The first trial favors shared launches by coverage. Its tail can
  // contain the worst violation, even after a successful local route.
  std::vector<size_t> active;
  for (size_t i = 0; i < fixes.size(); ++i) {
    if (trial.fixes[i].active) {
      active.push_back(i);
    }
  }
  const auto count = active.size();
  if (reason == Hold_retry::extraction && !conflicts.empty()) {
    std::erase_if(active, [&](size_t i) { return touches_conflict(trial.fixes[i], conflicts); });
  }
  // Removing the implicated fixes already guarantees progress. Preserve the
  // other sites' allocation order on replay. Bisect only an unattributed failure.
  if (active.size() == count) {
    if (reason == Hold_retry::extraction) {
      std::ranges::stable_sort(active, [&](size_t a, size_t b) { return fixes[a].need_ps > fixes[b].need_ps; });
    }
    active.resize(count / 2);
  }
  std::vector<Hold_fix> batch;
  batch.reserve(active.size());
  for (const auto i : active) {
    batch.push_back(fixes[i]);
    batch.back().net = frame_net.at(fixes[i].net);
  }
  return batch;
}

double hold_setup_floor(double wns_ps, double margin_ps, double tolerance_frac, double critical_path_ps) {
  return std::min(wns_ps, margin_ps) - tolerance_frac * critical_path_ps;
}

bool hold_round_stalled(double wns_before_ps, double wns_after_ps, size_t failing_before, size_t failing_after, double min_gain_ps, double min_gain_frac) {
  if (!(min_gain_ps > 0) && !(min_gain_frac > 0)) {
    return false;
  }
  const double cut = failing_before > failing_after ? double(failing_before - failing_after) : 0.;
  return wns_after_ps - wns_before_ps < min_gain_ps && cut < min_gain_frac * double(failing_before);
}

bool hold_crosses_chunk(const std::set<std::string_view>& contacts, std::string_view endpoint, std::span<const std::string> starts) {
  return contacts.contains(endpoint) || std::ranges::any_of(starts, [&](const auto& pin) { return contacts.contains(pin); });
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
    t.for_each_pin([&](const auto&, const Timing_feedback::Pin& p) {
      if (p.hold_slack && !p.clock) {
        s += std::min(0., ps(t, *p.hold_slack));
      }
    });
    return s;
  };
  const auto hold_fails = [&](const Timing_feedback& t, double below) {
    size_t n = 0;
    t.for_each_pin([&](const auto&, const Timing_feedback::Pin& p) { n += p.hold_slack && !p.clock && ps(t, *p.hold_slack) < below; });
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
  std::set<std::string_view> contacts;
  for (const auto& pin : options.crossing_pins) {
    contacts.insert(pin.view());
  }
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
  double last_resort_wns = kInf;  // ps, the setup WNS when they started
  const double repair_wns = ps(score, score.wns.value_or(0));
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
  // A passing shared batch gives way once to a direct capture-side one. If that one fails, the shared one is built again.
  bool capture_tried = false, capture_next = false;
  for (unsigned round = 0; round < round_limit; ++round) {
    const bool capturing = std::exchange(capture_next, false);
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
    // For io.path_setup: the nets each instance drives, and the instances where a path ends.
    std::unordered_map<Name, std::vector<size_t>> driven_nets;
    std::unordered_set<Name> clocked;
    std::set<std::string> kept_metal;
    for (size_t i = 0; i < routed.nets.size(); ++i) {
      const auto& net = routed.nets[i];
      if (io.path_setup && net.use == "CLOCK") {
        for (const auto& c : net.connections) {
          clocked.insert(c.instance);
        }
      }
      if (net.use == "CLOCK" || net.use == "POWER" || net.use == "GROUND" || net.connections.size() < 2) {
        continue;
      }
      size_t loads = 0;
      for (const auto& c : net.connections) {
        const bool drives_net = is_driver(components_before, c);
        (drives_net ? driver_net : sink_net).emplace(ph::connection_label(c), i);
        loads += !drives_net;
        if (io.path_setup && drives_net) {
          driven_nets[c.instance].push_back(i);
        }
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
      size_t deferred = 0;
      for (size_t i = 0; i < failing.size(); ++i) {
        // The worker's port delay at a cut omits the launching or capturing
        // half of the path. Keep it timed, but do not insert a delay chain
        // for it, even at a local capture pin several gates from the cut.
        if (!contacts.empty() && hold_crosses_chunk(contacts, failing[i], i < starts.size() ? std::span{starts[i]} : std::span<const std::string>{})) {
          ++deferred;
          continue;
        }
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
      if (deferred) {
        report += std::format(R"(,"deferred_crossings":{})", deferred);
        if (deferred == failing.size()) {
          report += R"(,"stop":"only crossing paths"})";
          break;
        }
      }
      if (std::isfinite(area_budget)) {
        const auto left = static_cast<size_t>(std::max(0., (area_budget - added_area) / std::max(1e-9, delay_cells.front().area_um2)));
        plan.max_cells = plan.max_cells ? std::min(plan.max_cells, left) : left;
        if (left == 0) {
          report += R"(,"stop":"area budget"})";
          break;
        }
        // If the remaining budget cannot cover a full chain, price the
        // shorter chains that actually fit before ranking endpoint coverage.
        plan.max_chain = static_cast<unsigned>(std::min<size_t>(plan.max_chain, plan.max_cells));
      }
      const auto behind = [&](size_t start) {
        std::vector<size_t> reached, next{frame_net[start]};
        std::vector<char> seen(routed.nets.size(), 0);
        seen[next.front()] = 1;
        while (!next.empty()) {
          const auto n = next.back();
          next.pop_back();
          if (const auto it = pnet_of.find(n); it != pnet_of.end()) {
            reached.push_back(it->second);
          }
          for (const auto& c : routed.nets[n].connections) {
            const auto it = c.instance == "PIN" || clocked.contains(c.instance) ? driven_nets.end() : driven_nets.find(c.instance);
            if (it == driven_nets.end()) {
              continue;
            }
            for (const auto o : it->second) {
              if (!std::exchange(seen[o], 1)) {
                next.push_back(o);
              }
            }
          }
        }
        return reached;
      };
      fixes = io.path_setup ? plan_post_route_hold(pnets, ends, delay_cells, plan, behind) : plan_post_route_hold(pnets, ends, delay_cells, plan);
      if (plan.last_resort && !plan.after_last_resort) {
        plan.after_last_resort = std::ranges::any_of(fixes, &Hold_fix::last_resort);
        if (!plan.after_last_resort) {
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
      if (capturing) {
        --round;
        continue;
      }
      if (last_resort(round + 1)) {
        continue;
      }
      break;
    }
    if (first_round && !routed.rows.empty()) {
      std::tie(halo_x, halo_y) = placement_buffer_halo(options, tech.sites.at(routed.rows.front().site), routed.dbu);
      first_round = false;
    }
    // --- build and route a trial with every fix; those behind a new finding are taken out of it and the rest stays as routed
    Hold_trial trial;
    trial.fixes.resize(fixes.size());
    for (size_t f = 0; f < fixes.size(); ++f) {
      trial.fixes[f].active = !fix_sinks[f].empty();
    }
    const auto block_batch = [&] {  // a rejected batch is not planned again after the last resort
      for (const auto& fix : fixes) {
        blocked.insert(pnets[fix.net].name);
      }
    };
    std::set<std::string> only;  // the nets the next call routes
    std::vector<Verify_record> fresh;
    size_t route_calls = 0;
    std::string call_findings;
    const auto base_count = [&] {
      std::map<std::string, int64_t> m;
      for (const auto& f : baseline) {
        ++m[finding_key(f).first];
      }
      return m;
    }();
    // The clock and the setup-critical nets (driver slack within 3% of the critical path delay of the floor) keep their metal: no new cell goes under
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
      if (p && p->slack && ps(score, *p->slack) < plan.setup_margin_ps + 0.03 * before.critical_path_ps() && !fix_net_names.contains(routed.nets[idx].name.str())) {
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
        each_metal(tech, routed, net, [&](const ph::Shape& sh) {
          if (low.contains(sh.layer)) {
            clock_keepout.push_back(sh.rect);
          }
        });
      }
    }
    const auto unrouted_before = unrouted_nets(routed);
    size_t unrouted_after = unrouted_before;
    bool routed_ok = false;
    const auto active_fixes = [&] { return static_cast<size_t>(std::ranges::count(trial.fixes, true, &Hold_trial_fix::active)); };
    // The routed frame with every chain on free sites. A chain cut short (no free site) goes, and the rest is placed again.
    const auto insert_chains = [&](ph::Floorplan& cand) {
      for (bool complete = false; !complete && active_fixes() > 0;) {
        cand = routed;
        auto rows = unoccupied_rows(tech, cand, padding, halo_x, halo_y);
        for (const auto& r : clock_keepout) {
          reserve_gaps(rows, r);
        }
        Hold_fp_index cand_index(cand);  // every chain of this candidate goes into cand: its lookups are built once
        complete = true;
        for (size_t f = 0; f < fixes.size() && complete; ++f) {
          auto& fix = trial.fixes[f];
          fix.nets.clear();
          if (!fix.active) {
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
          fix.edits = insert_hold_chain(cand, tech, target, rows, padding, &cand_index);
          if (fix.edits.size() != fixes[f].chain.size()) {
            fix.active = complete = false;
            continue;
          }
          fix.nets.insert(cand.nets[idx].name.str());
          for (const auto& e : fix.edits) {
            fix.nets.insert(e.new_net);
          }
        }
      }
    };
    // Nets with metal over a new cell (its footprint, one pitch around it) on the layers of its pins and obstructions
    // and the routing layer above them (where its pins are reached) lose it and are routed again with the fixes.
    const auto clear_metal_over_cells = [&](ph::Floorplan& cand) {
      Metal_index zone;
      for (size_t f = 0; f < fixes.size(); ++f) {
        if (!trial.fixes[f].active) {
          continue;
        }
        for (const auto& e : trial.fixes[f].edits) {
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
            const auto& ly = tech.layers.at(layer);
            zone.add(layer, box, std::max({ly.pitch_x, ly.pitch_y, 2 * ly.width}) * cand.dbu, f);
          }
        }
      }
      zone.sort();
      for (size_t i = 0; i < cand.nets.size(); ++i) {
        auto& net = cand.nets[i];
        // the clock and the critical nets keep their metal (a new cell over it that cannot reach its pins is a router
        // finding: the fix goes back)
        if (net.use == "POWER" || net.use == "GROUND" || kept_metal.contains(net.name.str())) {
          continue;
        }
        const bool wired = !net.wires.empty();
        if (!wired && (i >= routed.nets.size() || routed.nets[i].wires.empty())) {
          continue;
        }
        std::set<size_t> hit;
        each_metal(tech, routed, routed.nets[i], [&](const ph::Shape& s) {
          zone.overlaps(s, [&](size_t f) {
            hit.insert(f);
            return true;
          });
        });
        if (!hit.empty()) {
          net.wires.clear();
          for (const auto f : hit) {
            (wired ? trial.fixes[f].nets : trial.fixes[f].over).insert(net.name.str());
          }
        }
      }
    };
    insert_chains(trial.floorplan);
    clear_metal_over_cells(trial.floorplan);
    for (const auto& fix : trial.fixes) {
      if (fix.active) {
        trial.moved.insert(fix.nets.begin(), fix.nets.end());
      }
    }
    only = trial.moved;
    const auto saved_rc = placed.parasitics;
    const bool can_retry_rcx = io.extract_rcx && (!saved_rc->approximate || io.complete_routed_baseline);
    std::shared_ptr<ph::Parasitics> rc;
    Trial_rcx_result extraction;
    std::string extract_error;
    unsigned local_rcx_retries = 0;
    while (!routed_ok && active_fixes() > 0 && route_calls < io.route_attempts) {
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
        check = io.route(std::move(trial.floorplan), list, def);
        ++route_calls;
        trial.floorplan = check.take_floorplan(def);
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
      call_findings += std::format("{}{}", route_calls > 1 ? "," : "", fresh.size());
      unrouted_after = unrouted_nets(trial.floorplan);
      if (fresh.empty() && unrouted_after <= unrouted_before) {
        // A routed frame has all driver labels needed for extraction. Keep
        // the graph intact until the trial's metal passes the RC checks.
        rc = std::make_shared<ph::Parasitics>(*saved_rc);
        if (io.extract_rcx) {
          for (const auto& fix : trial.fixes) {
            if (fix.active) {
              for (const auto& edit : fix.edits) {
                rc->nets.emplace_back().driver = ph::connection_label(edit.cell.name.str(), edit.output);
              }
            }
          }
          extraction = io.extract_rcx(trial.floorplan, *rc, trial.moved);
          if (!extraction.comparable) {
            if (can_retry_rcx && route_calls < io.route_attempts && !extraction.conflicts.empty()) {
              const size_t affected = std::ranges::count_if(trial.fixes, [&](const auto& f) { return f.active && touches_conflict(f, extraction.conflicts); });
              if (affected && affected < active_fixes()) {
                // Restore only the conflicting metal. Like a DRC rollback,
                // this uses a route attempt. No batch has been timed yet.
                // Even an empty list still gets full-frame verification.
                if (extraction.rollback_rcx) {
                  extraction.rollback_rcx();
                }
                only = back_out_hold_fixes(tech, routed, trial, extraction.conflicts);
                rc.reset();
                ++local_rcx_retries;
                continue;
              }
            }
            extract_error = "incomplete trial RCX";
            report += std::format(R"(,"rcx_conflict_nets":{})", extraction.conflicts.size());
          }
          report += std::format(R"(,"trial_rc":"{}","local_rcx_retries":{})", rc->identity, local_rcx_retries);
        }
        routed_ok = true;
        break;
      }
      // What failed: the nets a new finding names (an unrouted net is a "no-wires" finding). When the batch moved none of them, the
      // nets of the cells that stand at the finding.
      std::set<std::string> failed;
      for (const auto& f : fresh) {
        const auto names = finding_key(f).second;
        failed.insert(names.begin(), names.end());
        if (std::ranges::any_of(names, [&](const std::string& n) { return trial.moved.contains(n); })) {
          continue;
        }
        const ph::Rect box{f.xl - 1., f.yl - 1., f.xh + 1., f.yh + 1.};
        for (const auto& fix : trial.fixes) {
          for (const auto& e : fix.edits) {
            const auto& m = tech.macros.at(e.cell.macro.str());
            const auto& at = e.cell.place;
            if (fix.active && ph::Rect{double(at.x), double(at.y), at.x + m.width * routed.dbu, at.y + m.height * routed.dbu}.overlaps(box)) {
              failed.insert(e.new_net);
            }
          }
        }
      }
      std::erase_if(failed, [&](const std::string& n) { return !trial.moved.contains(n); });
      if (failed.empty()) {
        break;
      }
      only = back_out_hold_fixes(tech, routed, trial, failed);
    }
    const auto kept_fixes = active_fixes();
    only = trial.moved;  // every net whose metal may differ
    auto& result = trial.floorplan;
    report += std::format(R"(,"route_calls":{},"call_findings":[{}],"kept_fixes":{},"new_findings":{},"unrouted_before":{},"unrouted_after":{})", route_calls,
                          call_findings, kept_fixes, fresh.size(), unrouted_before, unrouted_after);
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
      if (capturing) {
        --round;
        continue;
      }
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
    for (size_t f = 0; extract_error.empty() && f < fixes.size(); ++f) {
      if (!trial.fixes[f].active) {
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
      for (size_t k = 0; k < trial.fixes[f].edits.size(); ++k) {
        const auto& e = trial.fixes[f].edits[k];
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
        if (k + 1 == trial.fixes[f].edits.size()) {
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
    size_t star_nets = 0;
    if (!io.extract_rcx) {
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
    // A reroute of the neighbours moves setup by a fraction of a ps; more than the tolerance is a loss. A share of the clock period is a
    // tolerance for the whole repair, so that the losses of its rounds do not add up.
    const double had = plan.last_resort ? last_resort_wns : io.setup_tolerance_frac > 0 ? repair_wns : wns_before;
    const double floor = hold_setup_floor(had, plan.setup_margin_ps, io.setup_tolerance_frac, before.critical_path_ps());
    const double h_before = hold_tns(score), h_after = extract_error.empty() ? hold_tns(after) : 0;
    const double hold_gain = extract_error.empty() && after.hold_wns ? ps(after, *after.hold_wns) - ps(score, score.hold_wns.value_or(0)) : -kInf;
    const bool hold_up
        = std::isfinite(hold_gain) && (hold_gain > eps || h_after > h_before + eps) && (!plan.last_resort || (hold_gain >= -eps && h_after >= h_before - eps));
    const bool setup_ok = extract_error.empty() && (!score.wns || (after.wns && wns_after >= floor));
    // Delaying a common launch can expose another short path to every
    // capture pin. Only when allowed to spend setup slack, check whether
    // delaying the captures directly can close all paths within budget.
    if (!io.keep_wns && shared && !retrying && !capture_tried && !plan.last_resort && retries_left && hold_up && setup_ok
        && std::isfinite(area_budget) && estimate > 0) {
      std::map<size_t, double> residual;
      for (const auto& e : ends) {
        const auto* pin = after.find_label(e.label);
        if (pin && pin->hold_slack) {
          const auto missing = plan.target_ps - ps(after, *pin->hold_slack);
          if (missing > 0) {
            residual[e.net] = std::max(residual[e.net], missing);
          }
        }
      }
      double projected = added_area + round_area;
      for (const auto& [net, missing] : residual) {
        projected += std::ceil(missing / estimate) * buffer->area;
      }
      if (projected > area_budget) {
        for (auto& e : ends) {
          e.starts.clear();
        }
        auto direct = plan_post_route_hold(pnets, ends, delay_cells, plan);
        size_t covered = 0;
        for (auto& fix : direct) {
          fix.net = frame_net[fix.net];
          if (fix.delay_ps >= fix.need_ps) {
            covered += fix.endpoints.size();
          }
        }
        if (covered == ends.size()) {
          retry_fixes = std::move(direct);
        }
      }
    }
    const bool keep = hold_up && setup_ok && retry_fixes.empty();
    report += std::format(R"(,"added_cells":{},"added_area_um2":{:.3f},"star_rc_nets":{})", round_cells, round_area, star_nets);
    if (extract_error.empty()) {
      report += std::format(R"(,"hold_wns_after_ps":{:.2f},"hold_tns_after_ps":{:.1f},"setup_wns_after_ps":{:.2f},"failing_after":{})",
                            ps(after, after.hold_wns.value_or(0)), h_after, wns_after, hold_fails(after, plan.target_ps));
    } else {
      report += std::format(R"(,"extract_error":"{}")", json_util::escape(extract_error));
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
      if (extraction.rollback_rcx) {
        extraction.rollback_rcx();
      }
      if (!retry_fixes.empty()) {
        report += std::format(R"(,{{"retry_at_capture":{}}})", retry_fixes.size());
        capture_tried = capture_next = true;
        --retries_left;
        --round;
        continue;
      }
      if (capturing) {  // back to the shared batch that passed
        --round;
        continue;
      }
      // A single unextractable change can discard the whole batch. Retry a smaller
      // one only if the original extraction was complete, sharing the setup retry
      // budget. Every retry still has to route, extract and pass both timing checks.
      // A complete routed frame can still be approximate when metal loops
      // were cut. A smaller edit may leave those trees and couplings intact.
      if (can_retry_rcx && !extract_error.empty() && retries_left > 0) {
        retry_fixes = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::extraction, extraction.conflicts);
        if (!retry_fixes.empty()) {
          report += std::format(R"(,{{"retry_after_rcx":{}}})", retry_fixes.size());
          --retries_left;
          --round;
          continue;
        }
      }
      // Removing one set of fixes can expose a different limiting path. Each retry must
      // remove at least one active fix and spend one of the run's remaining retry slots.
      if (hold_up && !setup_ok && after.wns && retries_left > 0) {
        size_t culprits = 0;
        for (size_t f = 0; f < fixes.size(); ++f) {
          if (!trial.fixes[f].active) {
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
        // On an indirect setup loss, favor coverage. Concentrating the
        // longest chains in every retry can repeat the same setup loss.
        if (!culprits) {
          retry_fixes = smaller_hold_batch(fixes, trial, frame_net, Hold_retry::setup);
        }
        if (!retry_fixes.empty()) {
          report += culprits ? std::format(R"(,{{"retry_without":{}}})", culprits) : std::format(R"(,{{"retry_after_setup":{}}})", retry_fixes.size());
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
      if (!trial.fixes[f].active) {
        continue;
      }
      if (io.capture_after_shared && fixes[f].shared) {
        shared_delay_endpoints.insert(fixes[f].endpoints.begin(), fixes[f].endpoints.end());
      }
      for (const auto& e : trial.fixes[f].edits) {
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
    update_supply_pins(tech, routed.components, result);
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
