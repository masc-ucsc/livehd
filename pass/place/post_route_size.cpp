// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_size.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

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
  std::string   instance;
  Node          node;
  const Buffer* from = nullptr;
  const Buffer* to   = nullptr;
  bool          electrical = false;
  double        severity   = 0;  // electrical stress or setup deficit (ps): the order of the second round
};
}  // namespace

std::vector<ph::Shape> resize_route_keepouts(const ph::Technology& tech, const ph::Signal_metal_rules& rules,
                                             const ph::Macro& before, const ph::Macro& after, const Ann_place& at, int64_t dbu) {
  using Owned_shape  = std::pair<std::string, ph::Shape>;  // Empty owner denotes OBS.
  const auto collect = [&](const ph::Macro& master) {
    std::vector<Owned_shape> shapes;
    for (const auto& [name, pin] : master.pins) {
      for (const auto& shape : pin.shapes) {
        shapes.emplace_back(name, ph::Shape{shape.layer, ph::placed_rect(master, at, dbu, shape.rect)});
      }
    }
    for (const auto& shape : master.obstructions) {
      shapes.emplace_back(
          "",
          ph::Shape{shape.layer, ph::placed_rect(master, at, dbu, shape.rect), ph::effective_obs_rule(tech, shape)});
    }
    return shapes;
  };
  const auto             old_shapes = collect(before), new_shapes = collect(after);
  std::vector<ph::Shape> result;
  const auto             changes = [&](const auto& shapes, const auto& other) {
    for (const auto& item : shapes) {
      if (std::ranges::find(other, item) != other.end()) {
        continue;
      }
      const auto& shape = item.second;
      double      gap   = 0;
      if (!tech.layers.contains(shape.layer) && !tech.cut_layers.contains(shape.layer)) {
        continue;
      }
      if (shape.obstruction_rule.kind == ph::Obstruction_rule::spacing) {
        gap = ph::rule_dbu(shape.obstruction_rule.microns, dbu);
      } else if (const auto metal = tech.layers.find(shape.layer); metal != tech.layers.end()) {
        const auto& ly = metal->second;
        // Unknown interaction distance covers the full signed DEF coordinate domain.
        gap            = std::max(ph::rule_dbu(std::max({ly.pitch_x, ly.pitch_y, 2 * ly.width}), dbu),
                       double(rules.clearance(shape.layer).value_or(int64_t{1} << 32)));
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
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before,
                                       const Post_route_size_io& io) {
  Post_route_size_result out;
  out.timing          = before;
  const auto& tech    = options.technology().lef;
  const auto  cells   = detail::inventory(options, tech);
  const bool  reset   = !pcrs_active(options);
  const auto  guarded = detail::protected_buffers(*placed.graph, cells, detail::scan_special_pins(options.technology().cells, reset),
                                                 reset, options.control_ports);
  std::unordered_map<std::string, Node> nodes;
  for (auto n : placed.graph->body().nodes()) {
    if (!n.get_name().empty()) {
      nodes.emplace(std::string(n.get_name()), n);
    }
  }
  std::string report = "{\"rounds\":[";
  Timing_feedback score = before;
  std::set<std::string> tried;   // an instance is resized at most once
  std::set<std::string> blamed;  // cells a round reverted or refused: not proposed again
  for (unsigned round = 0; round < io.rounds; ++round) {
    // --- candidates on the current routed RC
    std::unordered_map<std::string, size_t> comp_of;
    for (size_t i = 0; i < routed.components.size(); ++i) {
      comp_of.emplace(routed.components[i].name.str(), i);
    }
    // occupied stretches per row (y), for a grown cell
    std::map<int64_t, std::vector<std::pair<int64_t, int64_t>>> rows;
    for (const auto& c : routed.components) {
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
    const double target = io.setup_target_ps / score.time_unit_ps;
    std::vector<Pick> picks;
    std::vector<Pick> setup;
    for (const auto& [name, n] : nodes) {
      const auto* c = detail::combinational(n, cells);
      if (c == nullptr || detail::fixed(n) || guarded.contains(name) || tried.contains(name) || !comp_of.contains(name)) {
        continue;
      }
      const auto* p = score.find_label(detail::physical_label(detail::output(n, *c)));
      if (p == nullptr || !p->load_ff || p->clock) {
        continue;
      }
      const double stress = stress_of(*c, *p, score.time_unit_ps);
      const double slack  = p->slack.value_or(0);
      const bool   on_worst = p->slack && score.wns && *score.wns < target && slack < target && slack <= *score.wns + .1 * period;
      if (stress <= 1 && !on_worst) {
        continue;
      }
      const auto truth = liberty::cell_truth(*c);
      const auto& comp = routed.components[comp_of.at(name)];
      const auto& old_m = tech.macros.at(c->name);
      const auto  old_w = std::llround(old_m.width * routed.dbu);
      const double load    = *p->load_ff;
      const double now     = drive_cost(*c, load);
      const double deficit = (target - slack) * score.time_unit_ps;
      std::vector<const Buffer*> ladder;
      for (const auto& [cn, cand] : cells) {
        if (cn == c->name || cand.inputs != c->inputs || cand.output != c->output || cand.footprint != c->footprint || cand.area <= c->area
            || liberty::cell_truth(cand) != truth || detail::matches_dont_use(cn, options) || !tech.macros.contains(cn)) {
          continue;
        }
        const auto& m = tech.macros.at(cn);
        if (std::abs(m.height - old_m.height) > 1e-9) {
          continue;
        }
        const auto w = std::llround(m.width * routed.dbu);
        if (w > old_w && !free_stretch(comp.place.y, comp.place.x + old_w, comp.place.x + w)) {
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
      std::sort(ladder.begin(), ladder.end(), [](const Buffer* a, const Buffer* b) { return std::tie(a->area, a->name) < std::tie(b->area, b->name); });
      const Buffer* to = nullptr;
      if (stress > 1) {  // the smallest drive whose estimated load and slew meet the limits, else the strongest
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
              to    = cand;
            }
          }
        }
        if (!to || now - drive_cost(*to, load) <= 1e-6) {
          continue;
        }
      }
      Pick pick{name, n, c, to, stress > 1, stress > 1 ? stress : deficit};
      if (pick.electrical) {
        picks.push_back(pick);
      } else {
        setup.push_back(pick);
      }
    }
    // Gain per touched net: a cell on few nets disturbs the routing least. Design-rule violators first, then setup.
    std::unordered_map<std::string, size_t> nets_on;
    for (const auto& net : routed.nets) {
      for (const auto& c : net.connections) {
        ++nets_on[c.instance.str()];
      }
    }
    const auto per_net = [&](const Pick& p) { return p.severity / double(std::max<size_t>(1, nets_on[p.instance])); };
    const auto order   = [&](const Pick& a, const Pick& b) {
      return std::tuple{per_net(b), a.instance} < std::tuple{per_net(a), b.instance};
    };
    std::sort(setup.begin(), setup.end(), order);
    if (setup.size() > io.max_setup) {
      setup.resize(io.max_setup);
    }
    std::sort(picks.begin(), picks.end(), order);
    picks.insert(picks.end(), setup.begin(), setup.end());
    std::erase_if(picks, [&](const Pick& p) { return blamed.contains(p.instance); });
    if (picks.size() > io.max_cells) {
      picks.resize(io.max_cells);
    }
    // Two grown cells may not take the same free sites.
    {
      std::vector<Pick> fit;
      for (const auto& p : picks) {
        const auto& comp  = routed.components[comp_of.at(p.instance)];
        const auto  old_w = std::llround(tech.macros.at(p.from->name).width * routed.dbu);
        const auto  new_w = std::llround(tech.macros.at(p.to->name).width * routed.dbu);
        if (new_w > old_w) {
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
    report += std::format("{}{{\"round\":{},\"electrical\":{},\"setup\":{},\"cells\":{}", round ? "," : "", round,
                          std::count_if(picks.begin(), picks.end(), [](const Pick& p) { return p.electrical; }),
                          std::count_if(picks.begin(), picks.end(), [](const Pick& p) { return !p.electrical; }), picks.size());
    if (picks.empty()) {
      report += ",\"kept\":false,\"reason\":\"no candidate\"}";
      break;
    }
    // --- which nets each pick touches: its own nets, and the nets with metal near its new footprint
    // footprint of the new master, widened by the spacing of each layer the new cell uses (spacing-aware exclusion)
    struct Change {
      ph::Rect rect;
      size_t   pick;
    };
    struct Layer_changes {
      std::vector<Change> shapes;
      double              max_height = 0.;
    };
    std::unordered_map<std::string, Layer_changes> changes;
    // Where the new master differs from the old one: its pin and obstruction shapes that no old shape on the same layer
    // covers. Other nets' metal within one pitch of those shapes is routed again with the pick (spacing-aware
    // exclusion); metal next to unchanged geometry stays.
    std::vector<ph::Rect>                                    footprint(picks.size());
    const ph::Signal_metal_rules                             metal_rules(tech, routed);
    for (size_t i = 0; i < picks.size(); ++i) {
      const auto& p    = picks[i];
      const auto& comp = routed.components[comp_of.at(p.instance)];
      const auto& m    = tech.macros.at(p.to->name);
      const auto& om   = tech.macros.at(p.from->name);
      footprint[i]     = {double(comp.place.x), double(comp.place.y), comp.place.x + m.width * routed.dbu, comp.place.y + m.height * routed.dbu};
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
      if (!net.wires.empty()) {
        try {
          ph::visit_route_geometry(tech, routed, net, [&](const ph::Shape& s) {
            const auto it = changes.find(s.layer);
            if (it == changes.end()) {
              return;
            }
            const auto& entry = it->second;
            // A changed shape touching this wire must start at most one shape height below it.
            const auto first = std::ranges::lower_bound(entry.shapes, s.rect.yl - entry.max_height, {},
                                                        [](const Change& change) { return change.rect.yl; });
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
    const auto        build = [&](const ph::Floorplan& base, const std::set<std::string>& strip) {
      auto f = base;
      for (size_t i = 0; i < picks.size(); ++i) {
        auto&       comp = f.components[comp_of.at(picks[i].instance)];
        const auto* m    = active[i] ? picks[i].to : picks[i].from;
        comp.macro       = m->name;
        comp.place.width = std::llround(tech.macros.at(m->name).width * f.dbu);
      }
      for (auto& net : f.nets) {
        if (strip.contains(net.name.str())) {
          net.wires.clear();
        }
      }
      return f;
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
      std::istringstream       in(f.nets);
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
    const auto new_findings = [&](const std::vector<Verify_record>& now) {
      std::map<std::string, int64_t> seen;
      std::vector<Verify_record>     fresh;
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
    ph::Floorplan              result;
    size_t                     route_calls = 0, reverted = 0;
    try {
      const auto only = io.dir + std::format("/post_size_{}.nets", round);
      const auto def  = io.dir + std::format("/post_size_{}.def", round);
      write_list(only, touched);
      auto check = io.route(build(routed, touched), only, def);
      ++route_calls;
      result = check.take_floorplan(def);
      fresh  = new_findings(check.findings);
      // Partial acceptance: the picks blamed by a new finding (an unrouted net is a "no-wires" finding) go back to
      // their old master, and their nets get their old wires back.
      std::set<size_t> bad;
      blame(fresh, bad);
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
        auto repaired = build(result, {});
        restore_wires(repaired, back);
        // verify the restored frame (an empty net list routes nothing); where an old wire now meets new metal, that net
        // is routed again on the restored masters
        const auto vlist = io.dir + std::format("/post_size_{}r.nets", round);
        const auto vdef  = io.dir + std::format("/post_size_{}r.def", round);
        write_list(vlist, {});
        check = io.route(repaired, vlist, vdef);
        ++route_calls;
        fresh = new_findings(check.findings);
        // Where a restored (known good) old wire meets the new metal of a kept cell's net, the kept net yields: its new
        // wires are ripped and it is routed again around the restored ones. A restored net that meets anything else, and
        // a kept net left with a finding of its own, is routed again itself.
        const auto kept_net = [&](const std::string& n) {
          const auto on = picks_of_net.find(n);
          return on != picks_of_net.end() && !back.contains(n)
                 && std::any_of(on->second.begin(), on->second.end(), [&](size_t i) { return active[i]; });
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
        if (!rip.empty()) {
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
              auto again = build(check.take_floorplan(vdef), {});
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
    const auto   kept_picks   = std::count(active.begin(), active.end(), 1);
    // --- netlist and RC of the kept picks
    for (size_t i = 0; i < picks.size(); ++i) {
      if (active[i]) {
        detail::change_master(picks[i].node, *picks[i].from, *picks[i].to);
      }
    }
    std::set<std::string> rerouted;  // nets whose metal changed from the accepted frame
    for (const auto& net : result.nets) {
      if (picks_of_net.contains(net.name.str())) {
        rerouted.insert(net.name.str());
      }
    }
    auto saved_rc = placed.parasitics;
    auto rc       = std::make_shared<ph::Parasitics>(*placed.parasitics);
    std::unordered_map<std::string, size_t> net_of_pin;
    for (size_t i = 0; i < rc->nets.size(); ++i) {
      for (const auto& node : rc->nets[i].nodes) {
        if (!node.pin.empty()) {
          net_of_pin.emplace(node.pin.str(), i);
        }
      }
    }
    std::string extract_error;
    {
      const ph::Route_components components(result);
      for (const auto& net : result.nets) {
        if (!rerouted.contains(net.name.str()) || net.wires.empty()) {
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
          rc->nets[idx]   = routed_rc(tech, result, net, rc->nets[idx].driver.str(), pins, io.model, &components);
        } catch (const std::exception& e) {
          extract_error = net.name.str() + ": " + e.what();
          break;
        }
      }
    }
    placed.parasitics = rc;
    Timing_feedback after;
    if (extract_error.empty() && kept_picks > 0) {
      after = evaluate(placed);
    }
    constexpr double eps      = 1e-6;
    const bool       wns_up   = after.wns && score.wns && *after.wns > *score.wns + eps;
    const bool       wns_same = after.wns && score.wns && std::abs(*after.wns - *score.wns) <= eps;
    const bool       tns_up   = after.tns && score.tns && *after.tns > *score.tns + eps;
    // Setup WNS up, else TNS up at the same WNS; never more electrical violations. A round that only lowers the flow
    // timer's violation count is not kept: the reroute is not free (ASAP7 liteeth: 2 cells for 19 fewer counted
    // violations, none in OpenSTA, and 5 more end-of-line markers in OpenROAD's checker, a rule the router's verify
    // does not model).
    const bool timing_ok = extract_error.empty() && kept_picks > 0 && after.violations <= score.violations && (wns_up || (wns_same && tns_up));
    const bool route_ok  = is_unrouted <= was_unrouted && fresh.empty();
    const bool keep      = timing_ok && route_ok;
    report += std::format(",\"route_calls\":{},\"kept_cells\":{},\"reverted_cells\":{},\"nets_rerouted\":{},\"unrouted_before\":{},"
                          "\"unrouted_after\":{},\"new_findings\":{}",
                          route_calls, kept_picks, reverted, touched.size(), was_unrouted, is_unrouted, fresh.size());
    if (extract_error.empty() && kept_picks > 0) {
      report += std::format(",\"wns_before\":{},\"wns_after\":{},\"tns_before\":{},\"tns_after\":{},\"violations_before\":{},\"violations_after\":{}",
                            score.wns.value_or(0) * score.time_unit_ps, after.wns.value_or(0) * after.time_unit_ps,
                            score.tns.value_or(0) * score.time_unit_ps, after.tns.value_or(0) * after.time_unit_ps, score.violations,
                            after.violations);
    } else if (!extract_error.empty()) {
      report += std::format(",\"extract_error\":\"{}\"", extract_error);
    }
    report += std::format(",\"kept\":{}}}", keep);
    if (keep) {
      routed = std::move(result);
      score  = std::move(after);
      out.changed    = true;
      out.routed_def = io.dir + "/post_size_kept.def";
      for (size_t i = 0; i < picks.size(); ++i) {
        tried.insert(picks[i].instance);
        if (!active[i]) {
          continue;
        }
        for (auto& c : placed.floorplan.components) {
          if (c.name.str() == picks[i].instance) {
            c.macro       = picks[i].to->name;
            c.place.width = std::llround(tech.macros.at(picks[i].to->name).width * placed.floorplan.dbu);
          }
        }
      }
    } else {
      for (size_t i = 0; i < picks.size(); ++i) {  // netlist and RC back; the frame copy is dropped
        if (active[i]) {
          detail::change_master(picks[i].node, *picks[i].to, *picks[i].from);
        }
        blamed.insert(picks[i].instance);  // a refused cell is not proposed again
      }
      placed.parasitics = saved_rc;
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
