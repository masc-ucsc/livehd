// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass/route/pin_windows.hpp"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <system_error>
#include <tuple>

#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "pass/route/route_tech.hpp"
#include "pass/route/window_choices.hpp"
#include "pass/route/window_choices_solver.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace livehd::routing {
namespace {
namespace fs = std::filesystem;
namespace ph = livehd::physical;

struct Workspace {
  fs::path path;
  explicit Workspace(const fs::path& dir) {
    auto name = (dir / "pin-window-XXXXXX").string();
    if (!::mkdtemp(name.data())) {
      throw std::system_error(errno, std::generic_category(), "create pin-window workspace");
    }
    path = name;
  }
  ~Workspace() {
    std::error_code error;
    fs::remove_all(path, error);
  }
};

using Sites     = std::vector<Blocked_pin>;
using Signature = std::set<std::pair<std::string, std::string>>;
Signature signature(const Sites& sites) {
  Signature s;
  for (const auto& p : sites) {
    s.emplace(p.net, p.pin);
  }
  return s;
}
bool only_opens(const Outcome& o) {
  const auto it = o.findings.find("verify_nets_without_wires");
  return o.findings.empty() ? o.blocked_pins.empty()
                            : o.findings.size() == 1 && it != o.findings.end() && it->second == int64_t(o.blocked_pins.size());
}

struct Layout {
  fs::path                       file;
  size_t                         parent;
  std::set<std::string>          changed;
  Sites                          blocked;
  std::vector<Net_access>        access;
  std::map<std::string, int64_t> findings;
  std::vector<Verify_finding>    details;
};

// The sites are ordered by x so a segment only visits nearby terminals.
bool crosses_window(const ph::Route_path& path, const Sites& sites, int64_t radius) {
  const ph::Route_point* previous = nullptr;
  for (const auto& step : path.steps) {
    if (const auto* point = std::get_if<ph::Route_point>(&step)) {
      if (!previous) {
        previous = point;
      }
      const auto right  = std::max(previous->x, point->x) + radius;
      const auto bottom = std::min(previous->y, point->y) - radius;
      const auto top    = std::max(previous->y, point->y) + radius;
      for (auto it = std::ranges::lower_bound(sites, std::min(previous->x, point->x) - radius, {}, &Blocked_pin::x);
           it != sites.end() && it->x <= right;
           ++it) {
        if (it->y >= bottom && it->y <= top) {
          return true;
        }
      }
      previous = point;
    }
  }
  return false;
}

std::set<std::string> release_window(ph::Floorplan& fp, Sites sites, const std::set<std::string>& fixed,
                                     const std::set<std::string>& layers, int64_t radius, size_t neighbor_pin_limit) {
  std::set<std::string> selected, instances;
  std::ranges::sort(sites, {}, &Blocked_pin::x);
  for (const auto& site : sites) {
    selected.insert(site.net);
    if (!site.instance.empty()) {
      instances.insert(site.instance);
    }
  }
  for (auto& n : fp.nets) {
    if (fixed.contains(n.name.str()) || (!n.use.empty() && n.use != "SIGNAL" && n.use != "CLOCK")) {
      continue;
    }
    if (neighbor_pin_limit && n.connections.size() > neighbor_pin_limit && !selected.contains(n.name.str())) {
      continue;
    }
    bool touched = std::ranges::any_of(n.connections, [&](const auto& c) { return instances.contains(c.instance.str()); });
    for (const auto& wire : n.wires) {
      if (touched) {
        break;
      }
      touched = std::ranges::any_of(wire.paths,
                                    [&](const auto& p) { return layers.contains(p.layer) && crosses_window(p, sites, radius); });
    }
    if (touched || selected.contains(n.name.str())) {
      selected.insert(n.name.str());
      n.wires.clear();
    }
  }
  return selected;
}

enum class Window { local, history, groups, terminals, batch };

// Put smaller nets first, with equal fanouts in DEF order. Each batch starts from
// the best verified layout and each open net is targeted at most once.
Sites next_batch(const ph::Floorplan& fp, const Sites& blocked, std::set<std::string>& attempted, size_t limit) {
  std::map<std::string, const Blocked_pin*> pending;
  for (const auto& pin : blocked) {
    if (!attempted.contains(pin.net)) {
      pending.emplace(pin.net, &pin);
    }
  }
  std::vector<std::pair<size_t, const Blocked_pin*>> candidates;
  for (const auto& net : fp.nets) {
    if (const auto it = pending.find(net.name.str()); it != pending.end() && net.connections.size() <= limit) {
      candidates.emplace_back(net.connections.size(), it->second);
    }
  }
  std::ranges::stable_sort(candidates, {}, [](const auto& entry) { return entry.first; });
  Sites batch;
  for (const auto& [pins, site] : candidates) {
    if (pins > limit) {
      break;
    }
    batch.push_back(*site);
    attempted.insert(site->net);
    limit -= pins;
  }
  return batch;
}

// Release nets on the blocked cell. A small target can also trade tracks at its
// other endpoints. Each batch starts on the latest accepted fixed placement.
struct Endpoint_batches {
  std::map<std::string, std::set<size_t>> incident;
  std::map<std::string, size_t>           index;
  std::set<size_t>                        locked;
  Sites                                   ordered;
  size_t                                  next = 0;

