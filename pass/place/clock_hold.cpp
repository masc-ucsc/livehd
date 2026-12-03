// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_hold.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <set>

#include "core/hash_util.hpp"
#include "row_occupancy.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
bool editable(const physical::Net& net) {
  return net.wires.empty() && net.use != "CLOCK" && net.use != "POWER" && net.use != "GROUND";
}

bool better(const Hold_candidate& a, const Hold_candidate& b) {
  return std::tuple{-a.gain_per_area, a.worst_hold, a.area, a.net, std::string_view(a.driver->master)}
         < std::tuple{-b.gain_per_area, b.worst_hold, b.area, b.net, std::string_view(b.driver->master)};
}
}  // namespace

void reserve_hold_pin_access(std::vector<Row_gaps>& rows, const Satlegalize_route_grid& grid) {
  if (!grid.bins_x || !grid.bins_y || size_t(grid.bins_x) * grid.bins_y != grid.pin_utilization.size()
      || !(grid.bounds.xh > grid.bounds.xl) || !(grid.bounds.yh > grid.bounds.yl)) {
    throw std::invalid_argument("invalid pin access grid for hold repair");
  }
  const double dx = (grid.bounds.xh - grid.bounds.xl) / grid.bins_x;
  const double dy = (grid.bounds.yh - grid.bounds.yl) / grid.bins_y;
  for (unsigned x = 0; x < grid.bins_x; ++x) {
    for (unsigned y = 0; y < grid.bins_y; ++y) {
      const double utilization = grid.pin_utilization[size_t(x) * grid.bins_y + y];
      if (!std::isfinite(utilization) || utilization < 0) {
        throw std::invalid_argument("invalid hold pin utilization");
      }
      if (utilization < 1) {
        continue;
      }
      reserve_gaps(
          rows,
          {grid.bounds.xl + dx * x, grid.bounds.yl + dy * y, grid.bounds.xl + dx * (x + 1), grid.bounds.yl + dy * (y + 1)});
    }
  }
}

std::vector<Hold_candidate> rank_hold_delays(const physical::Floorplan& fp, const physical::Technology& tech,
                                             const Hold_repair_options& options, const Endpoint_hold& hold, double remaining_area,
                                             const Endpoint_hold* setup, const std::set<std::pair<size_t, std::string>>& rejected) {
  std::map<Name, Name> masters;
  for (const auto& c : fp.components) {
    masters.emplace(c.name, c.macro);
  }
  std::set<Name> outputs;
  for (const auto& t : fp.terminals) {
    if (t.direction == "OUTPUT") {
      outputs.emplace(t.name);
    }
  }
  std::vector<Hold_candidate> choices;
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    const auto& net = fp.nets[i];
    if (!editable(net)) {
      continue;
    }
    double              cap = 0;
    std::vector<double> deficits;
    double              worst = 0;
    for (const auto& pin : net.connections) {
      const auto it = hold.find(Pin_label(pin.instance, pin.pin));
      if (it == hold.end() || it->second >= 0) {
        continue;
      }
      if (pin.instance == "PIN") {
        if (!outputs.contains(pin.pin)) {
          continue;
        }
      } else {
        const auto& master = masters.at(pin.instance);
        if (tech.macros.at(master).pins.at(pin.pin).direction != "INPUT") {
          continue;
        }
        const auto cell = options.timing.cells.find(master);
        if (cell != options.timing.cells.end()) {
          const auto load = cell->second.pins.find(pin.pin);
          if (load != cell->second.pins.end()) {
            cap += std::max(load->second.capacitance_ff[0].value_or(0), load->second.capacitance_ff[1].value_or(0));
          }
        }
      }
      const auto   headroom = setup ? setup->find(it->first) : hold.end();
      const double credit
          = setup && headroom != setup->end() ? std::min<double>(-it->second, std::max(0.f, headroom->second)) : -it->second;
      worst = std::min<double>(worst, it->second);
      deficits.push_back(credit);
    }
    if (deficits.empty()) {
      continue;
    }
    std::vector<Hold_candidate> on_net;
    for (const auto* driver : options.drivers) {
      if (rejected.contains({i, driver->master})) {
        continue;
      }
      const auto&  macro = tech.macros.at(driver->master);
      const double area  = macro.width * macro.height;
      if (area <= 0 || area > remaining_area + 1e-12 || (driver->max_load_ff > 0 && cap > driver->max_load_ff)
          || (driver->max_fanout && deficits.size() > driver->max_fanout)) {
        continue;
      }
      // Rank by the faster transition. The acceptance pass times the actual
      // legalized cell and its wires across the design's timing corners.
      double delay = driver->intrinsic_ps + .001 * driver->resistance_ohm * cap;
      if (!driver->arcs.empty()) {
        delay = std::numeric_limits<double>::infinity();
        for (const auto& arc : driver->arcs) {
          delay = std::min(delay, arc.delay.lookup({driver->reference_slew_ps, cap}));
        }
      }
      double gain = 0;
      for (double deficit : deficits) {
        gain += std::clamp(delay, 0., deficit);
      }
      if (gain > 0) {
        on_net.push_back({i, driver, gain / area, worst, area});
      }
    }
    // Keep an alternative master on each net so a site or timing rejection
    // can still be repaired. Bound the number of full STA evaluations per edit.
    const auto end = on_net.begin() + std::min<size_t>(2, on_net.size());
    std::ranges::partial_sort(on_net, end, better);
    for (auto it = on_net.begin(); it != end; ++it) {
      const auto pos = std::ranges::lower_bound(choices, *it, better);
      if (choices.size() < 6 || pos != choices.end()) {
        choices.insert(pos, *it);
        if (choices.size() > 6) {
          choices.pop_back();
        }
      }
    }
  }
  return choices;
}

