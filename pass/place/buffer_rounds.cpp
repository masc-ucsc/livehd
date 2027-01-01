// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "buffer_rounds.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <utility>

#include "pass/timing/window.hpp"
#include "placement_technology.hpp"
#include "repair_internal.hpp"
#include "stage_mem.hpp"

namespace livehd::placement {
Tree_drivers changed_trees(const gcell::Buffer_assignments& best, const gcell::Buffer_assignments& next) {
  Tree_drivers changed;
  for (const auto& [driver, tree] : next) {
    const auto was = best.find(driver);
    // Branches refer to sinks by index. The same indices can now drive different pins.
    if (was == best.end() || was->second.sinks != tree.sinks || was->second.topology != tree.topology || was->second.forks != tree.forks
        || was->second.masters != tree.masters || (tree.masters.empty() && was->second.master != tree.master)) {
      changed.insert(driver);
    }
  }
  for (const auto& [driver, tree] : best) {
    if (!next.contains(driver)) {
      changed.insert(driver);
    }
  }
  return changed;
}

namespace {
double lacking(const std::optional<double>& slack) { return std::min(0., slack.value_or(0)); }
std::string_view cell_of(std::string_view pin) { return pin.substr(0, pin.rfind(':')); }
}  // namespace

void Reached_slack::add(const Timing_feedback& kept) {
  setup = std::max(setup, lacking(kept.wns));
  setup_total = std::max(setup_total, lacking(kept.tns));
  hold = std::max(hold, lacking(kept.hold_wns));
}

Setup_noise::Setup_noise(double period, double missing_tns) : wns(5e-4 * period), tns(std::max(-2e-3 * missing_tns, .01 * period)) {}

std::vector<std::string_view> plan_refusals(const Timing_feedback& best, const Reached_slack& reached, const Timing_feedback& next, double least_area,
                                            Plan_goal goal) {
  const auto unavailable
      = [](const std::optional<double>& before, const std::optional<double>& now) { return now ? !std::isfinite(*now) : before.has_value(); };
  if (!std::isfinite(next.delay) || !std::isfinite(next.area) || unavailable(best.wns, next.wns) || unavailable(best.tns, next.tns)
      || unavailable(best.hold_wns, next.hold_wns)) {
    return {"no_timing"};
  }
  // The longest path anywhere may grow, as paths with slack pay for room.
  constexpr double kTotalPart = 2e-3, kPeriodPart = .01, kMaterialPart = .01, kHoldPart = .05, kHoldPrice = 4;
  const double period = best.clock_period > 0 ? best.clock_period : best.delay;
  const double wns = lacking(next.wns) - lacking(best.wns), tns = lacking(next.tns) - lacking(best.tns);
  const auto [least_wns, least_tns] = Setup_noise(period, lacking(best.tns));
  const bool faster = wns > least_wns || tns > least_tns;
  std::vector<std::string_view> refusals;
  if (best.lost_clock(next)) {
    return {"clock_coverage"};
  }
  if (lacking(next.wns) < (reached.setup < 0 ? reached.setup - least_wns : 0)) {  // a clock that was met stays met
    refusals.emplace_back("setup_wns");
  }
  if (lacking(next.tns) < reached.setup_total - least_tns) {
    refusals.emplace_back("setup_tns");
  }
  // Retain the characterized hold limits when a separate early corner is
  // available. A single-corner estimate can spend hold for setup or area.
  const double hold = lacking(best.hold_wns);
  double least_hold = hold - least_wns;
  if (goal == Plan_goal::joint) {
    least_hold = hold < 0 ? std::min(reached.hold - kPeriodPart * period, hold - wns / kHoldPrice) : 0;
  } else if (faster) {
    least_hold = reached.hold - kHoldPart * best.critical_path_ps() / best.time_unit_ps;
  }
  if (lacking(next.hold_wns) < least_hold && !best.trades_hold_for_gain(next)) {
    refusals.emplace_back("hold_wns");
  }
  const bool material = (wns > least_wns && wns >= -kMaterialPart * lacking(best.wns)) || (tns > least_tns && tns >= -kMaterialPart * lacking(best.tns));
  if (!material && (next.violations > best.violations * (1 + kTotalPart) || next.electrical_excess > best.electrical_excess * (1 + kTotalPart) + 1e-6)) {
    refusals.emplace_back("electrical");
  }
  if ((!faster || goal == Plan_goal::room) && !(next.area < best.area - least_area)) {
    refusals.emplace_back("no_improvement");
  }
  return refusals;
}

std::vector<std::string_view> size_refusals(const Timing_feedback& before, const Timing_feedback& after) {
  constexpr double kAreaPart = 1e-6, kDelayPart = .01;
  Reached_slack reached;
  reached.add(before);
  auto refusals = plan_refusals(before, reached, after, kAreaPart * before.area, Plan_goal::joint);
  const double period = before.clock_period > 0 ? before.clock_period : before.delay;
  const double later = before.wns ? 0 : after.delay - before.delay;
  if (after.violations < before.violations || after.electrical_excess < before.electrical_excess - 1e-6 || later < -kDelayPart * period) {
    std::erase(refusals, "no_improvement");
  }
  if (later > kDelayPart * period) {
    refusals.insert(refusals.begin(), "max_delay");
  }
  return refusals;
}

Tree_drivers worse_trees(const Timing_feedback& best, const Timing_feedback& next, const gcell::Buffer_assignments& best_trees,
                         const gcell::Buffer_assignments& next_trees, const Tree_drivers& changed, bool hold) {
  std::map<std::string, std::string_view, std::less<>> owner, behind;  // by pin, and by cell for the repeaters; by cell for the loads
  for (const auto& driver : changed) {
    owner.emplace(driver, driver);
    for (const auto* trees : {&best_trees, &next_trees}) {
      if (const auto tree = trees->find(driver); tree != trees->end()) {
        for (const auto* names : {&tree->second.sinks, &tree->second.instances}) {
          for (const auto& name : *names) {
            owner.emplace(name, driver);
          }
        }
        for (const auto& sink : tree->second.sinks) {
          behind.emplace(cell_of(sink), driver);
        }
      }
    }
  }
  Tree_drivers worse;
  next.for_each_pin([&](const auto& label, const auto& pin) {
    if (pin.clock) {
      return;
    }
    const auto* was = best.find_label(label);
    const auto less
        = [](const std::optional<double>& now, const std::optional<double>& before) { return now && before && *now < std::min(0., *before) - 1e-6; };
    const bool slower = was && (less(pin.slack, was->slack) || (hold && less(pin.hold_slack, was->hold_slack)));
    const bool stressed = pin.violations > (was ? was->violations : 0) || pin.electrical_excess > (was ? was->electrical_excess : 0) + 1e-6;
    if (!slower && !stressed) {
      return;
    }
    const std::string name(label);
    auto at = owner.find(name);
    if (at == owner.end()) {
      at = owner.find(cell_of(name));
    }
    if (at == owner.end() && stressed) {  // the output of a load that its input now reaches with a slower edge
      if (at = behind.find(cell_of(name)); at == behind.end()) {
        return;
      }
    }
    if (at != owner.end()) {
      worse.emplace(at->second);
    }
  });
  return worse;
}

Tree_drivers crowding_trees(const physical::Floorplan& frame, const gcell::Hints& plan, const Legroute_plan_report& checked, const Tree_drivers& changed) {
  Tree_drivers crowding;
  const auto short_of_tracks = [&](const std::string& net) {
    const auto way = plan.nets.find(net);
    return way != plan.nets.end() && (way->second.pressure > 1 || way->second.kind == gcell::Hints::unresolved);
  };
  const auto in_full_tile = [&](int tile) {
    const int col = tile % plan.cols, row = tile / plan.cols;
    return std::ranges::any_of(checked.full_gcells, [&](const auto& full) {
      const int reach = full.term == "density" ? 2 : 0;  // the density limit is one of the 5 x 5 gcells around it
      return !full.term.starts_with("route") && std::abs(full.col - col) <= reach && std::abs(full.row - row) <= reach;
    });
  };
  for (const auto& driver : changed) {
    const auto found = plan.buffers.find(driver);
    if (found != plan.buffers.end()
        && (std::ranges::any_of(found->second.instances, [&](const auto& stage) { return short_of_tracks(gcell::stage_net(stage)); })
            || std::ranges::any_of(found->second.topology.branches, in_full_tile, &gcell::Buffer_branch::tile))) {
      crowding.insert(driver);
    }
  }
  for (const auto& net : frame.nets) {  // the part of a tree before its stages has the name of the net
    if (short_of_tracks(net.name.str())) {
      for (const auto& connection : net.connections) {
        if (const auto driver = changed.find(physical::connection_label(connection)); driver != changed.end()) {
          crowding.insert(*driver);
        }
      }
    }
  }
  return crowding;
}

namespace {
// After a timed batch only changed loads, margins, slews or nearby site
// reservations justify another choice. The first visit covers every tree.
// Never infer a load change from design WNS.
Tree_drivers unchanged_trees(const Timing_feedback& before, const Timing_feedback& after, const gcell::Hints& old, const gcell::Hints& next,
                             const Tree_drivers& changed) {
  std::set<int> touched;
  for (const auto& driver : changed) {
    for (auto* plan : {&old, &next}) {
      if (const auto it = plan->buffers.find(driver); it != plan->buffers.end()) {
        for (const auto& branch : it->second.topology.branches) {
          touched.insert(branch.tile);
        }
      }
    }
  }
  const auto same = [&](const std::string& name) {
    const auto* a = before.find_label(name);
    const auto* b = after.find_label(name);
    if (!a || !b) {
      return false;
    }
    return a->slack == b->slack && a->hold_slack == b->hold_slack && a->slew == b->slew && a->load_ff == b->load_ff && a->capacitance_ff == b->capacitance_ff
           && a->violations == b->violations && a->electrical_excess == b->electrical_excess;
  };
  Tree_drivers settled;
  for (const auto& [name, tree] : next.buffers) {
    if (changed.contains(name) || !same(name) || !std::ranges::all_of(tree.sinks, same)) {
      continue;
    }
    if (std::ranges::none_of(tree.topology.branches, [&](const auto& b) { return touched.contains(b.tile); })) {
      settled.insert(name);
    }
  }
  return settled;
}
}  // namespace

Buffer_rounds revise_buffer_plan(const physical::Floorplan& frame, std::shared_ptr<const gcell::Hints> best, const Round_steps& steps, unsigned rounds,
                                 bool log, Repair_result& expanded, Virtual_expansion& stats) {
  constexpr double kRoomPart = .01;    // of the area of all planned repeaters
  constexpr double kLeastArea = 1e-6;  // of the design: more than its sum can be off
  Buffer_rounds report;
  Reached_slack reached;
  reached.add(*expanded.timing);
  for (const bool narrow : {false, true}) {
    if (steps.local && narrow) {
      break;
    }
    Tree_drivers settled;  // no other tree for these
    Tree_drivers stable;
    unsigned realized = 0, crowded = 0;  // plans; one that lacks room is neither built nor timed
    while (realized < rounds && crowded <= rounds && (steps.local || narrow || lacking(expanded.timing->wns) < 0)) {
      Legroute_plan_report checked;
      auto fixed = settled;
      fixed.insert(stable.begin(), stable.end());
      // When every path clears the window, an extra stage only spends
      // sites and tracks to improve a path that already has ample slack.
      const auto& incumbent = *expanded.timing;
      const bool outside = steps.local
                           && (steps.window_percent <= 0
                               || (incumbent.clock_period > 0 && incumbent.wns
                                   && *incumbent.wns > livehd::timing::window_limit(incumbent.clock_period, *incumbent.wns, steps.window_percent)));
      const bool room_only = narrow || outside;
      const char* kind = room_only ? "room" : steps.local ? "time and room" : "time";
      auto next = std::make_shared<gcell::Hints>(steps.plan({best, std::move(fixed), room_only, steps.local && !room_only}, incumbent, checked));
      const auto changed = changed_trees(best->buffers, next->buffers);
      if (changed.empty()) {
        break;
      }
      const auto was_settled = settled.size();
      const auto tell = [&](std::string_view what) {
        if (log) {
          std::print(stderr, "late buffer plan: revision {} for {}: {} trees changed, {}; {} trees settled\n", realized + crowded, kind, changed.size(), what,
                     settled.size() - was_settled);
        }
      };
      if (checked.overflow_tracks || checked.unrouted || checked.hard_pin_full_gcells || checked.pin_full_gcells || checked.density_full_gcells) {
        ++crowded;
        settled.merge(crowding_trees(frame, *next, checked, changed));
        tell(std::format("but {} tracks, {} nets and {} gcells lack room", checked.overflow_tracks, checked.unrouted,
                         checked.hard_pin_full_gcells + checked.pin_full_gcells + checked.density_full_gcells));
        if (settled.size() == was_settled) {
          break;  // the same plan again
        }
        continue;
      }
      ++realized;
      ++report.plans;
      Virtual_expansion trial_stats;
      Repair_result trial;
      try {
        trial = steps.realize(next, trial_stats);
      } catch (const Unrealizable_tree& refused) {  // the best plan stands: go on without this tree
        if (changed.contains(refused.driver)) {
          settled.insert(refused.driver);
        }
        tell(refused.what());
        if (settled.size() == was_settled) {
          break;
        }
        continue;
      }
      if (!trial.timing) {
        break;
      }
      const auto refusals
          = plan_refusals(*expanded.timing, reached, *trial.timing, steps.local ? kLeastArea * expanded.timing->area : kRoomPart * steps.area(best->buffers),
                          !steps.local ? Plan_goal::either
                          : room_only  ? Plan_goal::room
                                       : Plan_goal::joint);
      const bool better = refusals.empty();
      if (!better) {
        settled.merge(worse_trees(*expanded.timing, *trial.timing, best->buffers, next->buffers, changed, std::ranges::contains(refusals, "hold_wns")));
      }
      if (log) {
        std::string verdict = better ? "kept" : "refused for";
        for (const auto refusal : refusals) {
          verdict += " ";
          verdict += refusal;
        }
        const auto told = [](const Timing_feedback& timing, unsigned buffers) {
          return std::format("{:.2f} ps (total {:.0f} ps, hold {:.2f} ps, {} pins over a limit, {} buffers, area {:.1f})",
                             timing.wns.value_or(0) * timing.time_unit_ps, timing.tns.value_or(0) * timing.time_unit_ps,
                             timing.hold_wns.value_or(0) * timing.time_unit_ps, timing.violations, buffers, timing.area);
        };
        tell(std::format("{} setup slack {} after {}: {}", steps.projected ? "projected" : "realized", told(*trial.timing, trial_stats.buffers),
                         told(*expanded.timing, stats.buffers), verdict));
      }
      if (better) {
        if (steps.local) {
          stable = unchanged_trees(*expanded.timing, *trial.timing, *best, *next, changed);
          settled.clear();  // the new timing and site reservations can make a refused alternative legal
        }
        ++report.kept;
        reached.add(*trial.timing);
        std::swap(expanded, trial);
        stats = trial_stats;
        best = std::move(next);
      }
      if (!better && settled.size() == was_settled) {
        break;  // the same plan again
      }
    }
  }
  report.plan = std::move(best);
  return report;
}

Buffer_rounds revise_buffer_plan(Result& frame, const Options& options, const Options& late, const Evaluate& evaluate, unsigned rounds, bool log,
                                 Repair_result& expanded, Virtual_expansion& stats, const Project_trees& project) {
  if (!rounds || !frame.buffer_plan || frame.buffer_plan->buffers.empty() || !expanded.timing) {
    return {};
  }
  auto guides = options;
  // Clock siting can fill a pin tile even with no new branch in it.
  // Allow the first projected revision to repair that local shortage.
  // A timing rejection can be specific to a tree. Keep the repaired
  // locations as a trial seed across revisions so the next set of trees
  // can use the same space. Every revision must pass capacity and timing
  // on that seed before any pose is published.
  const bool can_repair = project && options.clock_after_gr && options.local_sizing && !frame.cells_legal && options.legroute_repair_passes;
  guides.legroute_repair_passes = can_repair ? 1 : 0;
  Staged_poses pending;
  std::optional<Result> shifted;
  const auto seed = [&]() -> const Result& { return shifted ? *shifted : frame; };
  auto& route = guides.legroute_options;
  route.keep_edge_capacity = true;
  route.rescue_pops = options.legroute_rescue_pops;
  route.buffer_drive = global_buffer_drive(options, *frame.graph, &frame.floorplan);
  const auto cells = detail::inventory(options, options.technology().lef);
  Round_steps steps;
  steps.plan = [&](Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked) {
    route.retained_guides = revision.plan;
    route.buffer_drive.revision = std::make_shared<const Plan_revision>(std::move(revision));
    auto trial = seed();
    auto plan = clock_sited_buffer_plan(trial, guides, timing, evaluate, checked, &pending);
    if (guides.legroute_repair_passes && !pending.poses.empty()) {
      shifted.emplace(std::move(trial));
    }
    guides.legroute_repair_passes = 0;
    return plan;
  };
  steps.projected = bool(project);
  steps.realize = [&](std::shared_ptr<gcell::Hints> plan, Virtual_expansion& trial_stats) {
    if (project) {
      Repair_result trial;
      trial.timing = project(seed(), plan->buffers);
      for (const auto& [driver, tree] : plan->buffers) {
        trial_stats.buffers += tree.instances.size();
      }
      return trial;
    }
    // The router and the last trial leave gigabytes of free memory behind, and a trial takes the most memory of the flow.
    debug::phase_mem::trim(/*default_on=*/true);
    auto trial = frame;
    trial.buffer_plan = std::move(plan);
    trial_stats.choices = stats.choices;
    return expand_virtual_buffers(std::move(trial), late, evaluate, &trial_stats);
  };
  steps.area = [&](const gcell::Buffer_assignments& trees) {
    double area = 0;
    for (const auto& [driver, tree] : trees) {
      for (size_t k = 0; k < tree.instances.size(); ++k) {
        const auto cell = cells.find(tree.masters.empty() ? tree.master : tree.masters[k]);
        area += cell == cells.end() ? 0 : cell->second.area;
      }
    }
    return area;
  };
  steps.local = options.local_sizing;
  steps.window_percent = options.timing_max_cell_percent > 0 ? options.timing_window_percent : 0;
  auto report = revise_buffer_plan(frame.floorplan, frame.buffer_plan, steps, rounds, log, expanded, stats);
  if (report.kept && shifted) {
    expanded.moved_cells = pending.poses.size();
    pending.publish();
    frame = std::move(*shifted);
  }
  return report;
}
}  // namespace livehd::placement
