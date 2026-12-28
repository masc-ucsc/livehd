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

#include "placement_technology.hpp"
#include "repair_internal.hpp"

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

std::vector<std::string_view> plan_refusals(const Timing_feedback& best, const Reached_slack& reached, const Timing_feedback& next, double least_area) {
  const auto unavailable
      = [](const std::optional<double>& before, const std::optional<double>& now) { return now ? !std::isfinite(*now) : before.has_value(); };
  if (!std::isfinite(next.delay) || unavailable(best.wns, next.wns) || unavailable(best.tns, next.tns) || unavailable(best.hold_wns, next.hold_wns)) {
    return {"no_timing"};
  }
  // Differences below these say nothing: the wires are estimates. The longest path anywhere may grow, as paths with slack pay for room.
  constexpr double kSlackPart = 5e-4, kTotalPart = 2e-3, kPeriodPart = .01, kMaterialPart = .01, kHoldPs = 50, kHoldPart = .1;
  const double period = best.clock_period > 0 ? best.clock_period : best.delay;
  const double wns = lacking(next.wns) - lacking(best.wns), tns = lacking(next.tns) - lacking(best.tns);
  const double least_wns = kSlackPart * period, least_tns = std::max(-kTotalPart * lacking(best.tns), kPeriodPart * period);
  const bool faster = wns > least_wns || tns > least_tns;
  std::vector<std::string_view> refusals;
  if (lacking(next.wns) < (reached.setup < 0 ? reached.setup - least_wns : 0)) {  // a clock that was met stays met
    refusals.emplace_back("setup_wns");
  }
  if (lacking(next.tns) < reached.setup_total - least_tns) {
    refusals.emplace_back("setup_tns");
  }
  // Hold is repaired later, on the routed wires, for area. So only a faster plan may cost some of it.
  if (lacking(next.hold_wns) < (faster ? reached.hold - std::min(kHoldPs / best.time_unit_ps, kHoldPart * period) : lacking(best.hold_wns) - least_wns)) {
    refusals.emplace_back("hold_wns");
  }
  const bool material = (wns > least_wns && wns >= -kMaterialPart * lacking(best.wns)) || (tns > least_tns && tns >= -kMaterialPart * lacking(best.tns));
  if (!material && (next.violations > best.violations * (1 + kTotalPart) || next.electrical_excess > best.electrical_excess * (1 + kTotalPart) + 1e-6)) {
    refusals.emplace_back("electrical");
  }
  if (!faster && !(next.area < best.area - least_area)) {
    refusals.emplace_back("no_improvement");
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

Buffer_rounds revise_buffer_plan(const physical::Floorplan& frame, std::shared_ptr<const gcell::Hints> best, const Round_steps& steps, unsigned rounds,
                                 bool log, Repair_result& expanded, Virtual_expansion& stats, std::deque<Repair_result>& replaced) {
  constexpr double kRoomPart = .01;  // of the area of all planned repeaters
  Buffer_rounds report;
  Reached_slack reached;
  reached.add(*expanded.timing);
  for (const bool narrow : {false, true}) {
    const char* kind = narrow ? "room" : "time";
    Tree_drivers settled;                // no other tree for these
    unsigned realized = 0, crowded = 0;  // plans; one that lacks room is neither built nor timed
    while (realized < rounds && crowded <= rounds && (narrow || lacking(expanded.timing->wns) < 0)) {
      Legroute_plan_report checked;
      auto next = std::make_shared<gcell::Hints>(steps.plan({best, settled, narrow}, *expanded.timing, checked));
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
      const auto refusals = plan_refusals(*expanded.timing, reached, *trial.timing, kRoomPart * steps.area(best->buffers));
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
          return std::format("{:.2f} ps (total {:.0f} ps, {} buffers, area {:.1f})", timing.wns.value_or(0) * timing.time_unit_ps,
                             timing.tns.value_or(0) * timing.time_unit_ps, buffers, timing.area);
        };
        tell(std::format("realized setup slack {} after {}: {}", told(*trial.timing, trial_stats.buffers), told(*expanded.timing, stats.buffers), verdict));
      }
      if (better) {
        ++report.kept;
        reached.add(*trial.timing);
        std::swap(expanded, trial);
        stats = trial_stats;
        best = std::move(next);
      }
      replaced.push_back(std::move(trial));
      if (!better && settled.size() == was_settled) {
        break;  // the same plan again
      }
    }
  }
  report.plan = std::move(best);
  return report;
}

Buffer_rounds revise_buffer_plan(const Result& frame, const Options& options, const Options& late, const Evaluate& evaluate, unsigned rounds, bool log,
                                 Repair_result& expanded, Virtual_expansion& stats, std::deque<Repair_result>& replaced) {
  if (!rounds || !frame.buffer_plan || frame.buffer_plan->buffers.empty() || !expanded.timing) {
    return {};
  }
  auto guides = options;
  guides.legroute_repair_passes = 0;  // the cells stay where the accepted verdict has them
  auto& route = guides.legroute_options;
  route.keep_edge_capacity = true;
  route.rescue_pops = options.legroute_rescue_pops;
  route.buffer_drive = global_buffer_drive(options, *frame.graph, &frame.floorplan);
  const auto cells = detail::inventory(options, options.technology().lef);
  Round_steps steps;
  steps.plan = [&](Plan_revision revision, const Timing_feedback& timing, Legroute_plan_report& checked) {
    route.retained_guides = revision.plan;
    route.buffer_drive.revision = std::make_shared<const Plan_revision>(std::move(revision));
    auto trial = frame;
    return clock_sited_buffer_plan(trial, guides, timing, evaluate, checked);
  };
  steps.realize = [&](std::shared_ptr<gcell::Hints> plan, Virtual_expansion& trial_stats) {
    auto trial = frame;
    trial.buffer_plan = std::move(plan);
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
  return revise_buffer_plan(frame.floorplan, frame.buffer_plan, steps, rounds, log, expanded, stats, replaced);
}
}  // namespace livehd::placement