Hold_fp_index::Hold_fp_index(const physical::Floorplan& fp) {
  component.reserve(fp.components.size());
  for (size_t i = 0; i < fp.components.size(); ++i) {
    component.emplace(fp.components[i].name.view(), i);  // the first of a repeated name, as a map built in order keeps
  }
  taken.reserve(fp.nets.size() + fp.special_nets.size() + fp.terminals.size());
  for (const auto& n : fp.nets) {
    taken.insert(n.name.view());
  }
  for (const auto& n : fp.special_nets) {
    taken.insert(n.name.view());
  }
  for (const auto& t : fp.terminals) {
    taken.insert(t.name);
  }
}
std::optional<Hold_delay> plan_hold_delay(const physical::Floorplan& fp, const physical::Technology& tech,
                                          const pcrs::Clock_driver& buffer, const Endpoint_hold& hold, size_t index,
                                          const std::vector<Row_gaps>* rows, unsigned padding_sites,
                                          const Hold_fp_index* fp_index) {
  if (fp.rows.empty() || index >= fp.nets.size()) {
    return {};
  }
  const auto& net = fp.nets[index];
  if (!editable(net)) {
    return {};
  }
  const auto& master = tech.macros.at(buffer.master);
  const auto  width = std::llround(master.width * fp.dbu), height = std::llround(master.height * fp.dbu);
  if (width <= 0 || height <= 0) {
    return {};
  }
  Hold_delay edit{
      {{}, buffer.master, {}},
      buffer.input,
      buffer.output,
      net.name.str(),
      {},
      index,
      {},
      master.width * master.height
  };
  std::map<std::string_view, const physical::Component*> cells;
  if (!fp_index) {
    for (const auto& c : fp.components) {
      cells.emplace(c.name.view(), &c);
    }
  }
  const auto cell_of = [&](std::string_view name) -> const physical::Component& {
    return fp_index ? fp.components.at(fp_index->component.at(name)) : *cells.at(name);
  };
  const auto cell_named
      = [&](std::string_view name) { return fp_index ? fp_index->component.contains(name) : cells.contains(name); };
  double cx = 0, cy = 0;
  for (const auto& pin : net.connections) {
    const auto it = hold.find(Pin_label(pin.instance, pin.pin));
    if (it == hold.end() || it->second >= 0) {
      continue;
    }
    if (pin.instance == "PIN") {
      const auto port = std::ranges::find(fp.terminals, pin.pin.view(), &physical::Terminal::name);
      if (port == fp.terminals.end() || port->direction != "OUTPUT") {
        continue;
      }
      cx += port->x;
      cy += port->y;
    } else {
      const auto& c = cell_of(pin.instance.view());
      const auto& m = tech.macros.at(c.macro);
      if (m.pins.at(pin.pin).direction != "INPUT") {
        continue;
      }
      const auto off  = placement_pin_offset(m, pin.pin, c.place.orientation, fp.dbu);
      cx             += c.place.x + off.first;
      cy             += c.place.y + off.second;
    }
    edit.sinks.push_back(pin);
  }
  if (edit.sinks.empty()) {
    return {};
  }
  cx = cx / edit.sinks.size() - width / 2.;
  cy = cy / edit.sinks.size() - height / 2.;
  std::vector<Row_gaps> local;
  if (!rows) {
    local = unoccupied_rows(tech, fp, padding_sites);
    rows  = &local;
  }
  auto site = closest_free_site(fp, *rows, master, cx, cy, padding_sites);
  if (!site) {
    return {};
  }
  edit.cell.place = *site;
  struct Box {
    double xl = std::numeric_limits<double>::infinity(), yl = xl, xh = -xl, yh = -xl;
    void   add(double x, double y) {
      xl = std::min(xl, x);
      yl = std::min(yl, y);
      xh = std::max(xh, x);
      yh = std::max(yh, y);
    }
    double hpwl() const { return xh - xl + yh - yl; }
  };
  const auto hpwl_offset
      = [&](const physical::Macro& m, const Name& pin, physical::Orientation orient) -> std::pair<double, double> {
    if (!m.pins.at(pin).shapes.empty()) {
      return placement_pin_offset(m, pin, orient, fp.dbu);
    }
    // Abstract LEF pins can omit shapes. In that case HPWL uses the cell centre.
    Ann_place origin(0, 0, 0, 0);
    origin.orientation = orient;
    const auto rect
        = physical::placed_rect(m, origin, fp.dbu, {-m.origin_x, -m.origin_y, m.width - m.origin_x, m.height - m.origin_y});
    return {(rect.xl + rect.xh) * .5, (rect.yl + rect.yh) * .5};
  };
  Box before, source, output;
  for (const auto& pin : net.connections) {
    double x, y;
    if (pin.instance == "PIN") {
      auto port = std::ranges::find(fp.terminals, pin.pin, &physical::Terminal::name);
      if (port == fp.terminals.end()) {
        throw std::invalid_argument("unknown hold net terminal " + pin.pin.str());
      }
      x = port->x;
      y = port->y;
    } else {
      const auto& c       = cell_of(pin.instance.view());
      const auto [dx, dy] = hpwl_offset(tech.macros.at(c.macro), pin.pin, c.place.orientation);
      x                   = c.place.x + dx;
      y                   = c.place.y + dy;
    }
    before.add(x, y);
    (std::ranges::find(edit.sinks, pin) == edit.sinks.end() ? source : output).add(x, y);
  }
  const auto add_delay_pin = [&](Box& box, const std::string& pin) {
    const auto [dx, dy] = hpwl_offset(master, pin, site->orientation);
    box.add(site->x + dx, site->y + dy);
  };
  add_delay_pin(source, buffer.input);
  add_delay_pin(output, buffer.output);
  edit.hpwl_delta_um = (source.hpwl() + output.hpwl() - before.hpwl()) / fp.dbu;
  const auto base    = std::format("__pcrs_hold_{:016x}", hash_util::fnv1a64(net.name.view()));
  for (unsigned i = 0;; ++i) {
    const auto name    = i ? base + "_" + std::to_string(i) : base;
    auto       new_net = name + "_" + edit.output;
    const auto named   = [&](const auto& item) { return item.name == new_net; };
    if (fp_index ? !cell_named(name) && !fp_index->taken.contains(new_net)
                 : !cell_named(name) && std::ranges::none_of(fp.nets, named) && std::ranges::none_of(fp.special_nets, named)
                       && std::ranges::none_of(fp.terminals, named)) {
      edit.cell.name = name;
      edit.new_net   = std::move(new_net);
      return edit;
    }
  }
}
double hold_setup_floor(const Endpoint_hold& setup, double target_ps) {
  double wns = std::numeric_limits<double>::infinity();
  for (const auto& [pin, slack] : setup) {
    wns = std::min<double>(wns, slack);
  }
  return std::isfinite(wns) ? std::max(target_ps, wns) : target_ps;
}