  void prepare(const ph::Floorplan& fp, const Sites& blocked, const std::set<std::string>& fixed,
               const std::set<std::string>& clocks) {
    for (size_t i = 0; i < fp.nets.size(); ++i) {
      const auto& net = fp.nets[i];
      index.emplace(net.name.str(), i);
      if (fixed.contains(net.name.str()) || clocks.contains(net.name.str()) || (!net.use.empty() && net.use != "SIGNAL")) {
        locked.insert(i);
      }
      for (const auto& pin : net.connections) {
        if (pin.instance != "PIN") {
          incident[pin.instance.str()].insert(i);
        }
      }
    }
    for (const auto& pin : blocked) {
      if (incident.contains(pin.instance) && index.contains(pin.net) && !locked.contains(index.at(pin.net))) {
        ordered.push_back(pin);
      }
    }
    std::ranges::sort(ordered, {}, [&](const Blocked_pin& pin) {
      return std::tuple{incident.at(pin.instance).size(), fp.nets[index.at(pin.net)].connections.size(), pin.expansions, pin.net};
    });
  }

  std::set<size_t> take(const ph::Floorplan& fp, const Sites& blocked, size_t count) {
    std::set<std::string> open;
    for (const auto& pin : blocked) {
      open.insert(pin.net);
    }
    std::set<size_t> nets;
    while (next < ordered.size() && nets.empty()) {
      const auto end = std::min(ordered.size(), next + count);
      for (; next < end; ++next) {
        const auto& target = ordered[next];
        if (!open.contains(target.net)) {
          continue;
        }
        const auto i = index.at(target.net);
        nets.insert(i);
        const auto& neighbors = incident.at(target.instance);
        nets.insert(neighbors.begin(), neighbors.end());
        if (fp.nets[i].connections.size() <= 8) {
          for (const auto& pin : fp.nets[i].connections) {
            if (pin.instance != "PIN") {
              const auto& others = incident.at(pin.instance.str());
              nets.insert(others.begin(), others.end());
            }
          }
        }
      }
      for (auto i : locked) {
        nets.erase(i);
      }
    }
    return nets;
  }
};

Sites timing_targets(const ph::Floorplan& fp, const Frame& frame, const ph::Technology& tech, double margin_ps) {
  Sites targets;
  const auto urgencies = detail::make_window_pin_timing_urgencies(frame.pin_slack, margin_ps);
  for (const auto& [label, urgency] : urgencies) {
    if (urgency.setup + urgency.hold == 0) {
      continue;
    }
    const auto separator = label.rfind(':');
    if (separator == std::string::npos) {
      continue;  // Port endpoints have no movable neighboring-cell window.
    }
    const auto instance = label.substr(0, separator);
    const auto pin_name = label.substr(separator + 1);
    const auto component = std::ranges::find(fp.components, instance, [](const auto& c) { return c.name.str(); });
    if (component == fp.components.end()) {
      continue;
    }
    const auto macro = tech.macros.find(component->macro.str());
    if (macro == tech.macros.end()) {
      continue;
    }
    const auto pin = macro->second.pins.find(pin_name);
    if (pin == macro->second.pins.end() || pin->second.shapes.empty()) {
      continue;
    }
    auto rect = ph::placed_rect(macro->second, component->place, fp.dbu, pin->second.shapes.front().rect);
    for (size_t i = 1; i < pin->second.shapes.size(); ++i) {
      const auto next = ph::placed_rect(macro->second, component->place, fp.dbu, pin->second.shapes[i].rect);
      rect.xl = std::min(rect.xl, next.xl);
      rect.yl = std::min(rect.yl, next.yl);
      rect.xh = std::max(rect.xh, next.xh);
      rect.yh = std::max(rect.yh, next.yh);
    }
    const int x = int(std::llround((rect.xl + rect.xh) / 2));
    const int y = int(std::llround((rect.yl + rect.yh) / 2));
    for (const auto& net : fp.nets) {
      if (std::ranges::any_of(net.connections, [&](const auto& connection) { return ph::connection_label(connection) == label; })) {
        targets.push_back({net.name.str(), instance, label, x, y, 0});
      }
    }
  }
  std::ranges::sort(targets, {}, [](const auto& target) { return std::tie(target.x, target.y, target.net, target.pin); });
  targets.erase(std::unique(targets.begin(), targets.end(), [](const auto& a, const auto& b) {
                  return a.net == b.net && a.pin == b.pin;
                }),
                targets.end());
  return targets;
}

// The full-frame verifier names every bare net. A partial search can give a new
// failed pin only for a net it attempted. Keep the last known site for a net
// that is still bare on this same placement and return any newly opened nets.
std::set<std::string> reconcile_batch(Outcome& patch, const Sites& parent) {
  std::set<std::string> bare, reported;
  for (const auto& finding : patch.verify_findings) {
    if (finding.kind == "no-wires") {
      bare.insert(finding.nets);
    }
  }
  for (const auto& pin : patch.blocked_pins) {
    reported.insert(pin.net);
  }
  for (const auto& pin : parent) {
    if (bare.erase(pin.net) && !reported.contains(pin.net)) {
      patch.blocked_pins.push_back(pin);
    }
  }
  return bare;
}

// Expand a small set of open nets to their placed endpoints. Bound the total
// work before building a component index or visiting any pin shapes.
Sites terminal_sites(const ph::Floorplan& fp, const ph::Technology& tech, const Sites& blocked, size_t limit) {
  std::set<std::string> open;
  for (const auto& p : blocked) {
    open.insert(p.net);
  }
  std::vector<const ph::Net*> nets;
  for (const auto& n : fp.nets) {
    if (open.contains(n.name.str())) {
      if (n.connections.size() > limit) {
        return {};
      }
      limit -= n.connections.size();
      nets.push_back(&n);
    }
  }
  ph::Route_components cells(fp);
  Sites                sites = blocked;
  for (const auto* net : nets) {
    for (const auto& c : net->connections) {
      if (c.instance == "PIN") {
        auto t = std::ranges::find(fp.terminals, c.pin.str(), &ph::Terminal::name);
        if (t == fp.terminals.end() || t->status == ph::Status::UNPLACED) {
          return {};
        }
        sites.push_back({net->name.str(), {}, t->name, int(t->x), int(t->y)});
      } else if (auto it = cells.find(c.instance.str()); it != cells.end()) {
        const auto& cell = *it->second;
        const auto  m    = tech.macros.find(cell.macro.str());
        if (m == tech.macros.end() || cell.place.status == ph::Status::UNPLACED) {
          return {};
        }
        const auto pin = m->second.pins.find(c.pin.str());
        if (pin == m->second.pins.end() || pin->second.shapes.empty()) {
          return {};
        }
        const auto box = ph::placed_rect(m->second, cell.place, fp.dbu, pin->second.shapes.front().rect);
        sites.push_back({net->name.str(),
                         c.instance.str(),
                         c.pin.str(),
                         int(std::lround((box.xl + box.xh) / 2)),
                         int(std::lround((box.yl + box.yh) / 2))});
      } else {
        return {};
      }
    }
  }
  return sites;
}

void write_selection(const fs::path& list, const std::set<std::string>& names) {
  std::ofstream out(list);
  out.exceptions(std::ios::failbit | std::ios::badbit);
  for (const auto& n : names) {
    out << n << '\n';
  }
}

// Keep the driver of the exported net in every group. This frame is private to
// diagnostics. The caller releases routes on a fresh copy of the complete parent.
Sites probe_groups(ph::Floorplan fp, const Frame& frame, Settings opt, const Sites& blocked, const fs::path& list, int limit,
                   int& probes, int64_t& spent, int64_t work_limit) {
  std::set<std::string> failed;
  for (const auto& pin : blocked) {
    failed.insert(pin.net);
  }
  Frame probe;
  probe.lefs        = frame.lefs;
  probe.pin_slack   = frame.pin_slack;
  auto partial      = std::make_shared<ph::Floorplan>(std::move(fp));
  probe.floorplan   = partial;
  opt.only          = list.string();
  opt.recovery_only = false;
  opt.anchor_frac   = 0;
  opt.keep_best     = 0;
  opt.final_passes  = 0;
  opt.ripup         = 0;
  opt.shift         = 0;
  opt.verify        = false;
  Sites sites;
  for (auto& n : partial->nets) {
    constexpr size_t batch = 8;
    if (!failed.contains(n.name.str()) || !n.wires.empty() || n.connections.size() <= batch + 1) {
      continue;
    }
    write_selection(list, {n.name.str()});
    auto original = std::move(n.connections);
    for (size_t i = 1; i < original.size(); i += batch) {
      if (probes >= limit || (work_limit && spent >= work_limit)) {
        return sites;
      }
      n.connections.assign(1, original.front());
      const auto end = std::min(i + batch, original.size());
      n.connections.insert(n.connections.end(), original.begin() + i, original.begin() + end);
      opt.work_limit  = work_limit ? work_limit - spent : 0;
      spent          += probe_route_pins(probe, opt, sites);
      ++probes;
    }
    n.connections = std::move(original);
  }
  return sites;
}

int64_t expansions(const std::string& stats) {
  rapidjson::Document json;
  json.Parse(stats.c_str());
  if (!json.IsObject() || !json.HasMember("expansions") || !json["expansions"].IsInt64()) {
    throw std::runtime_error("missing search expansion count in routing statistics");
  }
  return json["expansions"].GetInt64();
}
}  // namespace

