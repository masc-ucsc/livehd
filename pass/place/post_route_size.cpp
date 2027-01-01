// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_size.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "attrs.hpp"
#include "core/json_util.hpp"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "placement_technology.hpp"
#include "repair_internal.hpp"
#include "routed_rc.hpp"

namespace livehd::placement {
namespace {
namespace ph = physical;
using detail::Buffer;
using detail::Node;

// Load and slew over the cell's limits (1: at a limit; 0: no limit known).
double stress_of(const Buffer& cell, const Timing_feedback::Pin& pin, double time_unit_ps, double slew_scale = 1) {
  double s = 0;
  if (cell.max_capacitance_ff && *cell.max_capacitance_ff > 0 && pin.load_ff) {
    s = std::max(s, *pin.load_ff / *cell.max_capacitance_ff);
  }
  if (cell.max_transition_ps && *cell.max_transition_ps > 0 && pin.slew) {
    s = std::max(s, *pin.slew * time_unit_ps * slew_scale / *cell.max_transition_ps);
  }
  return s;
}
double drive_cost(const Buffer& cell, double load_ff) { return cell.intrinsic_ps + cell.resistance_ohm * load_ff * 1e-3; }
size_t unrouted(const ph::Floorplan& fp) {
  size_t n = 0;
  for (const auto& net : fp.nets) {
    n += net.connections.size() >= 2 && net.wires.empty() && (net.use.empty() || net.use == "SIGNAL" || net.use == "CLOCK");
  }
  return n;
}
struct Pick {
  std::string instance;
  Node node;
  const Buffer* from = nullptr;
  const Buffer* to = nullptr;
  enum class Goal { electrical, setup, area };
  Goal goal;
  double priority = 0;                                           // electrical stress, setup deficit or recoverable area per connected pin
  double setup_slack = std::numeric_limits<double>::infinity();  // worse slack first for a useful change in the setup window
};
bool inside_tiles(const ph::Rect& r, const gcell::Hints& grid, const std::set<int>& tiles) {
  const int tile = grid.gcell_of(std::floor(r.xl), std::floor(r.yl));
  return tiles.contains(tile) && grid.gcell_of(std::ceil(r.xh) - 1, std::ceil(r.yh) - 1) == tile;
}
// Outside the resized cells' gcells, keep the routed geometry of each touched net.
bool local_net(const ph::Technology& tech, const ph::Floorplan& before, const ph::Net& old_net,
               const ph::Floorplan& after, const ph::Net& new_net, const gcell::Hints& grid, const std::set<int>& tiles) {
  const auto exterior = [&](const ph::Floorplan& fp, const ph::Net& net) {
    std::vector<std::tuple<std::string, double, double, double, double>> shapes;
    ph::visit_route_geometry(tech, fp, net, [&](const ph::Shape& shape) {
      const auto& r = shape.rect;
      if (!inside_tiles(r, grid, tiles)) {
        shapes.emplace_back(shape.layer, r.xl, r.yl, r.xh, r.yh);
      }
    });
    std::ranges::sort(shapes);
    return shapes;
  };
  return exterior(before, old_net) == exterior(after, new_net);
}

bool local_reroute(const ph::Technology& tech, const ph::Floorplan& before, const ph::Floorplan& after, const gcell::Hints& grid,
                   const std::set<int>& tiles, const std::set<std::string>& touched) {
  std::map<Name, const ph::Net*> old;
  for (const auto& net : before.nets) {
    if (touched.contains(net.name.str())) {
      old.emplace(net.name, &net);
    }
  }
  for (const auto& net : after.nets) {
    const auto it = old.find(net.name);
    if (it != old.end()) {
      if (it->second->wires != net.wires && !local_net(tech, before, *it->second, after, net, grid, tiles)) {
        return false;
      }
      old.erase(it);
    }
  }
  return old.empty();
}

void add_coupled_neighbors(const ph::Technology& tech, const ph::Floorplan& fp, const Route_tracks& tracks,
                           const std::set<std::string>& changed, std::set<std::string>& extract) {
  for (const auto& [key, line] : tracks.lines) {
    const auto& [layer, horizontal, cross] = key;
    const int64_t pitch = tracks.adjacent(tech, fp.dbu, layer, horizontal);
    if (pitch <= 0) {
      continue;
    }
    for (auto [lo, hi, net] : line.spans) {
      if (!changed.contains(fp.nets.at(net).name.str())) {
        continue;
      }
      for (auto side : {-pitch, pitch}) {
        const auto other = tracks.lines.find({layer, horizontal, cross + side});
        if (other == tracks.lines.end()) {
          continue;
        }
        const auto& spans = other->second.spans;
        auto first = std::lower_bound(spans.begin(), spans.end(), std::tuple{lo - other->second.longest, INT64_MIN, uint32_t(0)});
        for (; first != spans.end() && std::get<0>(*first) < hi; ++first) {
          if (std::get<1>(*first) > lo) {
            extract.insert(fp.nets.at(std::get<2>(*first)).name.str());
          }
        }
      }
    }
  }
}
// The pins on the nets of a cell.
std::vector<std::string> pins_around(const Node& cell) {
  std::vector<std::string> pins;
  const auto net = [&](const detail::Pin& driver) {
    if (!driver.is_const()) {
      pins.push_back(detail::physical_label(driver));
      for (const auto& load : detail::sinks(driver)) {
        pins.push_back(detail::physical_label(load));
      }
    }
  };
  for (const auto& pin : cell.inp_sorted_pins()) {
    for (const auto& driver : pin.get_driver_pins()) {
      net(driver);
    }
  }
  for (const auto& driver : cell.out_sorted_pins()) {
    net(driver);
  }
  return pins;
}
}  // namespace

std::vector<Strength_swap> swaps_on_worst_paths(livehd::timing::Whatif& timer, const Swap_search& search) {
  std::vector<Strength_swap> swaps;
  const double period = timer.clock_period(), window = .05 * (period - timer.wns());
  if (period <= 0 || window <= 0) {
    return swaps;
  }
  // The paths near the worst one limit the clock next.
  const double goal = timer.wns() + window, least = 1e-4 * window;
  using Score = std::pair<double, double>;  // the worst slack, then how far the endpoints below the goal are from it
  const auto score = [&] { return Score{timer.wns(), timer.tns_below(goal)}; };
  const auto better = [&](const Score& now, const Score& was) {
    return now.first > was.first + least || (now.first >= was.first - least && now.second > was.second + least);
  };
  size_t trials = 0;
  const auto resize = [&](const Strength_swap& swap) {
    ++trials;
    try {
      timer.resize(swap.cell, swap.master);
      return true;
    } catch (const std::invalid_argument&) {
      return false;  // the timer knows no such swap
    }
  };
  const auto base = timer.mark();
  auto best = score();
  std::set<std::string> changed;
  std::set<std::string> done;  // endpoints whose path no change helps
  // The electrical changes get up to half of the batch.
  size_t kept = std::min(search.electrical.size(), search.max_swaps / 2);
  const auto left = [&] { return swaps.size() + kept < search.max_swaps && trials + kept < search.max_trials; };
  for (bool gained = false; left();) {
    std::string endpoint;
    for (const auto& [label, slack] : timer.failing_endpoints(goal)) {
      if (!done.contains(label)) {
        endpoint = label;
        break;
      }
    }
    if (endpoint.empty()) {
      if (!gained) {
        break;
      }
      gained = false;
      done.clear();  // the changes for the other paths can help these now
      continue;
    }
    std::vector<std::tuple<double, double, Strength_swap>> found;  // gain of the worst slack, of the total, the change
    const auto path = timer.setup_path(endpoint);
    for (size_t i = 1; i < path.size(); ++i) {
      const auto cell = Pin_label(path[i]).instance().str();
      if (cell.empty() || changed.contains(cell) || cell != Pin_label(path[i - 1]).instance().str()) {
        continue;
      }
      for (const auto& master : search.masters(cell)) {
        if (trials + kept >= search.max_trials) {
          break;
        }
        const auto mark = timer.mark();
        if (Strength_swap swap{cell, master}; resize(swap)) {
          if (const auto now = score(); better(now, best)) {
            found.emplace_back(now.first > best.first + least ? now.first - best.first : 0, now.second - best.second, std::move(swap));
          }
        }
        timer.rollback(mark);
      }
    }
    std::ranges::sort(found, [](const auto& a, const auto& b) {
      return std::tie(std::get<0>(b), std::get<1>(b), std::get<2>(a).cell, std::get<2>(a).master)
             < std::tie(std::get<0>(a), std::get<1>(a), std::get<2>(b).cell, std::get<2>(b).master);
    });
    bool helped = false;
    for (const auto& [slack, total, swap] : found) {
      if (!left()) {
        break;
      }
      // Another path is the worst one now. The changes are few: spend them there.
      if (helped && timer.pin(endpoint).slack.value_or(0) > timer.wns() + least) {
        break;
      }
      if (changed.contains(swap.cell)) {
        continue;
      }
      const auto pins = search.around(swap.cell);
      const auto violations = timer.electrical(pins).first;
      const auto mark = timer.mark();
      const auto now = resize(swap) ? score() : best;
      if (!better(now, best) || timer.electrical(pins).first > violations) {
        timer.rollback(mark);
        continue;
      }
      best = {std::max(best.first, now.first), now.second};
      changed.insert(swap.cell);
      swaps.push_back(swap);
      helped = true;
    }
    if (helped) {
      gained = true;
    } else {
      done.insert(endpoint);
    }
  }
  kept = 0;
  for (const auto& swap : search.electrical) {
    if (!left()) {
      break;
    }
    if (changed.contains(swap.cell)) {
      continue;
    }
    const auto pins = search.around(swap.cell);
    const auto violations = timer.electrical(pins).first;
    const auto mark = timer.mark();
    const bool resized = resize(swap);
    const auto now = score();
    if (!resized || now.first < best.first - least || now.second < best.second - least || timer.electrical(pins).first >= violations) {
      timer.rollback(mark);
      continue;
    }
    best = {std::max(best.first, now.first), std::max(best.second, now.second)};
    changed.insert(swap.cell);
    swaps.push_back(swap);
  }
  timer.rollback(base);
  return swaps;
}

std::optional<std::set<std::string>> route_wire_delta(const physical::Floorplan& before, const physical::Floorplan& after) {
  std::unordered_map<Name, const physical::Net*> original;
  original.reserve(before.nets.size());
  for (const auto& net : before.nets) {
    if (net.use != "POWER" && net.use != "GROUND") {
      original.emplace(net.name, &net);
    }
  }
  std::set<std::string> changed;
  for (const auto& net : after.nets) {
    if (net.use == "POWER" || net.use == "GROUND") {
      continue;
    }
    const auto it = original.find(net.name);
    if (it == original.end() || (net.wires.empty() && !it->second->wires.empty())) {
      return {};
    }
    if (net.wires != it->second->wires) {
      changed.insert(net.name.str());
    }
    original.erase(it);
  }
  if (!original.empty()) {
    return {};
  }
  return changed;
}

std::vector<ph::Shape> resize_route_keepouts(const ph::Technology& tech, const ph::Signal_metal_rules& rules, const ph::Macro& before, const ph::Macro& after,
                                             const Ann_place& at, int64_t dbu) {
  using Owned_shape = std::pair<std::string, ph::Shape>;  // Empty owner denotes OBS.
  const auto collect = [&](const ph::Macro& master) {
    std::vector<Owned_shape> shapes;
    for (const auto& [name, pin] : master.pins) {
      for (const auto& shape : pin.shapes) {
        shapes.emplace_back(name, ph::Shape{shape.layer, ph::placed_rect(master, at, dbu, shape.rect)});
      }
    }
    for (const auto& shape : master.obstructions) {
      shapes.emplace_back("", ph::Shape{shape.layer, ph::placed_rect(master, at, dbu, shape.rect), ph::effective_obs_rule(tech, shape)});
    }
    return shapes;
  };
  const auto old_shapes = collect(before), new_shapes = collect(after);
  std::vector<ph::Shape> result;
  const auto changes = [&](const auto& shapes, const auto& other) {
    for (const auto& item : shapes) {
      if (std::ranges::find(other, item) != other.end()) {
        continue;
      }
      const auto& shape = item.second;
      double gap = 0;
      if (!tech.layers.contains(shape.layer) && !tech.cut_layers.contains(shape.layer)) {
        continue;
      }
      if (shape.obstruction_rule.kind == ph::Obstruction_rule::spacing) {
        gap = ph::rule_dbu(shape.obstruction_rule.microns, dbu);
      } else if (const auto metal = tech.layers.find(shape.layer); metal != tech.layers.end()) {
        const auto& ly = metal->second;
        // Unknown interaction distance covers the full signed DEF coordinate domain.
        gap = std::max(ph::rule_dbu(std::max({ly.pitch_x, ly.pitch_y, 2 * ly.width}), dbu), double(rules.clearance(shape.layer).value_or(int64_t{1} << 32)));
      } else if (const auto cut = tech.cut_layers.find(shape.layer); cut != tech.cut_layers.end()) {
        try {
          gap = ph::signal_cut_spacing(cut->second, dbu);
        } catch (const std::invalid_argument&) {
          gap = double(int64_t{1} << 32);
        }
      }
      result.push_back({shape.layer, shape.rect.expanded(gap)});
    }
  };
  changes(new_shapes, old_shapes);
  changes(old_shapes, new_shapes);  // Removing adjacent metal can expose a new end-of-line.
  return result;
}
Post_route_size_result post_route_size(Result& placed, const Options& options, const Evaluate& evaluate, ph::Floorplan routed,
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before, const Post_route_size_io& io) {
  Post_route_size_result out;
  out.timing = before;
  const bool timed = io.grid && io.max_trials > 0;  // the timer chooses the changes
  if (const char* stop = io.grid && unrouted(routed) ? "incomplete detailed route" : timed && !options.whatif ? "no timer for trials" : nullptr) {
    out.report = std::format(R"({{"rounds":[],"stop":"{}"}})", stop);
    out.routed = std::move(routed);
    return out;
  }
  const auto& tech = options.technology().lef;
  const auto cells = detail::inventory(options, tech);
  const bool reset = io.grid || !pcrs_active(options);
  const auto guarded
      = detail::protected_buffers(*placed.graph, cells, detail::scan_special_pins(options.technology().cells, reset), reset, options.control_ports);
  std::unordered_map<std::string, Node> nodes;
  for (auto n : placed.graph->body().nodes()) {
    if (!n.get_name().empty()) {
      nodes.emplace(std::string(n.get_name()), n);
    }
  }
  std::map<std::string, std::vector<const Buffer*>> variants;
  for (const auto& [name, cell] : cells) {
    const auto truth = liberty::cell_truth(cell);
    if (io.grid && !truth) {
      continue;
    }
    for (const auto& [cn, cand] : cells) {
      if (cn != name && cand.inputs == cell.inputs && cand.output == cell.output && cand.footprint == cell.footprint
          && (io.grid || cand.area > cell.area) && !detail::matches_dont_use(cn, options) && tech.macros.contains(cn) && liberty::cell_truth(cand) == truth) {
        variants[name].push_back(&cand);
      }
    }
  }
  for (auto& [name, family] : variants) {
    std::ranges::sort(family, [](const Buffer* a, const Buffer* b) { return std::tie(a->area, a->name) < std::tie(b->area, b->name); });
  }
  std::string report = "{\"rounds\":[";
  Timing_feedback score = before;
  std::set<std::string> tried;   // an instance is resized at most once
  std::set<std::string> blamed;  // cells a round reverted or refused: not proposed again
  size_t max_cells = io.max_cells;  // with trials a refused batch leaves half of its changes to the next round
  for (unsigned round = 0; round < io.rounds && max_cells; ++round) {
    // --- candidates on the current routed RC
    std::unordered_map<std::string_view, size_t> comp_of;
    comp_of.reserve(routed.components.size());
    for (size_t i = 0; i < routed.components.size(); ++i) {
      comp_of.emplace(routed.components[i].name.view(), i);
    }
    const double target = io.setup_target_ps / score.time_unit_ps;
    const bool setup_first = io.grid && !timed && score.wns && *score.wns < target;
    // Keep the ordinary WNS window. A check with only a fraction of a
    // cycle can limit frequency outside it. Rank its drivers by the
    // equivalent full-cycle slack, without changing reported slack.
    std::unordered_set<const Timing_feedback::Pin*> limiting;
    double period_slack = 0;
    if (setup_first && score.period_limit) {
      const auto& check = *score.period_limit;
      period_slack = (check.target_ps - check.needed_ps) / score.time_unit_ps;
      if (period_slack < *score.wns) {
        for (const auto& label : check.path) {
          if (const auto* pin = score.find_label(label)) {
            limiting.insert(pin);
          }
        }
      }
    }
    const bool check_access = timed || setup_first;
    std::vector<std::vector<uint32_t>> nets_of(check_access ? routed.components.size() : 0);
    std::vector<size_t> pin_count(routed.components.size());
    for (uint32_t index = 0; index < routed.nets.size(); ++index) {
      const auto& net = routed.nets[index];
      for (const auto& pin : net.connections) {
        if (const auto it = comp_of.find(pin.instance.view()); it != comp_of.end()) {
          ++pin_count[it->second];
          if (check_access && !net.wires.empty()) {
            nets_of[it->second].push_back(index);
          }
        }
      }
    }
    const auto limits = io.grid ? gcell_resize_widths(routed, options, *io.grid) : std::map<std::string, double>{};
    // occupied stretches per row (y), for a grown cell
    std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> rows;
    for (const auto& c : routed.components) {
      if (io.grid) {
        break;
      }
      if (c.place.status == Ann_place::Status::UNPLACED) {
        continue;
      }
      const auto m = tech.macros.find(c.macro.str());
      if (m == tech.macros.end()) {
        continue;
      }
      const auto w = std::llround(m->second.width * routed.dbu);
      const auto h = std::llround(m->second.height * routed.dbu);
      for (const auto& r : routed.rows) {
        if (r.y >= c.place.y && r.y < c.place.y + h) {
          rows[r.y].emplace_back(c.place.x, c.place.x + w);
        }
      }
    }
    for (auto& [y, v] : rows) {
      std::sort(v.begin(), v.end());
    }
    const auto free_stretch = [&](int64_t y, int64_t lo, int64_t hi) {
      bool in_row = false;
      for (const auto& r : routed.rows) {
        if (r.y == y && lo >= r.x && hi <= r.x + r.count * r.step) {
          in_row = true;
        }
      }
      if (!in_row) {
        return false;
      }
      const auto& v = rows[y];
      return std::none_of(v.begin(), v.end(), [&](const auto& s) { return s.first < hi && lo < s.second; });
    };
    const double period = score.clock_period > 0 ? score.clock_period : 0;
    std::vector<Pick> picks;
    std::vector<Pick> setup, recovery;
    // The masters that fit on the free sites behind a cell in its gcell, and whose pins its wires reach. A net that
    // lies within the gcell as a whole can also be routed anew.
    std::optional<ph::Route_components> placed_cells;
    if (check_access) {
      placed_cells.emplace(routed);
    }
    std::unordered_map<std::string, std::vector<std::string>> fitting;
    ph::Route_via_cache via_cache;
    const std::vector<std::string> none;
    const auto masters = [&](const std::string& name) -> const std::vector<std::string>& {
      const auto node = nodes.find(name);
      const auto limit = limits.find(name);
      const auto at = comp_of.find(name);
      const auto* c = node == nodes.end() ? nullptr : detail::combinational(node->second, cells);
      const auto* p = c == nullptr ? nullptr : score.find_label(detail::physical_label(detail::output(node->second, *c)));
      if (p == nullptr || p->clock || limit == limits.end() || at == comp_of.end() || !variants.contains(c->name)
          || !detail::can_size(node->second, options) || guarded.contains(name) || tried.contains(name) || blamed.contains(name)) {
        return none;
      }
      const auto [found, fresh] = fitting.try_emplace(name);
      if (!fresh) {
        return found->second;
      }
      auto& comp = routed.components[at->second];
      const auto old = comp;
      const auto& m = tech.macros.at(c->name);
      const std::set<int> tile{io.grid->gcell_of(old.place.x + std::llround(m.width * routed.dbu / 2), old.place.y + std::llround(m.height * routed.dbu / 2))};
      const auto reaches = [&](uint32_t n) {
        const auto& net = routed.nets[n];
        if (ph::check_route_connectivity(tech, routed, net, &*placed_cells, nullptr, &via_cache).connected) {
          return true;
        }
        bool contained = true;
        ph::visit_route_geometry(tech, routed, net, [&](const ph::Shape& shape) { contained &= inside_tiles(shape.rect, *io.grid, tile); });
        return contained;
      };
      for (const auto* cand : variants.at(c->name)) {
        const auto& to = tech.macros.at(cand->name);
        const auto width = std::llround(to.width * routed.dbu);
        if (std::abs(to.height - m.height) > 1e-9 || width > limit->second) {
          continue;
        }
        comp.macro = cand->name;
        comp.place.width = width;
        if (std::ranges::all_of(nets_of[at->second], reaches)) {
          found->second.push_back(cand->name);
        }
      }
      comp = old;
      return found->second;
    };
    for (const auto& [name, n] : nodes) {
      const auto* c = detail::combinational(n, cells);
      if (c == nullptr || !detail::can_size(n, options) || guarded.contains(name) || tried.contains(name) || !comp_of.contains(name)) {
        continue;
      }
      const auto* p = score.find_label(detail::physical_label(detail::output(n, *c)));
      if (p == nullptr || !p->load_ff || p->clock) {
        continue;
      }
      const double stress = stress_of(*c, *p, score.time_unit_ps);
      const double slack = !limiting.empty() && limiting.contains(p) ? std::min(period_slack, p->slack.value_or(0)) : p->slack.value_or(0);
      const bool on_worst = !timed && p->slack && score.wns && (io.grid || (*score.wns < target && slack < target)) && slack <= *score.wns + .1 * period;
      const bool recover = !timed && !options.local_sizing && io.grid && stress <= 1 && !on_worst && p->slack && score.wns && slack > std::max(0., *score.wns);
      if (stress <= 1 && !on_worst && !recover) {
        continue;
      }
      const auto family = variants.find(c->name);
      if (family == variants.end()) {
        continue;
      }
      const auto index = comp_of.at(name);
      const auto& comp = routed.components[index];
      const auto& old_m = tech.macros.at(c->name);
      const auto old_w = std::llround(old_m.width * routed.dbu);
      const double load = *p->load_ff;
      const double now = drive_cost(*c, load);
      const double deficit = ((io.grid && score.wns ? std::max(target, *score.wns + .1 * period) : target) - slack) * score.time_unit_ps;
      std::vector<const Buffer*> ladder;
      // Check the critical drivers before assigning the limited batch slots.
      // An unreachable pin can otherwise crowd out a smaller legal drive.
      const auto* legal = timed || (setup_first && on_worst) ? &masters(name) : nullptr;
      for (const auto* variant : family->second) {
        const auto& cand = *variant;
        const auto& m = tech.macros.at(cand.name);
        if (std::abs(m.height - old_m.height) > 1e-9) {
          continue;
        }
        const auto w = std::llround(m.width * routed.dbu);
        if (legal ? std::ranges::find(*legal, cand.name) == legal->end()
                  : io.grid && (!limits.contains(name) || w > limits.at(name) || (recover && w >= old_w))) {
          continue;
        }
        if (!io.grid && w > old_w && !free_stretch(comp.place.y, comp.place.x + old_w, comp.place.x + w)) {
          continue;
        }
        if (cand.max_capacitance_ff && load > *cand.max_capacitance_ff * 1.5) {
          continue;
        }
        ladder.push_back(&cand);
      }
      if (ladder.empty()) {
        continue;
      }
      const Buffer* to = nullptr;
      if (recover) {
        for (const auto* cand : ladder) {
          const double scale = c->resistance_ohm > 0 ? cand->resistance_ohm / c->resistance_ohm : 1;
          if (stress_of(*cand, *p, score.time_unit_ps, scale) <= 1
              && drive_cost(*cand, load) - now <= .5 * (slack - std::max(0., *score.wns)) * score.time_unit_ps) {
            to = cand;
            break;
          }
        }
        if (!to) {
          continue;
        }
      } else if (stress > 1) {  // the smallest drive whose estimated load and slew meet the limits, else the strongest
        for (const auto* cand : ladder) {
          const double scale = c->resistance_ohm > 0 ? cand->resistance_ohm / c->resistance_ohm : 1;
          if (stress_of(*cand, *p, score.time_unit_ps, scale) <= 1) {
            to = cand;
            break;
          }
        }
        if (!to) {
          to = *std::min_element(ladder.begin(), ladder.end(), [&](const Buffer* a, const Buffer* b) { return drive_cost(*a, load) < drive_cost(*b, load); });
        }
      } else {  // the smallest that covers the deficit, else the best gain per area among those with half the best gain
        double best = 0;
        for (const auto* cand : ladder) {
          best = std::max(best, now - drive_cost(*cand, load));
        }
        for (const auto* cand : ladder) {
          if (now - drive_cost(*cand, load) >= deficit) {
            to = cand;
            break;
          }
        }
        if (!to && best > 1e-6) {
          double ratio = -1;
          for (const auto* cand : ladder) {
            const double gain = now - drive_cost(*cand, load);
            if (gain >= .5 * best && gain / std::max(cand->area - c->area, 1e-9) > ratio) {
              ratio = gain / std::max(cand->area - c->area, 1e-9);
              to = cand;
            }
          }
        }
        if (!to || now - drive_cost(*to, load) <= 1e-6) {
          continue;
        }
      }
      const double pins = std::max<size_t>(1, pin_count[index]);
      if (recover) {
        const double saved_area = (old_m.width - tech.macros.at(to->name).width) * old_m.height;
        recovery.push_back({name, n, c, to, Pick::Goal::area, saved_area / pins});
      } else {
        const bool electrical = stress > 1;
        auto& pick = (electrical ? picks : setup)
                         .emplace_back(name, n, c, to, electrical ? Pick::Goal::electrical : Pick::Goal::setup, (electrical ? stress : deficit) / pins);
        // A driver can be both electrically stressed and on the limiting path.
        // Give it one slot, ordered by slack and then delay saved per pin.
        if (setup_first && on_worst) {
          if (const double gain = now - drive_cost(*to, load); gain > 0) {
            pick.setup_slack = slack;
            pick.priority = gain / pins;
          }
        }
      }
    }
    const auto shortlist = [](std::vector<Pick>& candidates, size_t limit) {
      const auto keep = std::min(candidates.size(), limit);
      std::partial_sort(candidates.begin(), candidates.begin() + keep, candidates.end(), [](const Pick& a, const Pick& b) {
        return std::tie(a.setup_slack, b.priority, a.instance) < std::tie(b.setup_slack, a.priority, b.instance);
      });
      candidates.resize(keep);
    };
    // The setup quota applies before removing cells refused by an earlier round.
    shortlist(setup, io.max_setup);
    const auto refused = [&](const Pick& p) { return blamed.contains(p.instance); };
    std::erase_if(picks, refused);
    std::erase_if(setup, refused);
    std::erase_if(recovery, refused);
    // As in the timed search, leave up to half the batch for electrical
    // repairs. A full batch of off-path changes can displace every useful
    // setup change, but the opposite can starve load and slew repair.
    if (setup_first) {
      setup.resize(std::min(setup.size(), max_cells - std::min(picks.size(), max_cells / 2)));
      picks.insert(picks.end(), setup.begin(), setup.end());
      setup.clear();
    }
    shortlist(picks, max_cells);
    if (timed) {
      Swap_search search{.masters = masters,
                         .around = [&](const std::string& cell) { return pins_around(nodes.at(cell)); },
                         .max_swaps = max_cells,
                         .max_trials = io.max_trials};
      for (const auto& p : picks) {
        search.electrical.push_back({p.instance, p.to->name});
      }
      picks.clear();
      for (const auto& swap : swaps_on_worst_paths(*options.whatif, search)) {
        const auto node = nodes.at(swap.cell);
        const bool offered = std::ranges::find(search.electrical, swap) != search.electrical.end();
        picks.push_back({swap.cell, node, detail::combinational(node, cells), &cells.at(swap.master),
                         offered ? Pick::Goal::electrical : Pick::Goal::setup});
      }
    } else {
      setup.resize(std::min(setup.size(), max_cells - picks.size()));
      picks.insert(picks.end(), setup.begin(), setup.end());
      shortlist(recovery, max_cells - picks.size());
      picks.insert(picks.end(), recovery.begin(), recovery.end());
    }
    // Two grown cells may not take the same free sites.
    {
      std::vector<Pick> fit;
      for (const auto& p : picks) {
        const auto& comp = routed.components[comp_of.at(p.instance)];
        const auto old_w = std::llround(tech.macros.at(p.from->name).width * routed.dbu);
        const auto new_w = std::llround(tech.macros.at(p.to->name).width * routed.dbu);
        if (!io.grid && new_w > old_w) {
          if (!free_stretch(comp.place.y, comp.place.x + old_w, comp.place.x + new_w)) {
            continue;
          }
          auto& v = rows[comp.place.y];
          v.emplace_back(comp.place.x + old_w, comp.place.x + new_w);
          std::sort(v.begin(), v.end());
        }
        fit.push_back(p);
      }
      picks = std::move(fit);
    }
    report += std::format("{}{{\"round\":{},\"electrical\":{},\"setup\":{},\"area_recovery\":{},\"cells\":{}", round ? "," : "", round,
                          std::ranges::count(picks, Pick::Goal::electrical, &Pick::goal), std::ranges::count(picks, Pick::Goal::setup, &Pick::goal),
                          std::ranges::count(picks, Pick::Goal::area, &Pick::goal), picks.size());
    if (picks.empty()) {
      report += ",\"kept\":false,\"reason\":\"no candidate\"}";
      break;
    }
    // --- which nets each pick touches: its own nets, and the nets with metal near its new footprint
    // footprint of the new master, widened by the spacing of each layer the new cell uses (spacing-aware exclusion)
    struct Change {
      ph::Rect rect;
      size_t pick;
    };
    struct Layer_changes {
      std::vector<Change> shapes;
      double max_height = 0.;
    };
    std::unordered_map<std::string, Layer_changes> changes;
    // Where the new master differs from the old one: its pin and obstruction shapes that no old shape on the same layer
    // covers. Other nets' metal within one pitch of those shapes is routed again with the pick (spacing-aware
    // exclusion); metal next to unchanged geometry stays.
    std::vector<ph::Rect> footprint(picks.size());
    const ph::Signal_metal_rules metal_rules(tech, routed);
    for (size_t i = 0; i < picks.size(); ++i) {
      const auto& p = picks[i];
      const auto& comp = routed.components[comp_of.at(p.instance)];
      const auto& m = tech.macros.at(p.to->name);
      const auto& om = tech.macros.at(p.from->name);
      footprint[i] = {double(comp.place.x), double(comp.place.y), comp.place.x + m.width * routed.dbu, comp.place.y + m.height * routed.dbu};
      // In the local pass, other nets keep their metal. Whole-design verification checks it against the new master.
      // An unsupported spacing rule can cover the entire die, so a halo is unsuitable for deciding what to rip here.
      if (io.grid) {
        continue;
      }
      for (const auto& shape : resize_route_keepouts(tech, metal_rules, om, m, comp.place, routed.dbu)) {
        auto& entry = changes[shape.layer];
        entry.shapes.push_back({shape.rect, i});
        entry.max_height = std::max(entry.max_height, shape.rect.yh - shape.rect.yl);
      }
    }
    for (auto& [layer, entry] : changes) {
      std::ranges::sort(entry.shapes, {}, [](const Change& change) { return change.rect.yl; });
    }
    std::map<std::string, std::set<size_t>> picks_of_net;  // net -> picks that touch it
    std::unordered_map<std::string, size_t> pick_of;
    for (size_t i = 0; i < picks.size(); ++i) {
      pick_of.emplace(picks[i].instance, i);
    }
    std::unordered_map<std::string, const ph::Net*> original_nets;
    for (const auto& net : routed.nets) {
      if (net.use == "POWER" || net.use == "GROUND") {
        continue;
      }
      std::set<size_t> on;
      for (const auto& c : net.connections) {
        if (const auto f = pick_of.find(c.instance.str()); f != pick_of.end()) {
          on.insert(f->second);
        }
      }
      if (!changes.empty() && !net.wires.empty()) {
        try {
          ph::visit_route_geometry(tech, routed, net, [&](const ph::Shape& s) {
            const auto it = changes.find(s.layer);
            if (it == changes.end()) {
              return;
            }
            const auto& entry = it->second;
            // A changed shape touching this wire must start at most one shape height below it.
            const auto first = std::ranges::lower_bound(entry.shapes, s.rect.yl - entry.max_height, {}, [](const Change& change) { return change.rect.yl; });
            for (auto sh = first; sh != entry.shapes.end() && sh->rect.yl < s.rect.yh; ++sh) {
              if (sh->rect.overlaps(s.rect)) {
                on.insert(sh->pick);
              }
            }
          });
        } catch (const std::exception&) {
        }
      }
      if (!on.empty()) {
        picks_of_net[net.name.str()] = std::move(on);
        original_nets.emplace(net.name.str(), &net);
      }
    }
    const auto restore_wires = [&](ph::Floorplan& fp, const std::set<std::string>& restore) {
      for (auto& net : fp.nets) {
        if (restore.contains(net.name.str())) {
          net.wires = original_nets.at(net.name.str())->wires;
        }
      }
    };
    // --- route the batch: new masters, touched nets without wires; the router verifies the whole design
    std::vector<char> active(picks.size(), 1);
    const auto set_masters = [&](ph::Floorplan& f) {
      for (size_t i = 0; i < picks.size(); ++i) {
        auto& comp = f.components[comp_of.at(picks[i].instance)];
        const auto* m = active[i] ? picks[i].to : picks[i].from;
        comp.macro = m->name;
        comp.place.width = std::llround(tech.macros.at(m->name).width * f.dbu);
      }
    };
    const auto write_list = [&](const std::string& path, const std::set<std::string>& names) {
      std::ofstream f(path);
      for (const auto& name : names) {
        f << name << '\n';
      }
    };
    std::set<std::string> touched;
    for (const auto& [net, on] : picks_of_net) {
      if (std::any_of(on.begin(), on.end(), [&](size_t i) { return active[i]; })) {
        touched.insert(net);
      }
    }
    std::filesystem::create_directories(io.dir);
    // Findings a route introduces: per (kind, nets), more than the baseline had.
    const auto key_of = [](const Verify_record& f) {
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
      return std::pair{key, names};
    };
    std::map<std::string, int64_t> base_count;
    for (const auto& f : baseline) {
      ++base_count[key_of(f).first];
    }
    const auto resize_tiles = [&] {
      std::set<int> tiles;
      for (size_t i = 0; i < picks.size(); ++i) {
        if (active[i]) {
          const auto& at = routed.components[comp_of.at(picks[i].instance)].place;
          const auto& m = tech.macros.at(picks[i].from->name);
          tiles.insert(io.grid->gcell_of(at.x + std::llround(m.width * routed.dbu / 2), at.y + std::llround(m.height * routed.dbu / 2)));
        }
      }
      return tiles;
    };
    const auto new_findings = [&](const std::vector<Verify_record>& now) {
      std::map<std::string, int64_t> seen;
      std::vector<Verify_record> fresh;
      for (const auto& f : now) {
        const auto k = key_of(f).first;
        if (++seen[k] > (base_count.contains(k) ? base_count.at(k) : 0)) {
          fresh.push_back(f);
        }
      }
      return fresh;
    };
    // A new finding blames the picks of its nets; a finding on fixed metal only blames the picks whose zone holds it.
    const auto blame = [&](const std::vector<Verify_record>& fresh, std::set<size_t>& bad) {
      for (const auto& f : fresh) {
        bool named = false;
        for (const auto& n : key_of(f).second) {
          if (const auto on = picks_of_net.find(n); on != picks_of_net.end()) {
            for (const auto i : on->second) {
              if (active[i]) {
                bad.insert(i);
                named = true;
              }
            }
          }
        }
        if (!named) {
          const ph::Rect box{double(f.xl), double(f.yl), double(f.xh), double(f.yh)};
          for (size_t i = 0; i < picks.size(); ++i) {
            const auto& r = footprint[i];
            if (active[i] && ph::Rect{r.xl - 1, r.yl - 1, r.xh + 1, r.yh + 1}.overlaps(box)) {
              bad.insert(i);
            }
          }
        }
      }
    };
    // A pick shares the fate of every pick on its nets.
    const auto close_over_nets = [&](std::set<size_t>& bad) {
      for (bool grew = true; grew;) {
        grew = false;
        for (const auto& [net, on] : picks_of_net) {
          if (std::any_of(on.begin(), on.end(), [&](size_t i) { return bad.contains(i); })) {
            for (const auto i : on) {
              grew |= active[i] && bad.insert(i).second;
            }
          }
        }
      }
    };
    std::vector<Verify_record> fresh;
    ph::Floorplan result;
    size_t route_calls = 0, reverted = 0;
    try {
      const auto only = io.dir + std::format("/post_size_{}.nets", round);
      const auto def = io.dir + std::format("/post_size_{}.def", round);
      std::set<std::string> repair;
      auto frame = routed;
      set_masters(frame);
      if (io.grid) {
        // A long net must keep its external tracks. Check its original pin landings before paying for a router call.
        // Short disconnected nets can be rerouted entirely within the selected cells' tiles.
        const ph::Route_components components(frame);
        const auto tiles = resize_tiles();
        for (const auto& net : frame.nets) {
          const auto on = picks_of_net.find(net.name.str());
          if (on == picks_of_net.end() || net.wires.empty() || ph::check_route_connectivity(tech, frame, net, &components).connected) {
            continue;
          }
          bool contained = true;
          ph::visit_route_geometry(tech, frame, net, [&](const ph::Shape& shape) { contained &= inside_tiles(shape.rect, *io.grid, tiles); });
          if (contained) {
            repair.insert(net.name.str());
          } else {
            for (const auto i : on->second) {
              if (active[i]) {
                active[i] = 0;
                ++reverted;
                blamed.insert(picks[i].instance);
              }
            }
          }
        }
        if (std::none_of(active.begin(), active.end(), [](auto a) { return a != 0; })) {
          report += ",\"kept\":false,\"route_calls\":0,\"reason\":\"pin access requires external metal\"}";
          continue;
        }
        std::erase_if(repair, [&](const std::string& n) {
          return std::ranges::none_of(picks_of_net.at(n), [&](size_t i) { return active[i] != 0; });
        });
        if (reverted) {
          set_masters(frame);
        }
      } else {
        repair = touched;
      }
      if (!repair.empty()) {
        for (auto& net : frame.nets) {
          if (repair.contains(net.name.str())) {
            net.wires.clear();
          }
        }
      }
      write_list(only, repair);
      auto check = io.route(std::move(frame), only, def);
      ++route_calls;
      result = check.take_floorplan(def);
      fresh = new_findings(check.findings);
      // Partial acceptance: the picks blamed by a new finding (an unrouted net is a "no-wires" finding) go back to
      // their old master, and their nets get their old wires back.
      std::set<size_t> bad;
      blame(fresh, bad);
      if (io.grid) {
        const auto changed_tiles = resize_tiles();
        for (const auto& net : result.nets) {
          const auto on = picks_of_net.find(net.name.str());
          if (on == picks_of_net.end()) {
            continue;
          }
          const auto original = original_nets.find(net.name.str());
          if (original == original_nets.end() || net.wires == original->second->wires) {
            continue;
          }
          if (!local_net(tech, routed, *original->second, result, net, *io.grid, changed_tiles)) {
            bad.insert(on->second.begin(), on->second.end());
          }
        }
      }
      close_over_nets(bad);
      if (!bad.empty() && bad.size() < static_cast<size_t>(std::count(active.begin(), active.end(), 1))) {
        for (const auto i : bad) {
          active[i] = 0;
          blamed.insert(picks[i].instance);
          ++reverted;
        }
        std::set<std::string> back;  // nets of reverted picks that no kept pick touches
        for (const auto& [net, on] : picks_of_net) {
          if (std::none_of(on.begin(), on.end(), [&](size_t i) { return active[i]; })) {
            back.insert(net);
          }
        }
        auto repaired = result;
        set_masters(repaired);
        restore_wires(repaired, back);
        // verify the restored frame (an empty net list routes nothing); where an old wire now meets new metal, that net
        // is routed again on the restored masters
        const auto vlist = io.dir + std::format("/post_size_{}r.nets", round);
        const auto vdef = io.dir + std::format("/post_size_{}r.def", round);
        write_list(vlist, {});
        check = io.route(repaired, vlist, vdef);
        ++route_calls;
        fresh = new_findings(check.findings);
        // Where a restored (known good) old wire meets the new metal of a kept cell's net, the kept net yields: its new
        // wires are ripped and it is routed again around the restored ones. A restored net that meets anything else, and
        // a kept net left with a finding of its own, is routed again itself.
        const auto kept_net = [&](const std::string& n) {
          const auto on = picks_of_net.find(n);
          return on != picks_of_net.end() && !back.contains(n) && std::any_of(on->second.begin(), on->second.end(), [&](size_t i) { return active[i]; });
        };
        std::set<std::string> rip;
        for (const auto& f : fresh) {
          const auto names = key_of(f).second;
          std::vector<std::string> kept, restored;
          for (const auto& n : names) {
            if (kept_net(n)) {
              kept.push_back(n);
            } else if (back.contains(n)) {
              restored.push_back(n);
            }
          }
          rip.insert(kept.begin(), kept.end());
          if (kept.empty()) {
            rip.insert(restored.begin(), restored.end());
          }
        }
        if (!io.grid && !rip.empty()) {
          write_list(vlist, rip);
          for (auto& net : repaired.nets) {
            if (rip.contains(net.name.str())) {
              net.wires.clear();
            }
          }
          check = io.route(std::move(repaired), vlist, vdef);
          ++route_calls;
          fresh = new_findings(check.findings);
          if (!fresh.empty()) {
            // the cells of what is still failing go back too, with their nets' old wires; one last verify decides
            std::set<size_t> worse;
            blame(fresh, worse);
            close_over_nets(worse);
            if (!worse.empty() && worse.size() < static_cast<size_t>(std::count(active.begin(), active.end(), 1))) {
              for (const auto i : worse) {
                active[i] = 0;
                blamed.insert(picks[i].instance);
                ++reverted;
              }
              std::set<std::string> back2;
              for (const auto& [net, on] : picks_of_net) {
                if (!back.contains(net) && std::none_of(on.begin(), on.end(), [&](size_t i) { return active[i]; })) {
                  back2.insert(net);
                }
              }
              auto again = check.take_floorplan(vdef);
              set_masters(again);
              restore_wires(again, back2);
              write_list(vlist, {});
              check = io.route(std::move(again), vlist, vdef);
              ++route_calls;
              fresh = new_findings(check.findings);
            }
          }
        }
        result = check.take_floorplan(vdef);
      }
    } catch (const std::exception& e) {
      report += std::format(",\"kept\":false,\"reason\":\"route: {}\"}}", e.what());
      continue;
    }
    {  // the round's DEFs are read back; only the accepted frame is written again below
      std::error_code ec;
      std::filesystem::remove(io.dir + std::format("/post_size_{}.def", round), ec);
      std::filesystem::remove(io.dir + std::format("/post_size_{}r.def", round), ec);
    }
    const size_t was_unrouted = unrouted(routed), is_unrouted = unrouted(result);
    const auto kept_picks = std::count(active.begin(), active.end(), 1);
    auto delta = route_wire_delta(routed, result);
    if (!delta) {
      report += R"(,"route_error":"signal net lost or disconnected","kept":false})";
      for (const auto& pick : picks) {
        blamed.insert(pick.instance);
      }
      continue;
    }
    const auto& changed_wires = *delta;
    const auto direct = touched.size();
    touched.insert(changed_wires.begin(), changed_wires.end());
    report += std::format(R"(,"nets_displaced":{})", touched.size() - direct);
    const bool local = !io.grid || local_reroute(tech, routed, result, *io.grid, resize_tiles(), touched);
    const bool route_ok = local && is_unrouted <= was_unrouted && fresh.empty();
    double delta_area = 0;
    unsigned down = 0;
    std::map<Name, size_t> updated;
    for (size_t i = 0; i < picks.size(); ++i) {
      if (active[i]) {
        const auto& m = tech.macros.at(picks[i].to->name);
        updated.emplace(picks[i].instance, i);
        const auto difference = (m.width - tech.macros.at(picks[i].from->name).width) * m.height;
        delta_area += difference;
        down += difference < 0;
      }
    }
    report += std::format(",\"local_reroute\":{},\"downsized\":{},\"delta_area_um2\":{}", local, down, delta_area);
    report += std::format(
        ",\"route_calls\":{},\"kept_cells\":{},\"reverted_cells\":{},\"nets_touched\":{},\"nets_rerouted\":{},\"unrouted_before\":{},"
        "\"unrouted_after\":{},\"new_findings\":{}",
        route_calls, kept_picks, reverted, touched.size(), changed_wires.size(), was_unrouted, is_unrouted, fresh.size());
    if (!route_ok || !kept_picks) {
      for (const auto& pick : picks) {
        blamed.insert(pick.instance);
      }
      report += ",\"kept\":false}";
      continue;
    }
    // A master swap can move a pin landing even when its net keeps all its original metal.
    auto extract = touched;
    auto saved_rc = placed.parasitics;
    auto rc = std::make_shared<ph::Parasitics>(*placed.parasitics);
    for (auto& c : rc->cells) {
      if (auto it = updated.find(c.name); it != updated.end()) {
        c.master = picks[it->second].to->name;
        c.width = std::llround(tech.macros.at(c.master).width * routed.dbu);
      }
    }
    std::string extract_error;
    Trial_rcx_result extraction;
    if (io.extract_rcx) {
      extraction = io.extract_rcx(result, *rc, touched);
      if (!extraction.comparable) {
        extract_error = "incomplete trial RCX";
      }
      report += std::format(R"(,"trial_rc":"{}")", rc->identity);
    } else {
      std::unordered_map<std::string, size_t> net_of_pin;
      for (size_t i = 0; i < rc->nets.size(); ++i) {
        for (const auto& node : rc->nets[i].nodes) {
          if (!node.pin.empty()) {
            net_of_pin.emplace(node.pin.str(), i);
          }
        }
      }
      std::optional<Route_tracks> tracks;
      if (!io.model.coupling_ff_um.empty()) {
        tracks = route_tracks(tech, result);
        if (!changed_wires.empty()) {
          add_coupled_neighbors(tech, routed, route_tracks(tech, routed), changed_wires, extract);
          add_coupled_neighbors(tech, result, *tracks, changed_wires, extract);
        }
      }
      {
        const ph::Route_components components(result);
        for (const auto& net : result.nets) {
          if (!extract.contains(net.name.str()) || net.wires.empty()) {
            continue;
          }
          size_t idx = SIZE_MAX;
          for (const auto& c : net.connections) {
            if (const auto f = net_of_pin.find(ph::connection_label(c)); f != net_of_pin.end()) {
              idx = f->second;
              break;
            }
          }
          if (idx == SIZE_MAX) {
            continue;
          }
          try {
            const auto pins = derive_route_pins(tech, result, net, &components);
            rc->nets[idx] = routed_rc(tech, result, net, rc->nets[idx].driver.str(), pins, io.model, &components, nullptr, tracks ? &*tracks : nullptr);
          } catch (const std::exception& e) {
            extract_error = net.name.str() + ": " + e.what();
            break;
          }
        }
      }
    }
    report += std::format(R"(,"coupled_neighbors":{},"full_extraction":{})", extract.size() - touched.size(), bool(io.extract_rcx));
    Timing_feedback after;
    const bool trial = extract_error.empty();
    if (trial) {
      for (size_t i = 0; i < picks.size(); ++i) {
        if (active[i]) {
          detail::change_master(picks[i].node, *picks[i].from, *picks[i].to);
        }
      }
      placed.parasitics = rc;
      try {
        after = evaluate(placed);
      } catch (const std::exception& e) {
        extract_error = e.what();
      }
    }
    // With trials, smaller differences than a ten-thousandth of the clock period that the design reaches are noise.
    const double eps = timed ? std::max(1e-6, 1e-4 * (period - score.wns.value_or(0))) : 1e-6;
    const bool wns_up = after.wns && score.wns && *after.wns > *score.wns + eps;
    const bool wns_same = after.wns && score.wns && std::abs(*after.wns - *score.wns) <= eps;
    const bool tns_up = after.tns && score.tns && *after.tns > *score.tns + eps;
    const bool check_period = io.grid && score.period_limit.has_value();
    const double period_gain = check_period && after.period_limit ? score.period_limit->needed_ps - after.period_limit->needed_ps : 0;
    const bool period_ok = !check_period || (after.period_limit && period_gain >= -eps * score.time_unit_ps);
    // Permit a faster clock at unchanged WNS. A period gain alone may
    // neither make the other paths worse in total nor spend hold slack.
    const bool period_win = wns_same && period_gain > eps * score.time_unit_ps && after.tns && score.tns && *after.tns + eps >= *score.tns;
    const bool area_win = io.grid && wns_same && after.tns && score.tns && *after.tns + eps >= *score.tns && delta_area < -eps;
    const auto hold_ok = [&] {
      if (!io.grid || !score.hold_wns) {
        return true;
      }
      if (!after.hold_wns) {
        return false;
      }
      const double was = std::min(io.hold_target_ps / score.time_unit_ps, *score.hold_wns);
      // With trials, a hold that is short already may lose a quarter of what the setup gains, as in size_worst_paths: another master
      // moves its pins a little.
      return *after.hold_wns + eps >= was || score.trades_hold_for_gain(after)
             || (timed && wns_up && 4 * (was - *after.hold_wns) <= *after.wns - *score.wns && (was < 0 || *after.hold_wns >= 0));
    };
    constexpr double kWorthGrowth = 1e-4;  // of the critical path delay
    const bool worth_growth = !io.grid || timed || delta_area <= eps || (wns_up && after.gained_setup(score, kWorthGrowth))
                              || (period_win && period_gain >= kWorthGrowth * score.period_limit->needed_ps);
    const bool preserves_total = !options.local_sizing || !score.tns || (after.tns && *after.tns + eps >= *score.tns);
    const bool keep = preserves_total && period_ok && worth_growth && hold_ok() && extract_error.empty() && !score.lost_clock(after)
                      && after.violations <= score.violations && (wns_up || (wns_same && tns_up) || period_win || area_win);
    if (trial && extract_error.empty()) {
      if (check_period && after.period_limit) {
        report += std::format(",\"period_before_ps\":{},\"period_after_ps\":{}", score.period_limit->needed_ps, after.period_limit->needed_ps);
      }
      report += std::format(",\"wns_before\":{},\"wns_after\":{},\"tns_before\":{},\"tns_after\":{},\"violations_before\":{},\"violations_after\":{}",
                            score.wns.value_or(0) * score.time_unit_ps, after.wns.value_or(0) * after.time_unit_ps, score.tns.value_or(0) * score.time_unit_ps,
                            after.tns.value_or(0) * after.time_unit_ps, score.violations, after.violations);
      if (score.hold_wns && after.hold_wns) {
        report += std::format(",\"hold_wns_before\":{},\"hold_wns_after\":{}", *score.hold_wns * score.time_unit_ps, *after.hold_wns * after.time_unit_ps);
      }
    } else if (!extract_error.empty()) {
      report += std::format(",\"extract_error\":\"{}\"", json_util::escape(extract_error));
    }
    report += std::format(",\"kept\":{}}}", keep);
    if (keep) {
      // Changes that came back leave room for others, else a round of trials that gained next to nothing was the last.
      const bool more = !timed || reverted || *after.wns - *score.wns > 10 * eps;
      routed = std::move(result);
      score = std::move(after);
      out.changed = true;
      out.routed_def = io.dir + "/post_size_kept.def";
      for (const auto& pick : picks) {
        tried.insert(pick.instance);
      }
      for (auto& c : placed.floorplan.components) {
        if (const auto it = updated.find(c.name); it != updated.end()) {
          auto& pick = picks[it->second];
          c.macro = pick.to->name;
          c.place.width = std::llround(tech.macros.at(pick.to->name).width * placed.floorplan.dbu);
          pick.node.attr(attrs::place).set(c.place);
        }
      }
      if (!more) {
        break;
      }
      max_cells = io.max_cells;
    } else {
      for (size_t i = 0; i < picks.size(); ++i) {  // netlist and RC back; the frame copy is dropped
        if (trial && active[i]) {
          detail::change_master(picks[i].node, *picks[i].to, *picks[i].from);
        }
        if (!timed) {
          blamed.insert(picks[i].instance);  // a refused cell is not proposed again
        }
      }
      placed.parasitics = saved_rc;
      if (extraction.rollback_rcx) {
        extraction.rollback_rcx();
      }
      if (timed) {
        // Each change helped the timer on top of those before it: try the first half of them. The timer has to stand on the design again.
        max_cells = size_t(kept_picks) / 2;
        if (trial && max_cells && round + 1 < io.rounds) {
          evaluate(placed);
        }
      }
    }
  }
  if (out.changed) {
    ph::write_def(routed, out.routed_def);
  }
  report += "]}";
  out.report = report;
  out.routed = std::move(routed);
  out.timing = std::move(score);
  return out;
}
}  // namespace livehd::placement