double hold_driver_delay_ps(const pcrs::Clock_driver& driver, double load_ff) {
  if (driver.arcs.empty()) {
    return driver.intrinsic_ps + .001 * driver.resistance_ohm * load_ff;
  }
  double delay = std::numeric_limits<double>::infinity();
  for (const auto& arc : driver.arcs) {
    delay = std::min(delay, arc.delay.lookup({driver.reference_slew_ps, load_ff}));
  }
  return delay;
}

std::vector<Hold_batch_target> plan_hold_batch(const physical::Floorplan& fp, const physical::Technology& tech,
                                               const Hold_repair_options& options, const Endpoint_hold& hold,
                                               const Endpoint_hold& setup, double remaining_area,
                                               const std::set<Pin_label>& blocked, const Endpoint_hold* pin_setup) {
  constexpr unsigned max_depth = 3, max_cone = 64, max_chain = 4, max_net_sinks = 16;
  struct Want {
    double need, budget, hold;
  };
  std::map<Pin_label, Want> want;
  const double              floor = hold_setup_floor(setup, options.target_ps);
  for (const auto& [pin, h] : hold) {
    if (h >= options.target_ps || blocked.contains(pin)) {
      continue;
    }
    // budget: the endpoint's own setup slack above the floor (a chain right in front of it); a shared chain upstream
    // is bounded by the slack of the pins it delays instead.
    const auto s = setup.find(pin);
    want.emplace(pin, Want{options.target_ps - h, s == setup.end() ? 0. : s->second - floor, h});
  }
  // Setup slack of the paths through a pin: the per-pin slack when timed, else an endpoint's own slack.
  const auto through = [&](const Pin_label& pin) -> std::optional<double> {
    if (pin_setup) {
      if (const auto it = pin_setup->find(pin); it != pin_setup->end()) {
        return it->second;
      }
    }
    if (const auto it = setup.find(pin); it != setup.end()) {
      return it->second;
    }
    return {};
  };
  if (want.empty() || options.drivers.empty()) {
    return {};
  }
  std::map<std::string_view, const physical::Component*> cells;
  for (const auto& c : fp.components) {
    cells.emplace(c.name.view(), &c);
  }
  std::set<Name> outputs;
  for (const auto& t : fp.terminals) {
    if (t.direction == "OUTPUT") {
      outputs.emplace(t.name);
    }
  }
  const auto macro_of = [&](const physical::Connection& c) -> const physical::Macro* {
    const auto it = cells.find(c.instance.view());
    if (it == cells.end()) {
      return nullptr;
    }
    const auto m = tech.macros.find(it->second->macro);
    return m == tech.macros.end() ? nullptr : &m->second;
  };
  const auto direction = [&](const physical::Connection& c) -> std::string {
    if (c.instance == "PIN") {
      return outputs.contains(c.pin) ? "INPUT" : "OUTPUT";  // a design output port is a load of its net
    }
    const auto* m = macro_of(c);
    if (!m) {
      return {};
    }
    const auto p = m->pins.find(c.pin);
    return p == m->pins.end() ? std::string{} : std::string(p->second.direction);
  };
  const auto input_cap = [&](const physical::Connection& c) {
    if (c.instance == "PIN") {
      return 0.;
    }
    const auto it = cells.find(c.instance.view());
    if (it == cells.end()) {
      return 0.;
    }
    const auto cell = options.timing.cells.find(it->second->macro);
    if (cell == options.timing.cells.end()) {
      return 0.;
    }
    const auto pin = cell->second.pins.find(c.pin);
    if (pin == cell->second.pins.end()) {
      return 0.;
    }
    return std::max(pin->second.capacitance_ff[0].value_or(0), pin->second.capacitance_ff[1].value_or(0));
  };
  // The net each cell output drives, to follow a cone forward.
  std::map<Pin_label, size_t> net_of_output;
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    for (const auto& c : fp.nets[i].connections) {
      if (c.instance != "PIN" && direction(c) == "OUTPUT") {
        net_of_output.emplace(Pin_label(c.instance, c.pin), i);
      }
    }
  }
  // A cell the cone may pass: one output and no input that is a timing endpoint (flops, latches and clock gates have one).
  const auto pass_through = [&](const physical::Connection& c) -> std::optional<size_t> {
    const auto* m = macro_of(c);
    if (!m) {
      return {};
    }
    std::optional<Name> output;
    for (const auto& [name, pin] : m->pins) {
      if (pin.direction == "OUTPUT") {
        if (output) {
          return {};
        }
        output = name;
      } else if (pin.direction == "INPUT" && hold.contains(Pin_label(c.instance, name))) {
        return {};
      }
    }
    if (!output) {
      return {};
    }
    const auto net = net_of_output.find(Pin_label(c.instance, *output));
    if (net == net_of_output.end()) {
      return {};
    }
    return net->second;
  };
  // Every endpoint behind `net` within max_depth cell levels, or nothing when the cone reaches anything else.
  const auto cone = [&](size_t net) {
    std::vector<Pin_label>                   found;
    std::vector<std::pair<size_t, unsigned>> stack{
        {net, 0}
    };
    std::set<size_t> seen{net};
    while (!stack.empty()) {
      const auto [n, depth] = stack.back();
      stack.pop_back();
      if (!editable(fp.nets[n])) {
        return std::vector<Pin_label>{};
      }
      for (const auto& c : fp.nets[n].connections) {
        if (direction(c) != "INPUT") {
          continue;
        }
        const Pin_label label(c.instance, c.pin);
        if (hold.contains(label)) {
          if (!want.contains(label)) {
            return std::vector<Pin_label>{};
          }
          found.push_back(label);
          if (found.size() > max_cone) {
            return std::vector<Pin_label>{};
          }
          continue;
        }
        const auto next = c.instance == "PIN" || depth + 1 > max_depth ? std::nullopt : pass_through(c);
        if (!next) {
          return std::vector<Pin_label>{};
        }
        if (seen.insert(*next).second) {
          stack.push_back({*next, depth + 1});
        }
      }
    }
    std::ranges::sort(found);
    found.erase(std::unique(found.begin(), found.end()), found.end());
    return found;
  };
  // Drivers by estimated delay; the chain uses the slowest cells that do not overshoot.
  std::vector<const pcrs::Clock_driver*> drivers;
  for (const auto* d : options.drivers) {
    const auto m = tech.macros.find(d->master);
    if (m != tech.macros.end() && m->second.width * m->second.height > 0) {
      drivers.push_back(d);
    }
  }
  if (drivers.empty()) {
    return {};
  }
  const auto area_of = [&](const pcrs::Clock_driver* d) {
    const auto& m = tech.macros.at(d->master);
    return m.width * m.height;
  };
  // Cells in series, source side first: each stage drives the next one's input, the last drives `load_ff`.
  const auto chain_for = [&](double need, double budget, double load_ff, size_t fanout) {
    std::vector<const pcrs::Clock_driver*> chain;
    double                                 total = 0;
    while (chain.size() < max_chain && total < need) {
      const double              left       = need - total;
      const pcrs::Clock_driver* best       = nullptr;
      double                    best_delay = 0;
      for (const auto* d : drivers) {
        // The stage being chosen ends up driving the sinks (insert_hold_chain puts later cells next to them).
        if ((d->max_load_ff > 0 && load_ff > d->max_load_ff) || (d->max_fanout && fanout > d->max_fanout)) {
          continue;
        }
        const double delay = hold_driver_delay_ps(*d, load_ff);
        if (!std::isfinite(delay) || delay <= 0 || total + delay > budget) {
          continue;
        }
        // The most delay per area within what is left (small cells: little area and input load on the source net);
        // else the fastest one when it overshoots by less than half its delay.
        const bool fits      = delay <= left;
        const bool best_fits = best && best_delay <= left;
        if (!best || (fits && (!best_fits || delay / area_of(d) > best_delay / area_of(best)))
            || (!fits && !best_fits && delay < best_delay)) {
          best       = d;
          best_delay = delay;
        }
      }
      if (!best || (best_delay > left && best_delay - left > .5 * best_delay)) {
        break;
      }
      chain.push_back(best);
      total += best_delay;
    }
    return std::pair{chain, total};
  };
  struct Candidate {
    Hold_batch_target target;
    size_t            covered;
  };
  std::vector<Candidate> candidates;
  for (size_t i = 0; i < fp.nets.size(); ++i) {
    const auto& net = fp.nets[i];
    if (!editable(net) || net.connections.size() > max_net_sinks + 1) {
      continue;
    }
    // (a) the failing endpoints on this net, moved behind one chain.
    Hold_batch_target direct{i, {}, {}, {}, 0, 0, 0};
    double            need = std::numeric_limits<double>::infinity(), budget = need, cap = 0;
    for (const auto& c : net.connections) {
      const Pin_label label(c.instance, c.pin);
      const auto      it = want.find(label);
      if (it == want.end() || it->second.budget <= 1 || direction(c) != "INPUT") {
        continue;
      }
      direct.sinks.push_back(c);
      direct.endpoints.push_back(label);
      need               = std::min(need, std::min(it->second.need, it->second.budget));
      budget             = std::min(budget, it->second.budget);
      direct.worst_hold  = std::min(direct.worst_hold, it->second.hold);
      cap               += input_cap(c);
    }
    if (!direct.sinks.empty()) {
      auto [chain, delay] = chain_for(need, budget, cap, direct.sinks.size());
      if (!chain.empty()) {
        direct.chain    = std::move(chain);
        direct.delay_ps = delay;
        candidates.push_back({std::move(direct), 0});
        candidates.back().covered = candidates.back().target.endpoints.size();
      }
    }
    // (b) a net whose whole fanout ends at failing endpoints: one chain at its driver serves all of them.
    bool has_driver = false, all_endpoints = true;
    for (const auto& c : net.connections) {
      const auto dir  = direction(c);
      has_driver     |= dir == "OUTPUT";
      all_endpoints  &= dir != "INPUT" || hold.contains(Pin_label(c.instance, c.pin));
    }
    if (!has_driver || all_endpoints) {
      continue;  // (a) already covers a net of endpoints
    }
    auto behind = cone(i);
    if (behind.size() < 2) {
      continue;
    }
    Hold_batch_target shared{i, {}, {}, {}, 0, 0, 0};
    need = budget = std::numeric_limits<double>::infinity();
    cap           = 0;
    for (const auto& label : behind) {
      const auto& w     = want.at(label);
      need              = std::min(need, w.need);
      shared.worst_hold = std::min(shared.worst_hold, w.hold);
    }
    bool timed = true;
    for (const auto& c : net.connections) {
      if (direction(c) == "INPUT") {
        shared.sinks.push_back(c);
        cap              += input_cap(c);
        const auto slack  = through(Pin_label(c.instance, c.pin));
        timed            &= slack.has_value();
        budget            = std::min(budget, slack.value_or(0.) - floor);
      }
    }
    need = std::min(need, budget);
    if (!timed || need <= 1) {
      continue;
    }
    auto [chain, delay] = chain_for(need, budget, cap, shared.sinks.size());
    if (chain.empty()) {
      continue;
    }
    shared.chain     = std::move(chain);
    shared.delay_ps  = delay;
    shared.endpoints = std::move(behind);
    const auto n     = shared.endpoints.size();
    candidates.push_back({std::move(shared), n});
  }
  // Shared targets first (most endpoints per chain), then worst hold; each endpoint is served once per round.
  std::ranges::sort(candidates, [](const Candidate& a, const Candidate& b) {
    return std::tuple{-double(a.covered) / a.target.chain.size(), a.target.worst_hold, a.target.net}
           < std::tuple{-double(b.covered) / b.target.chain.size(), b.target.worst_hold, b.target.net};
  });
  std::set<Pin_label>            served;
  std::set<size_t>               nets;
  std::vector<Hold_batch_target> out;
  for (auto& c : candidates) {
    auto& t = c.target;
    if (nets.contains(t.net) || std::ranges::any_of(t.endpoints, [&](const auto& e) { return served.contains(e); })) {
      continue;
    }
    t.area = 0;
    for (const auto* d : t.chain) {
      t.area += area_of(d);
    }
    if (t.area > remaining_area + 1e-12) {
      continue;
    }
    remaining_area -= t.area;
    served.insert(t.endpoints.begin(), t.endpoints.end());
    nets.insert(t.net);
    out.push_back(std::move(t));
  }
  std::ranges::sort(out, {}, [](const Hold_batch_target& t) { return std::pair{t.worst_hold, t.net}; });
  return out;
}