void repair_pin_windows(const Frame& frame, const Settings& base, const ph::Technology& tech, int trials, Outcome& result,
                        int probe_limit, int terminal_limit, int batch_terminals, int joint_checks, int endpoint_batch,
                        double timing_margin_ps) {
  if (trials <= 0 || !base.verify || !frame.floorplan
      || (result.blocked_pins.empty() && timing_margin_ps <= 0) || !only_opens(result)) {
    return;
  }
  const int64_t initial_work = expansions(result.stats);
  if (base.work_limit && initial_work >= base.work_limit) {
    return;
  }
  const auto     start = std::chrono::steady_clock::now();
  const auto     cpu   = std::clock();
  const fs::path output(frame.output_def);
  const auto     dir = output.parent_path();
  Workspace      scratch(dir);
  auto           root = ph::read_def(frame.output_def);
  if (root.rows.empty() || root.rows.front().step <= 0) {
    return;
  }
  const int64_t pitch = root.rows.front().step;
  const auto    stack = derive_tech_stack(
      tech,
      root.dbu,
      [&](const std::string& layer, bool horizontal) {
        return std::ranges::any_of(root.tracks,
                                   [&](const auto& t) { return t.layer == layer && t.axis == (horizontal ? "Y" : "X"); });
      },
      base.upper_wide_pads);
  std::set<std::string> layers, fixed;
  for (size_t i = 0; i < std::min(size_t{4}, stack.layers.size()); ++i) {
    layers.insert(stack.layers[i].name);
  }
  // Wires present at the handoff are fixed. Clocks drawn by this detailed pass may need a
  // different track beside the trapped terminal; the patch router routes its clocks first.
  for (const auto& n : frame.floorplan->nets) {
    if (!n.wires.empty()) {
      fixed.insert(n.name.str());
    }
  }

  // Each queue entry starts from a legal placement and locates failures using
  // the parent's blocked pins, earlier trials, or partial-net probes.
  std::vector<Layout> layouts{
      {output, 0, {}, result.blocked_pins, {}, {}, {}}
  };
  std::deque<std::pair<size_t, Window>> queue{
      {0, Window::local}
  };
  if (probe_limit > 0) {
    queue.emplace_front(0, Window::groups);
  }
  if (terminal_limit > 0) {
    queue.emplace_front(0, Window::terminals);
  }
  std::set<std::string> attempted_nets;
  Endpoint_batches      endpoints;
  if (endpoint_batch > 0) {
    endpoints.prepare(root, result.blocked_pins, fixed, resolve_clock_list(root, base.clock_nets));
  }
  if (batch_terminals > 0 || endpoint_batch > 0) {
    queue = {{0, Window::batch}};
  }
  int                                        probes     = 0;
  int64_t                                    probe_work = 0;
  std::set<Signature>                        seen{signature(result.blocked_pins)};
  Window_choices                             choices;
  Sites                                      history;
  size_t                                     best     = 0;
  int64_t                                    spent    = 0;
  int                                        attempts = 0;
  rapidjson::StringBuffer                    log;
  rapidjson::Writer<rapidjson::StringBuffer> w(log);
  w.StartObject();
  w.Key("initial_open");
  w.Uint64(result.blocked_pins.size());
  w.Key("attempts");
  w.StartArray();
  // Route just the released nets, with fixed cells and the deterministic recovery settings.
  Settings opt;
  opt.recovery_only        = true;
  opt.recover_moves        = 0;
  opt.hweight              = 1.05;
  opt.via_cost             = 120;
  opt.pd_alpha             = 0.3;
  opt.max_expand           = std::min<int64_t>(300000, base.max_expand);
  opt.ripup                = 2;
  opt.rip_width            = 6;
  opt.final_passes         = 5;
  opt.reserve              = true;
  opt.crit_frac            = 1;
  opt.anchor_frac          = 0.1;
  opt.retry_frac           = 2;
  opt.repair_retries       = 4;
  opt.repair_floor         = 0.2;
  opt.sat_repair           = 12;
  opt.ladder               = 2;
  opt.pin_guard            = 10;
  opt.search_closed        = true;
  opt.upper_wide_pads      = base.upper_wide_pads;
  opt.timing               = base.timing;
  opt.clock_nets           = base.clock_nets;
  opt.clock_trunk_discount  = base.clock_trunk_discount;
  opt.hi_cost              = base.hi_cost;
  opt.verify               = true;
  opt.watchdog_s           = base.watchdog_s;
  opt.budget_retry_mult    = base.budget_retry_mult;
  opt.detour_max           = base.detour_max;
  opt.detour_slack_ps      = base.detour_slack_ps;
  opt.retry_failed_branch  = base.retry_failed_branch;
  opt.retry_branch_history = base.retry_branch_history;
  opt.shared_pin_first     = base.shared_pin_first;
  if (endpoint_batch > 0) {
    opt.recovery_only = false;
    opt.hweight       = 1.4;
    opt.ripup         = 0;
    opt.final_passes  = 0;
    opt.anchor_frac   = 0;
    opt.tile_move     = true;
  }
  while (!queue.empty() && attempts < trials && !layouts[best].blocked.empty()
         && (!base.work_limit || initial_work + spent < base.work_limit)) {
    const auto [parent, mode] = queue.front();
    queue.pop_front();
    auto  parent_frame = [&] { return parent == 0 ? root : ph::read_def(layouts[parent].file.string()); };
    Sites sites        = layouts[parent].blocked;
    std::vector<std::pair<int, size_t>> windows{
        {3, 0},
        {7, 0}
    };
    std::set<std::string> retry_fixed;
    Sites                 batch;
    std::set<size_t>      endpoint_nets;
    int                   endpoint_attempts = 0;
    if (endpoint_batch > 0) {
      windows = {
          {1, 0}
      };
      endpoint_nets = endpoints.take(root, sites, size_t(endpoint_batch));
      if (endpoint_nets.empty()) {
        break;
      }
    } else if (mode == Window::batch) {
      batch = next_batch(root, sites, attempted_nets, size_t(batch_terminals));
      if (batch.empty()) {
        break;
      }
      windows = {
          {0, 0},
          {1, 0}
      };
    } else if (mode == Window::terminals) {
      sites = terminal_sites(root, tech, sites, size_t(terminal_limit));
      if (sites.empty()) {
        continue;
      }
      // Try the nearest wires first, widening by one placement site on failure.
      windows = {
          {1, 0},
          {2, 0}
      };
    } else if (mode == Window::groups) {
      const auto before  = spent;
      auto       extra   = probe_groups(parent_frame(),
                                frame,
                                opt,
                                sites,
                                scratch.path / "probe.nets",
                                probe_limit,
                                probes,
                                spent,
                                base.work_limit ? base.work_limit - initial_work : 0);
      probe_work        += spent - before;
      if (extra.empty()) {
        continue;
      }
      // With several open broadcasts, let short neighboring nets trade tracks
      // first. On the last broadcast start with the narrowest full window.
      windows = {
          {1, 0},
          {2, 8}
      };
      if (sites.size() > 1) {
        std::swap(windows[0], windows[1]);
      }
      sites.insert(sites.end(), extra.begin(), extra.end());
    } else if (mode == Window::history) {
      windows = {
          {2, 0},
          {5, 0}
      };
    }
    auto window = windows.begin();
    while (window != windows.end()) {
      if (attempts == trials || layouts[best].blocked.empty() || (base.work_limit && initial_work + spent >= base.work_limit)) {
        break;
      }
      const auto [width, neighbor_limit] = *window++;
      const bool direct = mode == Window::batch && width == 0;
      if (!endpoint_batch && mode == Window::batch && !direct && retry_fixed.empty()) {
        sites = terminal_sites(root, tech, batch, size_t(batch_terminals));
        if (sites.empty()) {
          break;
        }
      }
      auto trial_sites = sites;
      if (mode == Window::history) {
        for (const auto& h : history) {
          if (std::ranges::any_of(layouts[parent].blocked, [&](const auto& p) { return p.net == h.net; })) {
            trial_sites.push_back(h);
          }
        }
      }
      auto                  fp = parent_frame();
      std::set<std::string> selected;
      if (endpoint_batch > 0) {
        ++endpoint_attempts;
        for (auto i : endpoint_nets) {
          auto& net = fp.nets[i];
          if (!retry_fixed.contains(net.name.str())) {
            net.wires.clear();
            selected.insert(net.name.str());
          }
        }
        if (selected.empty()) {
          break;
        }
      } else if (direct) {
        for (const auto& pin : batch) {
          selected.insert(pin.net);
        }
      } else {
        selected = release_window(fp, std::move(trial_sites), retry_fixed.empty() ? fixed : retry_fixed, layers,
                                  width * pitch, neighbor_limit);
      }
      ++attempts;
      const auto stem = scratch.path / std::to_string(attempts);
      const auto list = stem.string() + ".nets";
      write_selection(list, selected);
      Frame trial;
      trial.output_def = stem.string() + ".def";
      trial.lefs       = frame.lefs;
      trial.floorplan  = std::make_shared<const ph::Floorplan>(std::move(fp));
      trial.pin_slack  = frame.pin_slack;
      opt.only         = list;
      if (!base.verify_report.empty()) {
        opt.verify_report = trial.output_def + ".tsv";
      }
      opt.work_limit = base.work_limit ? base.work_limit - initial_work - spent : 0;
      ph::Floorplan routed;
      auto          patch   = route_frame(trial, opt, &routed);
      const auto    work    = expansions(patch.stats);
      spent                += work;
      bool fixed_unchanged  = routed.components == root.components && routed.nets.size() == root.nets.size()
                             && routed.nets.size() == trial.floorplan->nets.size();
      for (size_t i = 0; fixed_unchanged && i < routed.nets.size(); ++i) {
        const auto& before = trial.floorplan->nets[i];
        const auto& after  = routed.nets[i];
        fixed_unchanged    = root.nets[i].name == after.name && root.nets[i].connections == after.connections
                          && (selected.contains(before.name.str()) || before.wires == after.wires);
      }
      if (joint_checks > 0 && fixed_unchanged
          && std::ranges::all_of(patch.verify_findings, [](const auto& f) { return f.kind == "no-wires"; })) {
        collect_window_choices(choices, root, routed, selected, patch.access);
      }
      w.StartObject();
      bool reopened = false;
      if (mode == Window::batch) {
        if (endpoint_batch > 0) {
          w.Key("endpoint_attempt");
          w.Int(endpoint_attempts);
        } else {
          w.Key("batch_nets");
          w.Uint64(batch.size());
          w.Key("batch_window_sites");
          w.Int(width);
        }
        const auto newly_open = reconcile_batch(patch, layouts[parent].blocked);
        w.Key("reopened");
        w.Uint64(newly_open.size());
        reopened = !newly_open.empty();
        if (reopened) {
          if (retry_fixed.empty()) {
            retry_fixed = fixed;
          }
          retry_fixed.insert(newly_open.begin(), newly_open.end());
        }
      }
      if (mode == Window::terminals) {
        w.Key("terminal_window_sites");
        w.Int(width);
      }
      if (mode == Window::groups) {
        w.Key("group_window_sites");
        w.Int(width);
      }
      w.Key("selected");
      w.Uint64(selected.size());
      w.Key("fixed_unchanged");
      w.Bool(fixed_unchanged);
      w.Key("expansions");
      w.Int64(work);
      w.Key("findings");
      w.StartObject();
      for (const auto& [name, count] : patch.findings) {
        w.Key(name.c_str());
        w.Int64(count);
      }
      w.EndObject();
      w.EndObject();
      if (reopened) {
        fs::remove(trial.output_def);
        if (!direct && fixed_unchanged && patch.findings.size() == 1 && patch.findings.contains("verify_nets_without_wires")
            && (!endpoint_batch || endpoint_attempts < 3)) {
          --window;  // Keep each newly opened neighbor's original wires fixed for the retry.
        }
        continue;
      }
      if (!only_opens(patch) || !fixed_unchanged) {
        fs::remove(trial.output_def);
        continue;
      }
      const auto remaining = patch.blocked_pins.size();
      if (mode == Window::batch && remaining >= layouts[parent].blocked.size()) {
        fs::remove(trial.output_def);
        continue;
      }
      history.insert(history.end(), patch.blocked_pins.begin(), patch.blocked_pins.end());
      if (remaining > layouts[best].blocked.size() || !seen.insert(signature(patch.blocked_pins)).second) {
        fs::remove(trial.output_def);
        continue;
      }
      const size_t index = layouts.size();
      layouts.push_back({trial.output_def,
                         parent,
                         std::move(selected),
                         std::move(patch.blocked_pins),
                         std::move(patch.access),
                         std::move(patch.findings),
                         std::move(patch.verify_findings)});
      if (mode == Window::batch) {
        best = index;
        break;
      }
      queue.emplace_back(index, Window::local);
      queue.emplace_back(index, Window::history);
      if (remaining < layouts[best].blocked.size()) {
        best = index;
        if (remaining && mode == Window::terminals) {
          queue.emplace_front(best, Window::terminals);
          break;
        } else if (remaining && probes < probe_limit) {
          queue.emplace_front(best, Window::groups);
          if (mode == Window::groups) {
            break;
          }
        }
      }
    }
    if (mode == Window::batch) {
      queue.emplace_front(best, Window::batch);
    }
    if (parent != best && mode == Window::history && !layouts[best].blocked.empty()
        && (base.work_limit == 0 || initial_work + spent < base.work_limit)) {
      queue.emplace_back(best, Window::history);
    }
  }

  int timing_trials = 0, timing_accepted = 0;
  const bool                   timing_only = layouts[best].blocked.empty() && timing_margin_ps > 0;
  std::optional<ph::Floorplan> recovered;
  if (best && (timing_only || (!choices.empty() && !layouts[best].blocked.empty()))) {
    recovered.emplace(ph::read_def(layouts[best].file.string()));
  }
  if (timing_only) {
    // Keep connectivity-recovery candidates out of the timing pass. Its trials
    // all start from the same connected layout and preserve the handoff wires.
    choices.clear();
  }
  if (timing_only && attempts < trials && (!base.work_limit || initial_work + spent < base.work_limit)) {
    const auto&      current = recovered ? *recovered : root;
    const auto       targets = timing_targets(current, frame, tech, timing_margin_ps);
    Endpoint_batches timing_endpoints;
    timing_endpoints.prepare(current, targets, fixed, resolve_clock_list(current, base.clock_nets));
    const size_t batch_size = endpoint_batch > 0 ? size_t(endpoint_batch) : 8;
    while (attempts < trials && (!base.work_limit || initial_work + spent < base.work_limit)) {
      const auto selected_indices = timing_endpoints.take(current, targets, batch_size);
      if (selected_indices.empty()) {
        break;
      }
      auto                  fp = current;
      std::set<std::string> selected;
      for (auto i : selected_indices) {
        fp.nets[i].wires.clear();
        selected.insert(fp.nets[i].name.str());
      }
      ++attempts;
      ++timing_trials;
      const auto stem = scratch.path / ("timing-" + std::to_string(timing_trials));
      Frame trial;
      trial.output_def = stem.string() + ".def";
      trial.lefs = frame.lefs;
      trial.floorplan = std::make_shared<const ph::Floorplan>(std::move(fp));
      trial.pin_slack = frame.pin_slack;
      Settings timing = opt;
      timing.only = stem.string() + ".nets";
      write_selection(timing.only, selected);
      timing.recovery_only = false;
      timing.final_passes = 0;
      timing.ripup = 0;
      timing.anchor_frac = 0;
      timing.tile_move = false;
      timing.verify = true;
      timing.work_limit = base.work_limit ? base.work_limit - initial_work - spent : 0;
      if (!base.verify_report.empty()) {
        timing.verify_report = trial.output_def + ".tsv";
      }
      ph::Floorplan routed;
      auto patch = route_frame(trial, timing, &routed);
      const auto work = expansions(patch.stats);
      spent += work;
      bool fixed_unchanged  = routed.components == current.components && routed.nets.size() == current.nets.size()
                              && routed.nets.size() == trial.floorplan->nets.size();
      for (size_t i = 0; fixed_unchanged && i < routed.nets.size(); ++i) {
        const auto& before = trial.floorplan->nets[i];
        const auto& after = routed.nets[i];
        fixed_unchanged    = current.nets[i].name == after.name && current.nets[i].connections == after.connections
                             && (selected.contains(before.name.str()) || before.wires == after.wires);
      }
      if (fixed_unchanged && patch.blocked_pins.empty() && patch.findings.empty() && patch.verify_findings.empty()) {
        collect_window_choices(choices, current, routed, selected, patch.access);
      }
      fs::remove(trial.output_def);
      if (!base.verify_report.empty()) {
        fs::remove(timing.verify_report);
      }
    }
  }

  w.EndArray();
  if (!choices.empty() && (!layouts[best].blocked.empty() || timing_only)) {
    auto current = recovered ? std::move(*recovered) : root;
    if (best && !timing_only) {
      std::set<std::string> changed;
      for (size_t i = best; i; i = layouts[i].parent) {
        changed.insert(layouts[i].changed.begin(), layouts[i].changed.end());
      }
      collect_window_choices(choices, current, root, changed, result.access);
    }
    Frame joint;
    joint.output_def = (scratch.path / "joint.def").string();
    joint.lefs       = frame.lefs;
    joint.pin_slack  = frame.pin_slack;
    Settings verify  = base;
    if (!base.verify_report.empty()) {
      verify.verify_report = joint.output_def + ".tsv";
    }
    auto mixed = combine_window_choices(choices,
                                        std::move(current),
                                        joint,
                                        verify,
                                        layouts[best].blocked,
                                        joint_checks,
                                        timing_only ? timing_margin_ps : 0);
    w.Key("joint_checks");
    w.Int(mixed.checks);
    w.Key("joint_states");
    w.Uint64(mixed.states);
    w.Key("joint_nogoods");
    w.Uint64(mixed.nogoods);
    w.Key("timing_only");
    w.Bool(timing_only);
    w.Key("joint_changed_nets");
    w.Uint64(mixed.changed.size());
    if (timing_only) {
      timing_accepted = int(mixed.changed.size());
    }
    if (!mixed.changed.empty()) {
      auto& patch = mixed.checked;
      layouts.push_back({joint.output_def,
                         best,
                         std::move(mixed.changed),
                         std::move(patch.blocked_pins),
                         std::move(patch.access),
                         std::move(patch.findings),
                         std::move(patch.verify_findings)});
      best = layouts.size() - 1;
    }
  }
  w.Key("final_open");
  w.Uint64(layouts[best].blocked.size());
  w.Key("trials");
  w.Int(attempts);
  w.Key("timing_trials");
  w.Int(timing_trials);
  w.Key("timing_accepted_nets");
  w.Int(timing_accepted);
  w.Key("expansions");
  w.Int64(spent);
  w.Key("probes");
  w.Int(probes);
  w.Key("probe_expansions");
  w.Int64(probe_work);
  w.Key("wall_s");
  w.Double(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
  w.Key("cpu_s");
  w.Double(double(std::clock() - cpu) / CLOCKS_PER_SEC);
  w.EndObject();
  std::ofstream report(dir / "post_window.json");
  report.exceptions(std::ios::failbit | std::ios::badbit);
  report << log.GetString() << '\n';
  report.close();
  if (best) {
    std::vector<size_t> chain;
    for (size_t i = best; i; i = layouts[i].parent) {
      chain.push_back(i);
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      auto& step = layouts[*it];
      std::erase_if(result.access, [&](const auto& a) { return step.changed.contains(a.net); });
      result.access.insert(result.access.end(),
                           std::make_move_iterator(step.access.begin()),
                           std::make_move_iterator(step.access.end()));
    }
    result.findings        = std::move(layouts[best].findings);
    result.verify_findings = std::move(layouts[best].details);
    result.blocked_pins    = std::move(layouts[best].blocked);
    fs::rename(layouts[best].file, output);
    if (!base.verify_report.empty()) {
      fs::rename(layouts[best].file.string() + ".tsv", base.verify_report);
    }
  }
}
}  // namespace livehd::routing