std::vector<Hold_delay> insert_hold_chain(physical::Floorplan& fp, const physical::Technology& tech,
                                          const Hold_batch_target& target, std::vector<Row_gaps>& rows, unsigned padding_sites,
                                          Hold_fp_index* index) {
  // plan_hold_delay moves the pins it finds failing in this map: mark exactly the target's sinks.
  Endpoint_hold moved;
  for (const auto& c : target.sinks) {
    moved.emplace(Pin_label(c.instance, c.pin), -1.f);
  }
  std::vector<Hold_delay> edits;
  size_t                  net = target.net;
  for (const auto* driver : target.chain) {
    auto edit = plan_hold_delay(fp, tech, *driver, moved, net, &rows, padding_sites, index);
    if (!edit) {
      break;
    }
    insert_hold_delay(fp, *edit);
    if (index) {
      index->component.emplace(fp.components.back().name.view(), fp.components.size() - 1);
      index->taken.insert(fp.nets.back().name.view());
    }
    reserve_gaps(rows, padded_rect(tech, edit->cell, padding_sites));
    net = fp.nets.size() - 1;  // the next cell goes between this one and the sinks
    edits.push_back(std::move(*edit));
  }
  return edits;
}
void insert_hold_delay(physical::Floorplan& fp, const Hold_delay& edit) {
  auto& source = fp.nets.at(edit.net_index);
  if (source.name != edit.source_net) {
    throw std::logic_error("hold repair source net changed");
  }
  physical::Net         output{edit.new_net, {{edit.cell.name, edit.output}}, {}, source.use};
  std::set<std::string> selected;
  for (const auto& sink : edit.sinks) {
    selected.insert(physical::connection_label(sink));
    output.connections.push_back(sink);
    if (sink.instance == "PIN") {
      auto port = std::ranges::find(fp.terminals, sink.pin.view(), &physical::Terminal::name);
      if (port == fp.terminals.end()) {
        throw std::logic_error("hold repair output port disappeared");
      }
      port->net = edit.new_net;
    }
  }
  if (std::erase_if(source.connections, [&](const auto& pin) { return selected.contains(physical::connection_label(pin)); })
      != selected.size()) {
    throw std::logic_error("hold repair sink set changed");
  }
  source.connections.push_back({edit.cell.name, edit.input});
  if (auto it = fp.snapshot_ndr.net_rules.find(edit.source_net); it != fp.snapshot_ndr.net_rules.end()) {
    fp.snapshot_ndr.net_rules.emplace(edit.new_net, it->second);
  }
  fp.nets.push_back(std::move(output));
  fp.components.push_back(edit.cell);
}
}  // namespace livehd::placement
