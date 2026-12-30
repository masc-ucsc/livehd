// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_tree.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "clock_trunk.hpp"
#include "clock_ways.hpp"
#include "pass/place/steiner_net.hpp"
#include "pass/timing/wire.hpp"

namespace livehd::pcrs {
static constexpr double touch = 1e-6;  // a place so little behind the edge of an obstacle is beside it

std::pair<double, double> clear_site(std::span<const Clock_obstacle> obstacles, double x, double y) {
  // Walk out of one obstacle after the other, nearest place first. Macros that touch form a row of them.
  using Place = std::tuple<double, double, double>;  // distance, x, y
  std::set<Place> open{
      {0, x, y}
  },
      seen;
  for (int steps = 0; !open.empty() && steps < 256; ++steps) {
    const auto place = *open.begin();
    open.erase(open.begin());
    if (!seen.insert(place).second) {
      continue;
    }
    const auto [distance, px, py] = place;
    const auto in = std::ranges::find_if(obstacles, [&](const Clock_obstacle& o) { return px > o.xl && px < o.xh && py > o.yl && py < o.yh; });
    if (in == obstacles.end()) {
      return {px, py};
    }
    for (const auto& [nx, ny] : {
             std::pair{in->xl,     py},
             std::pair{in->xh,     py},
             std::pair{    px, in->yl},
             std::pair{    px, in->yh}
    }) {
      open.emplace(std::abs(nx - x) + std::abs(ny - y), nx, ny);
    }
  }
  return {x, y};
}

std::vector<std::pair<double, double>> way_sites(std::span<const Clock_obstacle> obstacles, double x, double y, double to_x, double to_y,
                                                 std::span<const double> distances, double side_um) {
  // The places at one distance along a shortest way differ in how much of the distance is horizontal. From one stage to the next this
  // part grows by at most the distance between them. So the parts that stages can take form intervals, stage after stage.
  using Part = std::pair<double, double>;
  const double width = std::abs(to_x - x), height = std::abs(to_y - y), length = width + height;
  const double right = to_x < x ? -1 : 1, up = to_y < y ? -1 : 1;
  std::vector<double> at;
  std::vector<std::vector<Part>> free;
  std::vector<Part> parts{
      {0, 0}
  };
  for (const double wanted : distances) {
    const double before = at.empty() ? 0 : at.back(), distance = std::clamp(wanted, std::min(before, length), length);
    std::vector<Part> covered;
    for (const auto& o : obstacles) {
      const auto [left, end] = std::minmax({(o.xl - side_um - x) * right, (o.xh + side_um - x) * right});
      const auto [low, high] = std::minmax({(o.yl - y) * up, (o.yh - y) * up});
      if (const double from = std::max(left, distance - high) + touch, to = std::min(end, distance - low) - touch; from < to) {
        covered.emplace_back(from, to);
      }
    }
    std::ranges::sort(covered);
    std::vector<Part> next;
    double done = std::max(0., distance - height);  // everything before it is settled
    for (const auto& [least, most] : parts) {
      double from = std::max(least, done);
      const double to = std::min({most + distance - before, distance, width});
      for (const auto& [first, last] : covered) {
        if (last <= from || first >= to) {
          continue;
        }
        if (first >= from) {
          next.emplace_back(from, first);
        }
        from = last;
      }
      if (from <= to) {
        next.emplace_back(from, to);
      }
      done = std::max(done, to);
    }
    if (next.empty()) {
      return {};
    }
    parts = next;
    at.push_back(distance);
    free.push_back(std::move(next));
  }
  std::vector<std::pair<double, double>> sites(at.size());
  double part = width, distance = length;
  for (size_t i = at.size(); i-- > 0;) {
    const double least = part - (distance - at[i]), most = part, straight = length > 0 ? at[i] * width / length : 0;
    double best = most;
    bool found = false;
    for (const auto& [from, to] : free[i]) {
      if (std::max(from, least) <= std::min(to, most) + touch) {
        const double near = std::max(from, std::min(std::clamp(straight, std::min(least, most), most), to));
        if (!found || std::abs(near - straight) < std::abs(best - straight)) {
          best = near;
          found = true;
        }
      }
    }
    part = best;
    distance = at[i];
    sites[i] = {x + right * part, y + up * (distance - part)};
  }
  return sites;
}

void characterize_clock_driver(Clock_driver& driver, const liberty::timing::Cell& cell, std::optional<double> input_slew_ps) {
  driver.arcs.clear();
  driver.reference_slew_ps = 0;
  const auto in = cell.pins.find(driver.input), out = cell.pins.find(driver.output);
  if (in == cell.pins.end() || out == cell.pins.end()) {
    return;
  }
  driver.input_max_slew_ps = in->second.max_transition_ps.value_or(0);
  using liberty::timing::Arc;
  std::array<std::vector<const Arc*>, 2> edges;
  for (const auto& arc : out->second.arcs) {
    if (arc.related_pin != driver.input || (!arc.type.starts_with("combinational") && arc.type != "rising_edge" && arc.type != "falling_edge")
        || !arc.unsupported.empty()) {
      continue;
    }
    for (size_t t = 0; t < edges.size(); ++t) {
      if (arc.delay[t] && arc.slew[t]) {
        edges[t].push_back(&arc);
      }
    }
  }
  if (edges[0].empty() || edges[1].empty()) {
    return;
  }
  const auto& thresholds = cell.thresholds;
  // A FO4 buffer driven by another FO4 buffer gives a library-scaled reference
  // before the parent's size is known. Final STA propagates its actual input waveform.
  liberty::timing::Query query{0, 4 * driver.input_ff};
  for (int stage = 0; !input_slew_ps && stage < 2; ++stage) {
    double slew = 0;
    for (size_t t = 0; t < edges.size(); ++t) {
      for (const auto* arc : edges[t]) {
        slew = std::max(slew, arc->slew[t]->lookup(query));
      }
    }
    query.input_slew_ps = slew;
  }
  query.input_slew_ps = input_slew_ps.value_or(query.input_slew_ps);
  driver.reference_slew_ps = query.input_slew_ps;
  const auto delay = [&](double slew) {
    double ps = 0;
    for (size_t t = 0; t < edges.size(); ++t) {
      for (const auto* arc : edges[t]) {
        ps = std::max(ps, arc->delay[t]->lookup({slew, query.output_load_ff}));
      }
    }
    return ps;
  };
  driver.slew_gain = query.input_slew_ps > 0 ? std::max(0., delay(3 * query.input_slew_ps) - delay(query.input_slew_ps)) / (2 * query.input_slew_ps) : 0;
  for (size_t t = 0; t < edges.size(); ++t) {
    const auto factor
        = std::log(t == 0 ? (1 - thresholds.lower[t]) / (1 - thresholds.upper[t]) : thresholds.upper[t] / thresholds.lower[t]) / thresholds.slew_derate;
    for (const auto* arc : edges[t]) {
      driver.arcs.push_back({arc->delay[t]->output_load_slice(query), arc->slew[t]->output_load_slice(query), factor});
    }
  }
}

Clock_drive clock_drive(const Clock_driver& driver, double load_ff, double wire_ps) {
  if (driver.arcs.empty()) {
    const double ps = 1e-3 * driver.resistance_ohm * load_ff;
    return {driver.intrinsic_ps + ps, std::hypot(driver.reference_slew_ps, 2.2 * (ps + wire_ps))};
  }
  const liberty::timing::Query query{driver.reference_slew_ps, load_ff};
  Clock_drive result;
  for (const auto& arc : driver.arcs) {
    result.delay_ps = std::max(result.delay_ps, arc.delay.lookup(query));
    const double transition = std::max(0., arc.slew.lookup(query));
    result.slew_ps = std::max(result.slew_ps, std::hypot(transition, arc.wire_slew_factor * wire_ps));
  }
  return result;
}

namespace {
struct Load {
  size_t id;
  // Use the name of the first logical sink as a deterministic position tie breaker across levels.
  size_t first;
  double x, y, cap, max_slew;
};
struct Bounds {
  double xl, yl, xh, yh;
};
// A long wire with a stage wherever one makes it faster, horizontally and vertically.
struct Repeated_wire {
  std::array<double, 2> stage_um{}, ps_um{};
  size_t driver = 0;
  std::vector<double> ahead{};  // what one of its stages takes to drive each of the drivers
  // What a fast trunk is measured by.
  double slew_gain = 0, reference_slew_ps = 0;  // the mean of the drivers
  double area_price = 0;                        // ps of one clock pin for each um^2
};
// For a trunk that grows from the source.
struct Trunk_ways {
  std::optional<Repeated_wire> wire;
  std::vector<std::pair<double, double>> ends;                          // the source and the leaves
  std::vector<Clock_place> places;                                      // the ways between them
  std::map<std::vector<size_t>, std::vector<Clock_branch>> leaf_sizes;  // by the sinks of a leaf, one for each drive step
  // The trunk chosen for these inputs behind this source.
  std::vector<Trunk_pin> pins;
  std::tuple<std::string, double, double, size_t, std::vector<std::pair<std::string, double>>> source;
  std::optional<Trunk> trunk;
};

}  // namespace
struct Clock_plan_cache::State {
  const std::vector<Clock_driver>* library = nullptr;
  Clock_limits limits{};
  bool reuse_regions = false;
  std::vector<Clock_sink> membership;
  Clock_tree groups;
  std::map<std::string, double, std::less<>> leaf_wire_skew_ps;
  std::vector<Load> top;
  size_t first_leaf = 0;
  bool has_flops = false;
  std::map<std::vector<double>, std::optional<Clock_branch>> fits;
  Trunk_ways grown;
  // Whether the groups and the fits of one are right for the other.
  [[nodiscard]] bool same_groups(const State& other) const {
    return library == other.library && limits == other.limits && reuse_regions == other.reuse_regions && membership == other.membership;
  }
};
void Clock_plan_cache::follow(Clock_plan_cache&& before) {
  if (!state) {
    state = before.state;
  } else if (before.state && first->same_groups(*before.state)) {
    grouping_hits += !before.state->top.empty();
    first->fits.merge(before.state->fits);
    const size_t both = before.state->fits.size();  // what `first` had fitted as well
    fitted_stages -= both;
    reused_stages += both;
  }
  if (before.first) {
    first = before.first;
  }
  grouping_hits += before.grouping_hits;
  reused_stages += before.reused_stages;
  fitted_stages += before.fitted_stages;
}
namespace {
enum class Plan_depth { leaves, tree };

class Planner {
public:
  Planner(const std::vector<Clock_sink>& s, const std::vector<Clock_driver>& d, const Clock_limits& l, Clock_plan_cache* session)
      : sinks(s), drivers(d), limits(l), cache(session) {}

  Clock_tree run(std::optional<Clock_source> source, Plan_depth depth, bool reuse_regions = false) {
    std::vector<Load> ordinary, top;
    std::unordered_set<Pin_label> names;
    std::map<Pin_label, Name> fork_homes;
    for (size_t i = 0; i < sinks.size(); ++i) {
      const auto& s = sinks[i];
      if (s.name.empty() || !names.insert(s.name).second || !std::isfinite(s.x_um) || !std::isfinite(s.y_um) || !nonnegative(s.cap_ff)
          || !nonnegative(s.max_slew_ps) || !s.valid_downstream() || !nonnegative(s.insertion_ps) || !std::isfinite(s.wanted_ps)
          || !nonnegative(s.leaf_delay_ps)) {
        throw std::invalid_argument(
            std::format("invalid or duplicate clock sink {} (at {} um, {} {} fF, max slew {} ps, "
                        "downstream {}/{} ps, insertion {} ps, wanted {} ps, leaf delay {} ps)",
                        s.name.str(), s.x_um, s.y_um, s.cap_ff, s.max_slew_ps, s.downstream_ps, s.downstream_min_ps.value_or(s.downstream_ps), s.insertion_ps,
                        s.wanted_ps, s.leaf_delay_ps));
      }
      if (s.previous_position && (!std::isfinite(s.previous_position->first) || !std::isfinite(s.previous_position->second) || s.coupled_group.empty())) {
        throw std::invalid_argument("invalid previous position for clock-gate fork " + s.name);
      }
      if (!s.coupled_group.empty()) {
        const auto [owner, fresh] = fork_homes.emplace(s.coupled_group, s.chunk);
        if (!fresh && owner->second != s.chunk) {
          throw Clock_infeasible("discrete gate fork crosses clock chunks: " + s.coupled_group);
        }
        if (s.macro) {
          throw std::invalid_argument("a macro cannot belong to a discrete clock-gate fork");
        }
        auto [it, created] = groups.try_emplace(s.coupled_group, Bounds{s.x_um, s.y_um, s.x_um, s.y_um});
        auto& b = it->second;
        b.xl = std::min(b.xl, s.x_um);
        b.xh = std::max(b.xh, s.x_um);
        b.yl = std::min(b.yl, s.y_um);
        b.yh = std::max(b.yh, s.y_um);
        ++group_sizes[s.coupled_group];
      }
      ordinary.push_back({i, i, s.x_um, s.y_um, s.cap_ff, s.max_slew_ps});
    }
    size_t first_leaf = 0;
    bool has_flops = false;
    if (cache) {
      auto wanted = std::make_shared<Clock_plan_cache::State>();
      wanted->library = &drivers;
      wanted->limits = limits;
      wanted->limits.repeater_sites = 0;  // the buffers of other domains change it, and nothing below depends on it
      wanted->reuse_regions = reuse_regions;
      wanted->membership = sinks;
      for (auto& sink : wanted->membership) {
        sink.drive_steps.reset();
        sink.leaf_delay_ps = 0;
      }
      if (!cache->state || !cache->state->same_groups(*wanted)) {
        cache->state = std::move(wanted);
      }
      if (!cache->first) {
        cache->first = cache->state;
      }
    }
    if (cache && !cache->state->top.empty()) {
      tree = cache->state->groups;
      top = cache->state->top;
      first_leaf = cache->state->first_leaf;
      has_flops = cache->state->has_flops;
      leaf_wire_skew_ps = cache->state->leaf_wire_skew_ps;
      ++cache->grouping_hits;
    } else {
      std::ranges::sort(ordinary, [&](const Load& a, const Load& b) { return sinks[a.id].name < sinks[b.id].name; });
      // A hard macro has its own insertion delay and arrival target. Never share its leaf driver with a flop.
      using Home = std::tuple<std::string_view, double, std::string_view, uint64_t>;  // chunk, band, leaf class, leaf part
      std::map<Home, std::vector<Load>> flop_groups;
      // The band starts at the earliest effective arrival in it. Comparing
      // against that start bounds the full spread even for a chain of near ties.
      std::map<std::string_view, std::map<double, double>> bands;
      const auto tail = [](const Clock_sink& pin) { return pin.downstream_ps + pin.insertion_ps - pin.wanted_ps; };
      if (limits.balance) {
        const double smallest_stage = stage_quantum();
        for (const auto& load : ordinary) {
          const auto& sink = sinks[load.id];
          if (!sink.macro) {
            bands[sink.chunk].try_emplace(tail(sink));
          }
        }
        for (auto& [chunk, targets] : bands) {
          double start = targets.begin()->first;
          for (auto& [value, band] : targets) {
            if (smallest_stage > 0 && value - start > smallest_stage / 2) {
              start = value;
            }
            band = start;
          }
          if (start != targets.begin()->first) {
            leaf_wire_skew_ps.emplace(chunk, smallest_stage / 2);
          }
        }
      }
      for (const auto& load : ordinary) {
        const auto& sink = sinks[load.id];
        double band = 0;
        if (limits.balance && !sink.macro) {
          const auto& targets = bands.at(sink.chunk);
          const double first = targets.begin()->first;
          // Keep all pins of a discrete gate fork together.
          band = sink.coupled_group.empty() ? targets.at(tail(sink)) : first;
        }
        if (sink.macro || (sink.separate_leaf && sink.coupled_group.empty())) {
          std::vector<Load> singleton{load};
          partition(singleton, 0, 1, true, top);
        } else {
          flop_groups[{sink.chunk, band, sink.leaf_class, sink.leaf_part}].push_back(load);
        }
      }
      first_leaf = top.size();
      std::vector<size_t> group_ends;
      for (auto& [home, flops] : flop_groups) {
        if (reuse_regions && std::ranges::any_of(flops, [&](const auto& p) { return sinks[p.id].previous_position.has_value(); })) {
          partition_moved_phases(flops, top);
          tree.used_previous_leaf_regions = true;
        } else {
          partition(flops, 0, flops.size(), true, top);
        }
        group_ends.push_back(top.size());
      }
      if (!flop_groups.empty()) {
        if (depth == Plan_depth::tree) {
          tree.initial_leaves = leaf_metrics(first_leaf);
        }
        refine_homes(top, first_leaf, group_ends);
        if (limits.fast_trunk && limits.outward && !limits.balance && std::ranges::all_of(sinks, [](const auto& s) { return s.chunk.empty(); })) {
          divide_wide_leaves(top, first_leaf);
        }
      }
      has_flops = !flop_groups.empty();
      if (cache) {
        cache->state->groups = tree;
        cache->state->top = top;
        cache->state->first_leaf = first_leaf;
        cache->state->has_flops = has_flops;
        cache->state->leaf_wire_skew_ps = leaf_wire_skew_ps;
      }
    }
    // Refit the scheduled leaves and pass their actual input loads into trunk sizing.
    std::string refused;  // the first leaf without such a driver
    std::vector<uint64_t> asked;
    const auto refuse = [&](const Clock_branch& leaf, std::string why) {
      if (refused.empty()) {
        refused = std::move(why);
      }
      for (const auto id : leaf.children) {
        if (sinks[id].drive_steps) {
          asked.push_back(sinks[id].graph_pin);
        }
      }
    };
    for (size_t i = 0; i < top.size();) {
      const auto& leaf = tree.branches[top[i].id];
      std::optional<unsigned> steps;
      bool conflict = false;
      for (const auto id : leaf.children) {
        const auto& sink = sinks[id];
        if (sink.drive_steps) {
          if (steps && steps != sink.drive_steps) {
            conflict = limits.balance || limits.split_scheduled_leaves;
            if (!conflict) {
              refuse(leaf, "conflicting clock leaf schedule at " + sink.name);
              steps.reset();
            }
            break;
          }
          steps = sink.drive_steps;
        }
      }
      if (conflict) {
        split_scheduled_leaf(top, i);
        continue;  // Apply the requested drive to each replacement leaf, including this slot.
      }
      auto& load = top[i++];
      if (!steps || *steps == leaf.drive_steps) {
        continue;
      }
      auto members = leaf_loads(leaf);
      auto fit = fit_at(members, leaf.x_um, leaf.y_um, true, {}, nullptr, steps);
      if (!fit || fit->drive_steps != *steps) {
        refuse(leaf, "unavailable clock leaf drive step at " + sinks[load.first].name);
        continue;
      }
      load = store_branch(members, std::move(*fit), load.id);
    }
    if (!refused.empty()) {
      throw Clock_drive_unavailable(refused, std::move(asked));
    }
    if (depth == Plan_depth::leaves) {
      return std::move(tree);
    }
    const bool chunks = std::ranges::any_of(top, [&](const Load& p) { return !sinks[p.first].chunk.empty(); });
    const bool grows = limits.outward && !limits.balance && source && !top.empty();
    bool chosen = grows && limits.fast_trunk && !chunks && choose_trunk(top, *source, true);
    if (has_flops) {
      tree.refined_leaves = leaf_metrics(first_leaf);
    }
    if (limits.balance) {
      for (const auto& b : tree.branches) {
        const auto loads = leaf_loads(b);
        intervals.push_back(arrival_interval(b, loads));
      }
    }
    const auto wanted_delay = [&](const Load& leaf) {
      double most = 0;
      for (auto member : tree.branches.at(leaf.id).children) {
        most = std::max(most, sinks[member].leaf_delay_ps);
      }
      return most;
    };
    double already = 0;  // how much later the only leaf gets the clock when it has a buffer that the source could do without
    if (chosen && limits.bare_leaf && source->direct.empty() && top.size() == 1) {
      if (const auto bare = without_buffer(top.front(), *source)) {
        const double wait = wanted_delay(top.front());
        already = wait > 0 ? trunk_delay(top, *source) - bare->delay_ps : 0;
        if (wait <= std::max(0., already / 2)) {
          return drive_pins(top.front(), *source, bare->size);
        }
      }
    }
    const auto pad = [&](Load& load, double requested) {
      // Each stage drives the actual input capacitance of the preceding stage.
      // Stop at the closest realizable arrival without consuming a site for zero gain.
      const auto unpadded = load;
      const auto sites = requested > 1e-6 ? delay_sites(unpadded, requested, source) : std::vector<std::pair<double, double>>{};
      for (size_t k = 0; requested > 1e-6 && tree.schedule_buffers < limits.repeater_sites; ++k) {
        const auto member = std::span(&load, 1);
        const auto [x, y] = k < sites.size() ? sites[k] : std::pair{load.x, load.y};
        auto best = delay_stage(member, x, y, unpadded.cap, requested);
        if (!best) {
          break;
        }
        requested -= best->delay_ps;
        load = store_branch(member, std::move(*best), tree.branches.size());
        ++tree.schedule_buffers;
      }
      if (load.id != unpadded.id) {  // the stages above are planned as without the padding, so that the other leaves keep their arrival
        load.x = unpadded.x;
        load.y = unpadded.y;
        load.cap = unpadded.cap;
        load.max_slew = std::min(load.max_slew, unpadded.max_slew);
      }
    };
    // What every leaf waits for, one chain ahead of the finished trunk gives all of them.
    double common = 0;
    if (limits.common_delay_at_root && !limits.balance && top.size() > 1 && !chunks) {
      common = std::ranges::min(top | std::views::transform(wanted_delay));
    }
    for (auto& load : top) {
      pad(load, wanted_delay(load) - common - already);
    }
    if (chunks) {
      std::map<std::string_view, std::vector<Load>> homes;
      for (const auto& load : top) {
        const auto& home = sinks[load.first].chunk;
        if (home.empty()) {
          throw std::invalid_argument("missing clock chunk for " + sinks[load.first].name);
        }
        homes[home].push_back(load);
      }
      // A clock generated inside the only home it serves already has an entry
      // at its source pin. Preserve the ordinary local tree and drive choices.
      if (!source || homes.size() != 1 || homes.begin()->first != source->chunk) {
        top.clear();
        for (auto& [home, branches] : homes) {
          while (branches.size() > 1) {
            combine(branches);
          }
          tree.chunk_entries.emplace_back(home, branches.front().id);
          top.push_back(branches.front());
        }
      }
    }
    if (grows) {
      const auto grow = [&](auto&& trunk) {
        const auto branches = tree.branches.size(), repeaters = tree.wire_repeaters;
        try {
          if (auto driven = trunk(); !driven.empty()) {
            top = std::move(driven);
            tree.outward = true;
          }
          return true;
        } catch (const Clock_infeasible&) {  // joining neighbours can also stack stages on a macro
          tree.branches.resize(branches);
          tree.wire_repeaters = repeaters;
          return false;
        }
      };
      chosen = chosen || (limits.fast_trunk && chunks && choose_trunk(top, *source, false));
      auto given = source->driver;
      if (const auto size = chosen ? grown().trunk->source_size : std::nullopt) {
        source->driver = source->sizes.at(*size).driver;
        tree.source_size = size;
      }
      chosen = chosen && grow([&] { return build_trunk(top, *source); });
      if (!chosen) {
        source->driver = std::move(given);
        tree.source_size.reset();
        grow([&] { return grow_from_source(top, *source); });
      }
      ahead.clear();
    }
    while (top.size() > 1 && !tree.outward) {
      if (limits.allow_source_fork && source && source->direct.empty() && top.size() <= limits.stage_fanout(false) && faster_direct_fork(top, *source)) {
        break;
      }
      combine(top);
    }
    if (source && limits.allow_source_fork && source->direct.empty() && top.size() == 1 && !chosen) {
      const auto& root = tree.branches.at(top.front().id);
      const bool chunk_entry = tree.chunk_entries.size() == 1 && tree.chunk_entries.front().second == top.front().id;
      // Within a home, a unary stage can implement a requested leaf delay.
      if (!root.leaf && (root.children.size() > 1 || chunk_entry)) {
        size_shared_root(top.front(), *source);
      }
    }
    for (auto& load : top) {
      pad(load, common);
    }
    if (source && (!top.empty() || !source->direct.empty())) {
      for (const auto& s : source->direct) {
        if (s.name.empty() || !names.insert(s.name).second || !std::isfinite(s.x_um) || !std::isfinite(s.y_um) || !nonnegative(s.cap_ff)
            || !nonnegative(s.max_slew_ps) || !s.valid_downstream() || !nonnegative(s.insertion_ps) || !std::isfinite(s.wanted_ps)) {
          throw std::invalid_argument("invalid direct clock sink " + s.name);
        }
        direct_loads.push_back({0, 0, s.x_um - source->x_um, s.y_um - source->y_um, s.cap_ff, s.max_slew_ps});
        if (s.max_slew_ps > 0) {
          direct_slew = std::min(direct_slew, s.max_slew_ps);
        }
      }

      // A far source drives a root buffer beside it; repeaters carry the trunk from there to the old root.
      if (limits.source_root_um > 0 && top.size() == 1 && source->direct.empty()) {
        const auto& head = tree.branches.at(top.front().id);
        if (std::abs(head.x_um - source->x_um) + std::abs(head.y_um - source->y_um) > limits.source_root_um) {
          const size_t base_branches = tree.branches.size(), base_intervals = intervals.size();
          const size_t base_repeaters = tree.wire_repeaters;
          const auto original = top.front();
          try {
            top.front() = bridge(top, source->x_um, source->y_um);
            tree.source_root = top.front().id;
          } catch (const Clock_infeasible&) {
            tree.branches.resize(base_branches);
            intervals.resize(base_intervals);
            tree.wire_repeaters = base_repeaters;
            top.front() = original;
          }
        }
      }
      const auto source_fit = [&] { return fit_at(top, source->x_um, source->y_um, false, {}, &source->driver); };
      auto trunk = source_fit();
      if (!trunk && top.empty()) {
        throw Clock_infeasible("existing source exceeds electrical limits on retained clock path to " + source->direct.front().name);
      }
      if (!trunk) {
        const auto original = top.front();
        const auto original_stage = tree.branches.at(original.id);
        const size_t base_branches = tree.branches.size(), base_intervals = intervals.size();
        const size_t base_repeaters = tree.wire_repeaters;
        top.front() = bridge(top, source->x_um, source->y_um, &source->driver);
        tree.source_repeaters = tree.wire_repeaters - base_repeaters;
        const auto& head = tree.branches.at(top.front().id);
        const auto& next = tree.branches.at(head.children.front());
        tree.source_pair_available = source->direct.empty() && !next.leaf && (tree.source_repeaters > 1 || next.children.size() > 1);
        if (tree.source_pair_available && (limits.balance || limits.source_drive_stages)) {
          size_source_pair(top.front(), *source, limits.balance || limits.source_drive_stages > 1);
        }
        trunk = source_fit();
        if (!trunk) {
          throw Clock_infeasible("unrealizable PCRS source wire to " + sinks[top.front().first].name);
        }
        if (limits.source_buffer && top.size() == 1) {
          // The chain above reaches as far from the source as the source's own slew limit allows: a weak gate or a small
          // buffer then charges the longest wire of the domain. Compare it with a chain that starts at a buffer beside
          // the source, from the source pin to the input of the original root, and keep the faster one.
          const auto chain_delay = [&](size_t id) {
            double sum = 0;
            for (size_t hops = 0; id != original.id; ++hops) {
              if (hops > tree.branches.size()) {
                throw std::logic_error("PCRS source chain does not reach its root");
              }
              sum += tree.branches.at(id).delay_ps;
              id = tree.branches.at(id).children.front();
            }
            return sum;
          };
          const double from_source = trunk->delay_ps + chain_delay(top.front().id);
          std::vector<Clock_branch> kept(tree.branches.begin() + base_branches, tree.branches.end());
          std::vector<Interval> kept_intervals(intervals.begin() + base_intervals, intervals.end());
          const auto kept_top = top.front();
          const auto kept_original = tree.branches.at(original.id);
          const auto kept_repeaters = tree.wire_repeaters;
          const auto kept_trunk = trunk;
          const auto restore = [&](std::vector<Clock_branch> branches, std::vector<Interval> ranges) {
            tree.branches.resize(base_branches);
            intervals.resize(base_intervals);
            tree.branches.insert(tree.branches.end(), branches.begin(), branches.end());
            intervals.insert(intervals.end(), ranges.begin(), ranges.end());
          };
          restore({}, {});
          tree.branches.at(original.id) = original_stage;  // the pair sizing above may have resized it
          tree.wire_repeaters = base_repeaters;
          top.front() = original;
          bool buffered = false;
          try {
            top.front() = bridge(top, source->x_um, source->y_um);
            const auto near = source_fit();
            buffered = near && near->delay_ps + chain_delay(top.front().id) + limits.least_gain_ps < from_source;
            if (buffered) {
              trunk = near;
              tree.source_pair_available = false;
            }
          } catch (const Clock_infeasible&) {
          }
          if (!buffered) {
            restore(std::move(kept), std::move(kept_intervals));
            tree.branches.at(original.id) = kept_original;
            tree.wire_repeaters = kept_repeaters;
            top.front() = kept_top;
            trunk = kept_trunk;
          }
          tree.source_repeaters = tree.wire_repeaters - base_repeaters;
        }
      } else if (limits.source_buffer && !chosen && top.size() == 1
                 && tree.wire_repeaters + tree.balance_buffers + tree.schedule_buffers < limits.repeater_sites) {
        // A weak existing driver (a discrete gate, an integrated gate, a small buffer from logic synthesis) on the wire to
        // the root is the slowest stage of its domain, and every sink below it pays that delay and its slew. When a buffer
        // beside the source is faster, the source drives that one input and the buffer drives the wire. An ideal port has
        // no drive resistance and keeps its wire.
        if (auto near = fit_shared_root(top, source->x_um, source->y_um, *source); near && near->delay_ps + limits.least_gain_ps < trunk->delay_ps) {
          top.front() = store_branch(top, std::move(near->branch), tree.branches.size());
          ++tree.wire_repeaters;
          tree.source_repeaters = 1;
          trunk = source_fit();
          if (!trunk) {
            throw std::logic_error("PCRS source buffer lost its fitted source stage");
          }
        }
      }
      tree.source_cell_delay_ps = trunk->cell_delay_ps;
      tree.source_wire_um = trunk->wire_um;
      tree.source_load_ff = trunk->load_ff;
      tree.source_far_slew_ps = trunk->far_slew_ps;
    }
    for (const auto& root : top) {
      tree.roots.push_back(root.id);
    }
    measure_arrivals(source);
    Interval effective;
    const auto include = [&](const auto& pins, const auto& arrivals) {
      for (size_t i = 0; i < pins.size(); ++i) {
        const auto& pin = pins[i];
        effective.lo = std::min(effective.lo, arrivals.at(i) + pin.tail_lo_ps());
        effective.hi = std::max(effective.hi, arrivals.at(i) + pin.tail_hi_ps());
      }
    };
    include(sinks, tree.arrival_ps);
    if (source) {
      include(source->direct, tree.retained_arrival_ps);
    }
    if (effective.lo <= effective.hi) {
      tree.target_skew_ps = effective.spread();
    }
    return std::move(tree);
  }

  // The stage at (x, y) with the delay nearest to the one still wanted, if it is nearer than no stage. Its input is no larger than
  // `most_ff`: the stage above would become slower for all its leaves.
  std::optional<Clock_branch> delay_stage(std::span<const Load> member, double x, double y, double most_ff, double wanted_ps) const {
    std::optional<Clock_branch> best;
    double error = wanted_ps;
    for (size_t driver = 0; driver < drivers.size(); ++driver) {
      if (drivers[driver].input_ff > most_ff + 1e-9) {
        continue;
      }
      auto stage = fit_at(member, x, y, false, driver);
      if (!stage || stage->delay_ps <= 1e-6) {
        continue;
      }
      const auto residual = std::abs(wanted_ps - stage->delay_ps);
      if (residual + 1e-6 < error) {
        error = residual;
        best = std::move(stage);
      }
    }
    return best;
  }

  // Places for the delay stages of a leaf, from the leaf up: out on a way to the source, and back between them to where the stage above
  // expects the leaf. On one spot they would be legalized in any order, with their wires over each other's pins.
  std::vector<std::pair<double, double>> delay_sites(const Load& leaf, double delay_ps, const std::optional<Clock_source>& source) const {
    const double half = limits.delay_pitch_um / 2;
    size_t count = 0;  // the stages that will be chosen, each one pitch away from the one that it drives
    double side = 0;   // Clock_driver::side_um of the widest one
    Load next{leaf.id, leaf.first, leaf.x + limits.delay_pitch_um, leaf.y, leaf.cap, leaf.max_slew};
    while (half > 0 && delay_ps > 1e-6 && count < limits.repeater_sites) {
      const auto stage = delay_stage(std::span(&next, 1), leaf.x, leaf.y, leaf.cap, delay_ps);
      if (!stage) {
        break;
      }
      ++count;
      side = std::max(side, drivers[stage->driver].side_um);
      delay_ps -= stage->delay_ps;
      next.cap = drivers[stage->driver].input_ff;
      next.max_slew = drivers[stage->driver].input_max_slew_ps;
    }
    if (!count) {
      return {};
    }
    const auto out = (count + 1) / 2;
    std::vector<double> distances;
    for (size_t i = 1; i <= 2 * out; ++i) {
      distances.push_back(double(i) * half);
    }
    // Straight to the source, or else diagonally to where all of them have a place, the direction nearest to the source first.
    const double reach = distances.back(), dx = source ? source->x_um - leaf.x : 0, dy = source ? source->y_um - leaf.y : 0;
    std::vector<std::pair<double, double>> ends;
    if (std::abs(dx) + std::abs(dy) >= reach) {
      ends.emplace_back(dx, dy);
    }
    const bool wide = std::abs(dx) > std::abs(dy);
    for (const double along : {reach, -reach}) {
      for (const double across : {reach, -reach}) {
        ends.emplace_back(std::copysign(1, dx) * (wide ? along : across), std::copysign(1, dy) * (wide ? across : along));
      }
    }
    std::vector<std::pair<double, double>> way;
    for (const double keep : {side, 0.}) {
      for (const auto& [x, y] : ends) {
        if (way.empty()) {
          way = way_sites(limits.obstacles.empty() ? limits.outside : limits.obstacles, leaf.x, leaf.y, leaf.x + x, leaf.y + y, distances, keep);
        }
      }
    }
    if (way.empty()) {
      return {};
    }
    std::vector<std::pair<double, double>> sites;
    for (size_t k = 0; k < count; ++k) {
      sites.push_back(way[k < out ? 2 * k + 1 : 4 * out - 2 * k - 2]);
    }
    return sites;
  }

  double stage_quantum() {
    if (quantum_ps) {
      return *quantum_ps;
    }
    double smallest = std::numeric_limits<double>::infinity();
    for (size_t i = 0; i < drivers.size(); ++i) {
      const Load input{0, 0, 0, 0, drivers[i].input_ff, drivers[i].input_max_slew_ps};
      const auto stage = fit_at(std::span(&input, 1), 0, 0, false, i);
      if (stage && stage->delay_ps > 0) {
        smallest = std::min(smallest, stage->delay_ps);
      }
    }
    quantum_ps = std::isfinite(smallest) ? smallest : 0.;
    return *quantum_ps;
  }

  static bool nonnegative(double x) { return std::isfinite(x) && x >= 0; }

private:
  const std::vector<Clock_sink>& sinks;
  const std::vector<Clock_driver>& drivers;
  const Clock_limits& limits;
  Clock_tree tree;
  Clock_plan_cache* cache;
  Trunk_ways own_trunk;  // without a cache
  std::map<Pin_label, Bounds> groups;
  std::map<Pin_label, size_t> group_sizes;  // pins in each discrete gate fork
  std::set<Pin_label> cut_fork_names;       // forks already in tree.cut_forks
  std::map<std::string, double, std::less<>> leaf_wire_skew_ps;
  struct Interval {
    double lo = std::numeric_limits<double>::infinity(), hi = -std::numeric_limits<double>::infinity();
    double spread() const { return hi - lo; }
  };
  mutable timing::fast::Elmore wire_solver;
  std::vector<Interval> intervals;
  std::optional<double> quantum_ps;
  std::vector<double> ahead;  // Repeated_wire::ahead while a trunk grows from the source: its stages then count what drives their input
  std::vector<Load> direct_loads;
  double direct_slew = std::numeric_limits<double>::infinity();

  // Merge by arrival, then by place. Subtrees whose sinks arrive at different times (a clock gate with its own
  // subtree below it, a macro with an insertion delay) are kept apart until each band is one root, and the band roots
  // are joined last, where the early ones are padded once. Mixing them in a spatial fork pads every early arm of the
  // fork separately.
  void combine(std::vector<Load>& top) {
    if (limits.balance && top.size() > 1 && intervals.size() >= tree.branches.size()) {
      const double quantum = std::max(stage_quantum() / 2, limits.skew_bound_ps);
      std::vector<size_t> order(top.size());
      std::iota(order.begin(), order.end(), 0);
      std::ranges::sort(order,
                        [&](size_t a, size_t b) { return std::tuple{intervals[top[a].id].hi, top[a].id} < std::tuple{intervals[top[b].id].hi, top[b].id}; });
      std::vector<std::vector<Load>> bands;
      double start = 0;
      for (const auto i : order) {
        const double hi = intervals[top[i].id].hi;
        if (bands.empty() || hi - start > quantum) {
          bands.emplace_back();
          start = hi;
        }
        bands.back().push_back(top[i]);
      }
      if (bands.size() > 1 && bands.size() < top.size() && quantum > 0) {
        std::vector<Load> roots;
        for (auto& band : bands) {
          while (band.size() > 1) {
            combine_by_place(band);
          }
          roots.push_back(band.front());
        }
        top = std::move(roots);
        if (top.size() <= limits.stage_fanout(false)) {
          std::vector<Load> next;
          partition(top, 0, top.size(), false, next);
          top = std::move(next);
        }
        return;
      }
    }
    combine_by_place(top);
  }

  void combine_by_place(std::vector<Load>& top) {
    std::vector<Load> next;
    partition(top, 0, top.size(), false, next);
    if (next.size() >= top.size()) {
      throw Clock_infeasible("clock buffers cannot drive two branches within electrical limits");
    }
    top = std::move(next);
  }

  struct Root_fit {
    Clock_branch branch;
    double delay_ps;
  };

  // The first repeater and the stage it drives are shared by every buffered sink.
  // Price the two together: speeding up the second stage also loads the first.
  void size_source_pair(Load& entry, const Clock_source& source, bool size_next) {
    auto& head = tree.branches.at(entry.id);
    auto& next = tree.branches.at(head.children.at(0));
    std::vector<Load> loads;
    for (auto id : next.children) {
      const auto& branch = tree.branches.at(id);
      const auto& driver = drivers[branch.driver];
      loads.push_back({id, entry.first, branch.x_um, branch.y_um, driver.input_ff, driver.input_max_slew_ps});
    }
    const auto candidates = [&](size_t current) {
      const double area = drivers[current].area_um2;
      double upper = std::numeric_limits<double>::infinity();
      for (const auto& driver : drivers) {
        if (driver.area_um2 > area) {
          upper = std::min(upper, driver.area_um2);
        }
      }
      std::vector<size_t> choices{current};
      for (size_t i = 0; i < drivers.size(); ++i) {
        if (i != current && drivers[i].area_um2 >= area && drivers[i].area_um2 <= upper) {
          choices.push_back(i);
        }
      }
      return choices;
    };
    const auto heads = candidates(head.driver);
    Clock_branch best_head = head, best_next = next;
    const auto input = [&](const Clock_branch& b, size_t id) {
      return Load{id, entry.first, b.x_um, b.y_um, drivers[b.driver].input_ff, drivers[b.driver].input_max_slew_ps};
    };
    std::pair best_cost{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    const auto children = size_next ? candidates(next.driver) : std::vector<size_t>{next.driver};
    for (auto j : children) {
      const auto child = fit_at(loads, next.x_um, next.y_um, false, j);
      if (!child) {
        continue;
      }
      const std::array child_input{input(*child, head.children.front())};
      for (auto i : heads) {
        const auto parent = fit_at(child_input, head.x_um, head.y_um, false, i);
        if (!parent) {
          continue;
        }
        const std::array parent_input{input(*parent, entry.id)};
        const auto upstream = fit_at(parent_input, source.x_um, source.y_um, false, {}, &source.driver);
        if (!upstream || (limits.source_fork_cap_ff && upstream->load_ff > *limits.source_fork_cap_ff)) {
          continue;
        }
        const std::pair cost{upstream->delay_ps + parent->delay_ps + child->delay_ps, drivers[i].area_um2 + drivers[j].area_um2};
        if (cost < best_cost) {
          best_cost = cost;
          best_head = *parent;
          best_next = *child;
        }
      }
    }
    best_head.children = std::move(head.children);
    best_next.children = std::move(next.children);
    head = std::move(best_head);
    next = std::move(best_next);
    entry = input(head, entry.id);
  }

  std::optional<Root_fit> fit_shared_root(std::span<const Load> children, double x, double y, const Clock_source& source) const {
    std::optional<Root_fit> best;
    for (size_t size = 0; size < drivers.size(); ++size) {
      const auto stage = fit_at(children, x, y, false, size);
      if (!stage) {
        continue;
      }
      const auto& d = drivers[size];
      const Load input{0, children.front().first, x, y, d.input_ff, d.input_max_slew_ps};
      const auto upstream = fit_at(std::span(&input, 1), source.x_um, source.y_um, false, {}, &source.driver);
      if (!upstream || (limits.source_fork_cap_ff && upstream->load_ff > *limits.source_fork_cap_ff)) {
        continue;
      }
      const double delay = upstream->delay_ps + stage->delay_ps;
      if (!best
          || std::tie(delay, d.area_um2, d.master) < std::tie(best->delay_ps, drivers[best->branch.driver].area_um2, drivers[best->branch.driver].master)) {
        best = Root_fit{*stage, delay};
      }
    }
    return best;
  }

  void size_shared_root(Load& entry, const Clock_source& source) {
    auto& root = tree.branches.at(entry.id);
    std::vector<Load> children;
    for (auto child : root.children) {
      const auto& b = tree.branches.at(child);
      const auto& d = drivers.at(b.driver);
      children.push_back({child, entry.first, b.x_um, b.y_um, d.input_ff, d.input_max_slew_ps});
    }
    if (auto best = fit_shared_root(children, root.x_um, root.y_um, source)) {
      best->branch.children = std::move(root.children);
      root = std::move(best->branch);
      if (limits.balance) {
        intervals[entry.id] = arrival_interval(root, children);
      }
      entry.cap = drivers[root.driver].input_ff;
      entry.max_slew = drivers[root.driver].input_max_slew_ps;
    }
  }

  bool faster_direct_fork(std::span<const Load> top, const Clock_source& source) const {
    const auto direct = fit_at(top, source.x_um, source.y_um, false, {}, &source.driver);
    if (!direct || (limits.source_fork_cap_ff && direct->load_ff > *limits.source_fork_cap_ff)) {
      return false;
    }
    const auto trunk = fit(top, bounds(top), false);
    if (!trunk) {
      return true;
    }
    const auto buffered = fit_shared_root(top, trunk->x_um, trunk->y_um, source);
    return !buffered || direct->delay_ps < buffered->delay_ps;
  }

  void measure_arrivals(const std::optional<Clock_source>& source) {
    std::vector<double> inputs(tree.branches.size());
    const auto branch_input = [&](size_t id) {
      const auto& b = tree.branches[id];
      const auto& d = drivers[b.driver];
      return Load{id, 0, b.x_um, b.y_um, d.input_ff, d.input_max_slew_ps};
    };
    if (source && (!tree.roots.empty() || !direct_loads.empty())) {
      std::vector<Load> roots;
      for (auto id : tree.roots) {
        roots.push_back(branch_input(id));
      }
      const auto wire = solve_wire(roots, source->x_um, source->y_um, true, false);
      for (size_t i = 0; i < roots.size(); ++i) {
        inputs[roots[i].id] = wire.delays[i];
      }
      tree.retained_arrival_ps.assign(wire.delays.begin() + roots.size(), wire.delays.end());
    }
    tree.arrival_ps.resize(sinks.size());
    for (size_t i = tree.branches.size(); i-- > 0;) {
      auto& b = tree.branches[i];
      b.input_arrival_ps = inputs[i];
      std::vector<Load> loads;
      if (b.leaf) {
        loads = leaf_loads(b);
      } else {
        for (auto child : b.children) {
          loads.push_back(branch_input(child));
        }
      }
      const auto wire = solve_wire(loads, b.x_um, b.y_um, false, b.leaf);
      const double output = inputs[i] + b.cell_delay_ps;
      for (size_t j = 0; j < loads.size(); ++j) {
        (b.leaf ? tree.arrival_ps : inputs)[loads[j].id] = output + wire.delays[j];
      }
      if (b.leaf) {
        tree.max_leaf_skew_ps = std::max(tree.max_leaf_skew_ps, wire.max_delay - std::ranges::min(wire.delays));
      }
    }
  }

  struct Wire_load {
    double length = 0, cap = 0, max_delay = 0, max_wire_slew = 0;
    std::vector<double> delays;
  };

  Wire_load solve_wire(std::span<const Load> loads, double x, double y, bool existing, bool leaf) const {
    const auto dbu = limits.dbu_per_um;
    const auto base = limits.directional_rc.value_or(std::array{limits.wire_ohm_um, limits.wire_ff_um, limits.wire_ohm_um, limits.wire_ff_um});
    const auto rc = existing ? base : (leaf ? limits.leaf_rc : limits.trunk_rc).value_or(base);
    const size_t pin_count = 1 + loads.size() + (existing ? direct_loads.size() : 0);
    std::vector<std::pair<double, double>> pins;
    std::vector<float> cap;
    pins.reserve(pin_count);
    cap.reserve(pin_count);
    const auto append = [&](double px, double py, double ff) {
      pins.emplace_back(px * dbu, py * dbu);
      cap.push_back(ff);
    };
    append(x, y, 0);
    for (const auto& p : loads) {
      append(p.x, p.y, p.cap);
    }
    if (existing) {
      for (const auto& p : direct_loads) {
        append(x + p.x, y + p.y, p.cap);
      }
    }
    const auto net = placement::steiner_net(pins, 0, rc, dbu);
    cap.resize(net.node_cap_ff.size());
    for (size_t i = 0; i < cap.size(); ++i) {
      cap[i] += net.node_cap_ff[i];
    }
    std::vector<timing::fast::Wire_edge> edges;
    edges.reserve(net.edges.size());
    for (const auto& e : net.edges) {
      edges.push_back({e.from, e.to, static_cast<float>(e.resistance_ohm)});
    }
    if (!wire_solver.solve(cap, edges)) {
      throw std::logic_error("PCRS Steiner RC is not a tree");
    }
    Wire_load wire;
    wire.length = net.wire_length_um;
    wire.cap = wire_solver.total_cap_ff();
    wire.delays.reserve(pins.size() - 1);
    float max_impulse_ps2 = 0;
    for (size_t i = 1; i < pins.size(); ++i) {
      const double delay = wire_solver.delay_ps(i);
      wire.delays.push_back(delay);
      wire.max_delay = std::max(wire.max_delay, delay);
      max_impulse_ps2 = std::max(max_impulse_ps2, wire_solver.impulse_ps2(i));
    }
    wire.max_wire_slew = std::sqrt(double(max_impulse_ps2));
    return wire;
  }

  Interval arrival_interval(const Clock_branch& branch, std::span<const Load> loads, std::optional<std::pair<size_t, Interval>> substitute = {}) const {
    const auto wire = solve_wire(loads, branch.x_um, branch.y_um, false, branch.leaf);
    Interval result;
    for (size_t i = 0; i < loads.size(); ++i) {
      const auto id = loads[i].id;
      const double delay = branch.cell_delay_ps + wire.delays[i];
      Interval tail;
      if (branch.leaf) {
        tail.lo = sinks[id].tail_lo_ps();
        tail.hi = sinks[id].tail_hi_ps();
      } else {
        tail = substitute && substitute->first == i ? substitute->second : intervals.at(id);
      }
      result.lo = std::min(result.lo, delay + tail.lo);
      result.hi = std::max(result.hi, delay + tail.hi);
    }
    return result;
  }

  // Match physically different child subtrees at their common parent. A real buffer
  // on an early arm changes the upstream pin capacitance, so retime that net too.
  void balance_arms(std::span<Load> loads, Clock_branch& parent) {
    if (!limits.balance || loads.size() < 2) {
      return;
    }
    auto before = arrival_interval(parent, loads);
    if (before.spread() <= std::max(1e-6, limits.skew_bound_ps)) {
      return;
    }
    const double target = before.hi;
    const auto error = [&](const Clock_branch& stage, const Wire_load& net, std::optional<std::pair<size_t, Interval>> changed) {
      double sum = 0;
      for (size_t i = 0; i < loads.size(); ++i) {
        const auto range = changed && changed->first == i ? changed->second : intervals[loads[i].id];
        const double delay = stage.cell_delay_ps + net.delays[i];
        const double lo = target - delay - range.lo, hi = target - delay - range.hi;
        sum += lo * lo + hi * hi;
      }
      return sum;
    };
    // A long downstream gate path can take several stages to match. Each accepted
    // stage reduces the error and consumes a site from the common placement budget.
    std::vector<bool> used(loads.size());
    std::vector<double> padded(loads.size());  // delay added to each arm so far
    while (tree.wire_repeaters + tree.balance_buffers + tree.schedule_buffers < limits.repeater_sites
           && before.spread() > std::max(1e-6, limits.skew_bound_ps)) {
      struct Choice {
        Clock_branch stub, parent;
        Interval range;
        double error;
      };
      std::optional<Choice> best;
      const auto wire = solve_wire(loads, parent.x_um, parent.y_um, false, false);
      const auto baseline = error(parent, wire, {});
      size_t side = loads.size();
      for (size_t i = 0; i < loads.size(); ++i) {
        if (!used[i] && (side == loads.size() || intervals[loads[i].id].lo + wire.delays[i] < intervals[loads[side].id].lo + wire.delays[side])) {
          side = i;
        }
      }
      if (side == loads.size()) {
        break;
      }
      used[side] = true;
      const auto child = loads[side];
      auto members = std::span(&loads[side], 1);
      const auto [stub_x, stub_y] = clear_site(limits.obstacles, child.x, child.y);
      for (size_t d = 0; d < drivers.size(); ++d) {
        auto stub = fit_at(members, stub_x, stub_y, false, d);
        if (!stub || stub->delay_ps <= 0 || stub->delay_ps >= 2 * before.spread()
            || (limits.pad_limit_ps >= 0 && padded[side] + stub->delay_ps > limits.pad_limit_ps)) {
          continue;
        }
        auto tail = intervals[child.id];
        tail.lo += stub->delay_ps;
        tail.hi += stub->delay_ps;
        loads[side].cap = drivers[d].input_ff;
        loads[side].max_slew = drivers[d].input_max_slew_ps;
        auto fork = fit_at(loads, parent.x_um, parent.y_um, false);
        if (fork) {
          const auto range = arrival_interval(*fork, loads, std::pair{side, tail});
          const auto trial_wire = solve_wire(loads, fork->x_um, fork->y_um, false, false);
          const auto cost = error(*fork, trial_wire, std::pair{side, tail});
          if (range.spread() <= before.spread() + 1e-6 && range.hi <= before.hi + 1e-6 && cost + 1e-6 < baseline
              && (!best
                  || std::tuple{cost, drivers[d].area_um2, drivers[d].master}
                         < std::tuple{best->error, drivers[best->stub.driver].area_um2, drivers[best->stub.driver].master})) {
            best = Choice{*stub, *fork, range, cost};
          }
        }
        loads[side] = child;
      }
      if (!best) {
        continue;
      }
      padded[side] += best->stub.delay_ps;
      loads[side] = store_branch(members, std::move(best->stub), tree.branches.size());
      parent = std::move(best->parent);
      before = best->range;
      ++tree.balance_buffers;
      std::fill(used.begin(), used.end(), false);
    }
  }

  Clock_tree::Leaf_metrics leaf_metrics(size_t begin) const {
    const auto leaves = std::span(tree.branches).subspan(begin);
    Clock_tree::Leaf_metrics metrics{leaves.front().delay_ps, leaves.front().delay_ps};
    double sum = 0;
    for (const auto& leaf : leaves) {
      metrics.min_delay_ps = std::min(metrics.min_delay_ps, leaf.delay_ps);
      metrics.max_delay_ps = std::max(metrics.max_delay_ps, leaf.delay_ps);
      metrics.wire_um += leaf.wire_um;
      ++metrics.size_histogram[leaf.children.size()];
      ++metrics.driver_histogram[drivers[leaf.driver].master];
      for (auto child : leaf.children) {
        const double distance = leaf.member_distance_um(sinks[child]);
        metrics.star_wire_um += distance;
        metrics.max_member_distance_um = std::max(metrics.max_member_distance_um, distance);
        ++metrics.members;
      }
      sum += leaf.delay_ps;
    }
    const auto mean = sum / leaves.size();
    for (const auto& leaf : leaves) {
      const double deviation = leaf.delay_ps - mean;
      metrics.delay_stddev_ps += deviation * deviation;
    }
    metrics.delay_stddev_ps = std::sqrt(metrics.delay_stddev_ps / leaves.size());
    return metrics;
  }

  static Bounds bounds(std::span<const Load> loads) {
    Bounds b{loads.front().x, loads.front().y, loads.front().x, loads.front().y};
    for (const auto& p : loads) {
      b.xl = std::min(b.xl, p.x);
      b.yl = std::min(b.yl, p.y);
      b.xh = std::max(b.xh, p.x);
      b.yh = std::max(b.yh, p.y);
    }
    return b;
  }

  // The middle of the bounding box first. When a stage cannot be legal there (a lopsided cluster puts the box middle
  // far from most pins, which is wire and load), try the coordinate medians, the load-weighted centre and, for a
  // small group, each pin's own site, and take the legal one with the least delay. A group that cannot be split,
  // a discrete gate fork, is infeasible only when no site works.
  std::optional<Clock_branch> fit(std::span<const Load> loads, Bounds b, bool leaf) const {
    if (loads.size() > limits.stage_fanout(leaf)) {
      return {};
    }
    const auto [mid_x, mid_y] = clear_site(limits.obstacles, std::midpoint(b.xl, b.xh), std::midpoint(b.yl, b.yh));
    if (auto middle = fit_at(loads, mid_x, mid_y, leaf)) {
      return middle;
    }
    std::vector<std::pair<double, double>> sites;
    std::vector<double> xs, ys;
    double weight = 0, cx = 0, cy = 0;
    for (const auto& p : loads) {
      xs.push_back(p.x);
      ys.push_back(p.y);
      const double w = p.cap > 0 ? p.cap : 1;
      weight += w;
      cx += w * p.x;
      cy += w * p.y;
    }
    const auto median = [](std::vector<double>& v) {
      std::ranges::sort(v);
      return v.size() % 2 ? v[v.size() / 2] : std::midpoint(v[v.size() / 2 - 1], v[v.size() / 2]);
    };
    sites.emplace_back(median(xs), median(ys));
    sites.emplace_back(cx / weight, cy / weight);
    if (loads.size() <= 6) {
      for (const auto& p : loads) {
        sites.emplace_back(p.x, p.y);
      }
    }
    // On a macro only when no place beside it is legal and the group can't be split. The buffer would have to leave the macro again,
    // and its stage would not be the one planned here.
    const bool whole = loads.size() == 1 || (leaf && !sinks[loads.front().id].coupled_group.empty());
    std::optional<Clock_branch> best;
    for (const bool clear : {true, false}) {
      for (const auto& [x, y] : sites) {
        const auto site = clear ? clear_site(limits.obstacles, x, y) : std::pair{x, y};
        if (auto stage = fit_at(loads, site.first, site.second, leaf); stage && (!best || stage->delay_ps < best->delay_ps)) {
          best = std::move(stage);
        }
      }
      if (best || limits.obstacles.empty() || !whole) {
        break;
      }
    }
    return best;
  }

  std::optional<Clock_branch> fit_at(std::span<const Load> loads, double x, double y, bool leaf, std::optional<size_t> only_driver = {},
                                     const Clock_driver* existing = nullptr, std::optional<unsigned> requested_steps = {}) const {
    if (!cache || existing || leaf) {
      return fit_uncached(loads, x, y, leaf, only_driver, existing, requested_steps, room(x, y));
    }
    std::vector<double> key{x, y, only_driver ? double(*only_driver) : ahead.empty() ? -1. : -2., double(requested_steps.value_or(limits.trunk_drive_steps))};
    key.reserve(4 + 4 * loads.size());
    for (const auto& p : loads) {
      key.insert(key.end(), {p.x, p.y, p.cap, p.max_slew});
    }
    auto& fits = cache->state->fits;
    auto [it, added] = fits.try_emplace(std::move(key));
    if (added) {
      it->second = fit_uncached(loads, x, y, leaf, only_driver, existing, requested_steps, room(x, y));
      ++cache->fitted_stages;
    } else {
      ++cache->reused_stages;
    }
    return it->second;
  }
  // Half of what a stage here can be wider than the narrowest buffer. The channel between two macros is no place for every driver.
  double room(double x, double y) const {
    constexpr double none = std::numeric_limits<double>::infinity(), edge = 2 * touch;
    double left = -none, right = none;
    for (const auto& o : limits.obstacles) {
      if (y <= o.yl + edge || y >= o.yh - edge) {
        continue;
      }
      if (x > o.xl + edge && x < o.xh - edge) {
        return none;  // a stage on a macro has to leave it anyway
      }
      if (x >= o.xh - edge) {
        left = std::max(left, o.xh);
      } else {
        right = std::min(right, o.xl);
      }
    }
    return (right - left) / 2;
  }
  std::optional<Clock_branch> fit_uncached(std::span<const Load> loads, double x, double y, bool leaf, std::optional<size_t> only_driver,
                                           const Clock_driver* existing, std::optional<unsigned> requested_steps, double side) const {
    const unsigned steps = requested_steps.value_or(leaf ? limits.leaf_drive_steps : existing ? 0 : limits.trunk_drive_steps);
    const auto fanout = loads.size() + (existing ? direct_loads.size() : 0);
    // The grouping limit bounds what a planned stage fans out to. Pins the existing source keeps (a discrete gate's
    // fork, a retained phase pin) were on it before the tree: they count against its own Liberty limit below, and a
    // source with more of them than the leaf knob is not a reason to fail the build.
    if (loads.size() > limits.stage_fanout(leaf)) {
      return {};
    }
    double radius = 0, sink_limit = existing ? direct_slew : std::numeric_limits<double>::infinity();
    for (const auto& p : loads) {
      radius = std::max(radius, std::abs(p.x - x) + std::abs(p.y - y));
      if (p.max_slew > 0) {
        sink_limit = std::min(sink_limit, p.max_slew);
      }
    }
    // The radius bounds what grouping may choose: one discrete gate fork, which must share a leaf, is never refused by it.
    if (leaf && limits.radius_um && radius > limits.radius_um
        && (sinks[loads.front().id].coupled_group.empty()
            || std::ranges::any_of(loads, [&](const Load& p) { return sinks[p.id].coupled_group != sinks[loads.front().id].coupled_group; }))) {
      return {};
    }
    // The stages PCRS inserts honour the clock transition target. The existing source keeps its library limit: its
    // drive is not ours to choose, and a target it cannot meet must not fail the build.
    if (!existing && limits.target_slew_ps > 0) {
      sink_limit = std::min(sink_limit, limits.target_slew_ps);
    }
    const auto wire = solve_wire(loads, x, y, existing != nullptr, leaf);
    // A buffer before a leaf cannot correct differences in wire delay between
    // its pins. Keep that spread within the arrival band when fitting a chunk
    // with competing targets. A phase fork must stay physically connected.
    if (leaf && loads.size() > 1 && !leaf_wire_skew_ps.empty()) {
      const auto& first = sinks[loads.front().id];
      const auto budget = leaf_wire_skew_ps.find(first.chunk);
      if (budget != leaf_wire_skew_ps.end()) {
        const auto [lo, hi] = std::ranges::minmax(wire.delays);
        if (hi - lo > budget->second
            && (first.coupled_group.empty() || !std::ranges::all_of(loads, [&](const Load& p) { return sinks[p.id].coupled_group == first.coupled_group; }))) {
          return {};
        }
      }
    }
    const double cap = wire.cap;
    std::optional<Clock_branch> best;
    std::vector<Clock_branch> candidates;
    const size_t end = existing ? 1 : only_driver ? *only_driver + 1 : drivers.size();
    for (size_t i = only_driver.value_or(0); i < end; ++i) {
      const auto& d = existing ? *existing : drivers[i];
      if ((d.max_load_ff && cap > d.max_load_ff) || (d.max_fanout && fanout > d.max_fanout) || (!existing && d.side_um > side + 1e-9)) {
        continue;
      }
      // Without a requested drive step, only a smaller legal cell can replace the best fit.
      if (best && !steps && std::tie(d.area_um2, d.master) >= std::tie(drivers[best->driver].area_um2, drivers[best->driver].master)) {
        continue;
      }
      const auto [delay, slew] = clock_drive(d, cap, wire.max_wire_slew);
      if ((d.max_slew_ps && slew > d.max_slew_ps) || slew > sink_limit) {
        continue;
      }
      Clock_branch candidate{i, x, y, cap, radius, leaf, {}, delay + wire.max_delay, slew, wire.length};
      candidate.cell_delay_ps = delay;
      if (steps) {
        candidates.push_back(candidate);
      }
      if (!best || std::tie(d.area_um2, d.master) < std::tie(drivers[best->driver].area_um2, drivers[best->driver].master)) {
        best = std::move(candidate);
      }
    }
    if (!ahead.empty() && !leaf && !existing && !only_driver && steps == std::numeric_limits<unsigned>::max()) {
      for (const auto& candidate : candidates) {
        if (candidate.delay_ps + ahead[candidate.driver] < best->delay_ps + ahead[best->driver]) {
          best = candidate;
        }
      }
      return best;
    }
    // Walk the area/delay tradeoff. A larger cell can be slower at this load.
    // Keep the default inventory order for step zero. On an equal-area step
    // try the fastest cell first, so equivalent footprints cost only one step.
    std::ranges::sort(candidates, [&](const Clock_branch& a, const Clock_branch& b) {
      const auto& da = drivers[a.driver];
      const auto& db = drivers[b.driver];
      return std::tie(da.area_um2, a.delay_ps, a.far_slew_ps, da.master) < std::tie(db.area_um2, b.delay_ps, b.far_slew_ps, db.master);
    });
    for (auto& candidate : candidates) {
      if (best->drive_steps == steps) {
        break;
      }
      if (candidate.delay_ps < best->delay_ps && candidate.far_slew_ps <= best->far_slew_ps) {
        candidate.drive_steps = best->drive_steps + 1;
        best = std::move(candidate);
      }
    }
    return best;
  }

  Load store_branch(std::span<Load> loads, Clock_branch branch, size_t id) {
    std::ranges::sort(loads, [&](const Load& a, const Load& b) { return sinks[a.first].name < sinks[b.first].name; });
    for (const auto& p : loads) {
      branch.children.push_back(p.id);
    }
    const auto& driver = drivers[branch.driver];
    Load parent{id, loads.front().first, branch.x_um, branch.y_um, driver.input_ff, driver.input_max_slew_ps};
    if (!branch.leaf && limits.balance) {
      intervals.push_back(arrival_interval(branch, loads));
    }
    if (id == tree.branches.size()) {
      tree.branches.push_back(std::move(branch));
    } else {
      tree.branches.at(id) = std::move(branch);
    }
    return parent;
  }

  std::vector<Load> leaf_loads(const Clock_branch& branch) const {
    std::vector<Load> group;
    group.reserve(branch.children.size() + 1);
    for (auto id : branch.children) {
      const auto& s = sinks[id];
      group.push_back({id, id, s.x_um, s.y_um, s.cap_ff, s.max_slew_ps});
    }
    return group;
  }

  // Bound neighbour work in dense or coincident leaf bins. The x/y ordering
  // also supplies adjacent leaves when irregular placement leaves empty bins.
  std::vector<std::vector<size_t>> neighbours(std::span<const Load> leaves) const {
    std::vector<std::vector<size_t>> result(leaves.size());
    const auto box = bounds(leaves);
    const double w = box.xh - box.xl, h = box.yh - box.yl;
    const double pitch = std::max({1. / limits.dbu_per_um, (w + h) / leaves.size(), std::sqrt(w * h / leaves.size())});
    using Bin = std::pair<int64_t, int64_t>;
    const auto bin = [&](const Load& p) -> Bin { return {std::floor((p.x - box.xl) / pitch), std::floor((p.y - box.yl) / pitch)}; };
    std::map<Bin, std::vector<size_t>> grid;
    const auto key = [&](size_t i) { return std::tuple{leaves[i].x, leaves[i].y, leaves[i].id}; };
    std::vector<size_t> order(leaves.size());
    std::iota(order.begin(), order.end(), 0);
    std::erase_if(order, [&](size_t i) { return tree.branches[leaves[i].id].children.empty(); });
    std::ranges::sort(order, {}, key);
    for (const auto id : order) {
      grid[bin(leaves[id])].push_back(id);
    }
    for (size_t offset = 0; offset < order.size(); ++offset) {
      const auto i = order[offset];
      auto& near = result[i];
      if (offset) {
        near.push_back(order[offset - 1]);
      }
      if (offset + 1 < order.size()) {
        near.push_back(order[offset + 1]);
      }
      const auto [x, y] = bin(leaves[i]);
      for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
          const auto at = grid.find({x + dx, y + dy});
          if (at == grid.end()) {
            continue;
          }
          const auto& ids = at->second;
          const auto pivot = std::ranges::lower_bound(ids, key(i), {}, key) - ids.begin();
          for (auto j = std::max<ptrdiff_t>(0, pivot - 6); j < std::min<ptrdiff_t>(ids.size(), pivot + 7); ++j) {
            if (ids[j] != i) {
              near.push_back(ids[j]);
            }
          }
        }
      }
      const auto distance = [&](size_t j) { return std::tuple{std::abs(leaves[j].x - leaves[i].x) + std::abs(leaves[j].y - leaves[i].y), leaves[j].id}; };
      std::ranges::sort(near, {}, distance);
      near.erase(std::unique(near.begin(), near.end()), near.end());
      if (near.size() > 6) {
        near.resize(6);
      }
    }
    return result;
  }

  void refine_homes(std::vector<Load>& top, size_t first, std::span<const size_t> group_ends) {
    size_t start = first;
    for (const size_t end : group_ends) {
      auto leaves = std::span(top).subspan(start, end - start);
      double mean_delay = 0, mean_cap = 0;
      for (const auto& p : leaves) {
        mean_delay += tree.branches[p.id].delay_ps;
        mean_cap += tree.branches[p.id].load_ff;
      }
      mean_delay /= leaves.size();
      mean_cap /= leaves.size();
      std::vector<size_t> revisions(leaves.size(), 1);
      std::map<std::pair<size_t, size_t>, std::pair<size_t, size_t>> tested;
      bool changed;
      do {
        changed = false;
        const auto adjacent = neighbours(leaves);
        for (size_t i = 0; i < leaves.size(); ++i) {
          auto& from = tree.branches[leaves[i].id];
          if (from.children.empty()) {
            continue;
          }
          if (from.children.size() < 6) {
            for (auto j : adjacent[i]) {
              const auto& to = tree.branches[leaves[j].id];
              if (to.children.empty() || from.children.size() + to.children.size() > limits.fanout) {
                continue;
              }
              auto combined = leaf_loads(to);
              const auto extra = leaf_loads(from);
              combined.insert(combined.end(), extra.begin(), extra.end());
              if (auto legal = fit(combined, bounds(combined), true)) {
                leaves[j] = store_branch(combined, std::move(*legal), leaves[j].id);
                from.children.clear();
                ++revisions[i];
                ++revisions[j];
                changed = true;
                break;
              }
            }
          }
          if (from.children.empty()) {
            continue;
          }
          for (auto j : adjacent[i]) {
            if (tree.branches[leaves[j].id].children.empty()) {
              continue;
            }
            const auto [a, b] = std::minmax(i, j);
            auto& last = tested[{a, b}];
            const auto versions = std::pair{revisions[a], revisions[b]};
            if (last == versions) {
              continue;
            }
            last = versions;
            if (refine(leaves[i], leaves[j], mean_delay, mean_cap)) {
              ++revisions[i];
              ++revisions[j];
              changed = true;
            }
          }
        }
      } while (changed);
      start = end;
    }
    std::erase_if(top, [&](const Load& p) { return tree.branches[p.id].children.empty(); });
    // Only leaf branches exist here. Compact after merging while child IDs still refer to original sink pins.
    std::vector<Clock_branch> compact;
    compact.reserve(top.size());
    for (auto& p : top) {
      compact.push_back(std::move(tree.branches[p.id]));
      p.id = compact.size() - 1;
    }
    tree.branches = std::move(compact);
  }

  bool refine(Load& a, Load& b, double mean_delay, double mean_cap) {
    const auto& left = tree.branches[a.id];
    const auto& right = tree.branches[b.id];
    if (left.delay_ps == right.delay_ps) {
      return false;
    }
    auto& sender = left.delay_ps > right.delay_ps ? a : b;
    auto& receiver = left.delay_ps > right.delay_ps ? b : a;
    const auto& slow = tree.branches[sender.id];
    const auto& fast = tree.branches[receiver.id];
    if (slow.children.size() <= 6 || fast.children.size() >= limits.fanout) {
      return false;
    }
    auto from = leaf_loads(slow), to = leaf_loads(fast);
    // Rank border candidates by difference in distance to the two centres.
    // The fanout cap bounds each trial and the four nearest keep refinement linear in leaf count.
    const auto distance_delta
        = [&](const Load& p) { return std::abs(p.x - fast.x_um) + std::abs(p.y - fast.y_um) - std::abs(p.x - slow.x_um) - std::abs(p.y - slow.y_um); };
    const size_t candidates = std::min<size_t>(4, from.size());
    std::partial_sort(from.begin(), from.begin() + candidates, from.end(), [&](const Load& x, const Load& y) {
      return std::tuple{distance_delta(x), sinks[x.id].name} < std::tuple{distance_delta(y), sinks[y.id].name};
    });
    const auto cost = [&](const Clock_branch& branch) {
      const double delay = mean_delay ? (branch.delay_ps - mean_delay) / mean_delay : 0;
      const double load = mean_cap ? (branch.load_ff - mean_cap) / mean_cap : 0;
      return delay * delay + load * load;
    };
    double spread = cost(slow) + cost(fast);
    std::optional<size_t> best;
    Clock_branch new_from, new_to;
    for (size_t i = 0; i < candidates; ++i) {
      if (!sinks[from[i].id].coupled_group.empty()) {
        continue;
      }
      std::swap(from[i], from.back());
      to.push_back(from.back());
      const auto remaining = std::span(from).first(from.size() - 1);
      const auto from_box = bounds(remaining), to_box = bounds(to);
      const auto radius = [](std::span<const Load> pins, Bounds box) {
        const double x = std::midpoint(box.xl, box.xh), y = std::midpoint(box.yl, box.yh);
        double far = 0;
        for (const auto& pin : pins) {
          far = std::max(far, std::abs(pin.x - x) + std::abs(pin.y - y));
        }
        return far;
      };
      const auto max_radius = std::max(slow.radius_um, fast.radius_um);
      std::optional<Clock_branch> x, y;
      if (radius(remaining, from_box) <= max_radius && radius(to, to_box) <= max_radius) {
        x = fit(remaining, from_box, true);
        y = fit(to, to_box, true);
      }
      to.pop_back();
      std::swap(from[i], from.back());
      if (!x || !y || x->wire_um + y->wire_um > slow.wire_um + fast.wire_um || std::max(x->delay_ps, y->delay_ps) > slow.delay_ps
          || std::max(x->radius_um, y->radius_um) > std::max(slow.radius_um, fast.radius_um)
          || drivers[x->driver].area_um2 + drivers[y->driver].area_um2 > drivers[slow.driver].area_um2 + drivers[fast.driver].area_um2) {
        continue;
      }
      const double delta = cost(*x) + cost(*y);
      if (delta + 1e-12 < spread) {
        spread = delta;
        best = i;
        new_from = *x;
        new_to = *y;
      }
    }
    if (best) {
      to.push_back(from[*best]);
      from.erase(from.begin() + *best);
      sender = store_branch(from, std::move(new_from), sender.id);
      receiver = store_branch(to, std::move(new_to), receiver.id);
      ++tree.border_moves;
      return true;
    }
    return false;
  }

  // Maximum electrically legal Manhattan length on this arm. The caller has already
  // checked the zero-length connection. Keep a placement-coordinate rounding margin.
  static double reach(double length, double margin, auto&& legal) {
    if (legal(length)) {
      return std::max(0., length - margin);
    }
    double lo = 0, hi = length;
    for (int i = 0; i < std::numeric_limits<double>::digits && hi - lo > margin; ++i) {
      const double mid = std::midpoint(lo, hi);
      if (legal(mid)) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
    return std::max(0., lo - margin);
  }

  // Join two far subtrees with equal depth, or one subtree to its fixed source. A first stage
  // drives the actual child. Subsequent stages drive a repeater input. The fork
  // drives both arms, so it has a separate electrical reach.
  Load bridge(std::span<Load> children, double x, double y, const Clock_driver* source = nullptr) {
    const auto b = bounds(children);
    // The arms are equally long, unless the fork had to step aside.
    std::array<double, 2> lengths{};
    for (size_t side = 0; side < children.size(); ++side) {
      lengths[side] = std::abs(children[side].x - x) + std::abs(children[side].y - y);
    }
    const double length = std::ranges::max(lengths);
    // Arms to a fork that stepped aside run in different directions, and layers of different resistance then give them different reach.
    const auto horizontal = [&](size_t side) { return lengths[side] ? std::abs(children[side].x - x) / lengths[side] : 0; };
    const size_t directions = children.size() == 2 && std::abs(horizontal(0) - horizontal(1)) > 1e-9 ? 2 : 1;
    const double margin = std::max(2.0 / limits.dbu_per_um,
                                   32 * std::numeric_limits<double>::epsilon()
                                       * std::max({1., std::abs(b.xl), std::abs(b.xh), std::abs(b.yl), std::abs(b.yh), std::abs(x), std::abs(y), length}));
    struct Chain {
      size_t driver, depth;
      double root_span, internal_span, area, insertion_ps;
      std::array<double, 2> end_span;
    };
    std::vector<Chain> chains;
    const auto remaining = (limits.repeater_sites - tree.wire_repeaters - tree.balance_buffers - tree.schedule_buffers) / children.size();
    for (size_t i = 0; i < drivers.size(); ++i) {
      const auto& driver = drivers[i];
      Load input{0, 0, 0, 0, driver.input_ff, driver.input_max_slew_ps};
      // Probe in the direction of the arm, so that anisotropic layers give the same reach at placement.
      const auto tip = [&](Load load, size_t side, double span) {
        const double fraction = lengths[side] ? span / lengths[side] : 0;
        load.x = std::lerp(x, children[side].x, fraction);
        load.y = std::lerp(y, children[side].y, fraction);
        return load;
      };
      const auto fork = [&](double span) {
        const size_t last = children.size() - 1;
        std::array loads{tip(input, 0, std::min(span, lengths[0])), tip(input, last, std::min(span, lengths[last]))};
        return fit_at(std::span(loads).first(children.size()), x, y, false, {}, source);
      };
      const auto arm = [&](Load load, size_t side, double span) {
        const auto p = tip(load, side, span);
        return fit_at(std::span(&p, 1), x, y, false, i);
      };
      if (!fork(0) || !std::ranges::all_of(children, [&](const Load& child) { return arm(child, 0, 0).has_value(); })) {
        continue;
      }
      Chain chain{i, 1, reach(length, margin, fork), 0, 0, 0, {}};
      for (size_t side = 0; side < children.size(); ++side) {
        chain.end_span[side] = reach(lengths[side], margin, [&](double span) { return arm(children[side], side, span); });
      }
      double gap = 0;
      for (size_t side = 0; side < children.size(); ++side) {
        gap = std::max(gap, lengths[side] - chain.root_span - chain.end_span[side]);
      }
      if (gap > 0) {
        if (!arm(input, 0, 0)) {
          continue;
        }
        chain.internal_span = length;
        for (size_t side = 0; side < directions; ++side) {
          chain.internal_span = std::min(chain.internal_span, reach(length, margin, [&](double span) { return arm(input, side, span); }));
        }
        if (chain.internal_span <= 0) {
          continue;
        }
        const double extra = std::ceil(gap / chain.internal_span);
        if (extra >= static_cast<double>(remaining)) {
          continue;
        }
        chain.depth += static_cast<size_t>(extra);
      }
      if (chain.depth > remaining) {
        continue;
      }
      const auto root = fork(chain.root_span);
      if (!root) {
        continue;
      }
      chain.area = children.size() * chain.depth * driver.area_um2 + (source ? 0 : drivers[root->driver].area_um2);
      // The repeaters are trunk stages: with faster trunk drivers asked for, a chain of the same depth is chosen by its delay
      // at the wire lengths it will see, not by area.
      if ((source && limits.minimize_source_latency) || (limits.trunk_drive_steps && limits.source_buffer)) {
        // These repeaters are common to every planned sink. Compare drivers at
        // the wire lengths they will actually see, including their load on the
        // existing port/gate. A limit-of-reach delay is not the placed delay.
        const double capacity = chain.end_span[0] + (chain.depth - 1) * chain.internal_span + chain.root_span;
        const double scale = capacity ? lengths[0] / capacity : 0.;
        const auto upstream = fork(chain.root_span * scale);
        const auto end = arm(children.front(), 0, chain.end_span[0] * scale);
        if (!upstream || !end) {
          continue;
        }
        chain.insertion_ps = upstream->delay_ps + end->delay_ps;
        if (chain.depth > 1) {
          const auto middle = arm(input, 0, chain.internal_span * scale);
          if (!middle) {
            continue;
          }
          chain.insertion_ps += (chain.depth - 1) * middle->delay_ps;
        }
      }
      chains.push_back(chain);
    }
    std::ranges::sort(chains, {}, [&](const Chain& c) { return std::tie(c.depth, c.insertion_ps, c.area, drivers[c.driver].master); });
    if (chains.empty()) {
      throw Clock_infeasible("no legal clock repeater chain "
                             + (source ? "from source to " + sinks[children.front().first].name
                                       : "between " + sinks[children.front().first].name + " and " + sinks[children.back().first].name)
                             + std::format(" ({:.0f} um", length)
                             // The usual cause from a source: its retained pins alone already use its drive, so no first stage fits.
                             + (source
                                        && std::ranges::none_of(drivers,
                                                                [&](const Clock_driver& d) {
                                                                  Load input{0, 0, x, y, d.input_ff, d.input_max_slew_ps};
                                                                  return fit_at(std::span(&input, 1), x, y, false, {}, source).has_value();
                                                                })
                                    ? std::format("; the source drives no buffer input beside it with its {} retained pins)", direct_loads.size())
                                    : std::string(")")));
    }
    // Every stage stands on a shortest way to the fork, and a fork of two arms in the middle of one between them. Where macros cover
    // all of them a stage steps aside, which makes the hops longer than planned, and a channel between two macros is too narrow for
    // some buffers. If a chain fails there the next best one is tried. If none is left the stages stay on the straight line, over the
    // macros.
    std::array storage{children.front(), children.back()};
    auto tips = std::span(storage).first(children.size());
    std::array<std::vector<Clock_branch>, 2> stages;
    std::optional<Clock_branch> root;
    const auto stand = [&](const Chain& chain, bool clear) -> std::string {  // why the chain fails, empty when it stands
      const auto along = [&](size_t side, size_t k) {                        // in proportion to each stage's legal reach
        const double capacity = chain.end_span[side] + (chain.depth - 1) * chain.internal_span + chain.root_span;
        return capacity ? (chain.end_span[side] + k * chain.internal_span) / capacity : 0;
      };
      std::ranges::copy(children, tips.begin());
      std::pair middle{x, y};
      std::array<std::vector<std::pair<double, double>>, 2> ways;  // the places of the stages from `way_first` on
      std::array<size_t, 2> way_first{};
      if (clear && !source && children.size() == 2) {
        const auto &one = children[0], &other = children[1];
        const double half = (std::abs(one.x - other.x) + std::abs(one.y - other.y)) / 2;
        std::vector<double> distances;
        for (size_t k = 0; k < chain.depth; ++k) {
          distances.push_back(half * along(0, k));
        }
        distances.push_back(half);
        for (size_t k = chain.depth; k-- > 0;) {
          distances.push_back(half * (2 - along(1, k)));
        }
        if (const auto way = way_sites(limits.obstacles, one.x, one.y, other.x, other.y, distances); !way.empty()) {
          middle = way[chain.depth];
          ways[0].assign(way.begin(), way.begin() + long(chain.depth));
          ways[1].assign(way.rbegin(), way.rbegin() + long(chain.depth));
        }
      }
      for (size_t side = 0; side < tips.size(); ++side) {
        stages[side].clear();
        for (size_t k = 0; k < chain.depth; ++k) {
          auto& tip = tips[side];
          std::pair site{std::lerp(children[side].x, middle.first, along(side, k)), std::lerp(children[side].y, middle.second, along(side, k))};
          if (clear) {
            auto& way = ways[side];
            if (way.empty()) {  // the way starts where the stage before it stands
              const double left = std::abs(tip.x - middle.first) + std::abs(tip.y - middle.second), done = k ? along(side, k - 1) : 0;
              std::vector<double> distances;
              for (size_t j = k; j < chain.depth; ++j) {
                distances.push_back(done < 1 ? left * (along(side, j) - done) / (1 - done) : 0);
              }
              way = way_sites(limits.obstacles, tip.x, tip.y, middle.first, middle.second, distances);
              way_first[side] = k;
            }
            site = way.empty() ? clear_site(limits.obstacles, site.first, site.second) : way[k - way_first[side]];
          }
          auto stage = fit_at(std::span(&tip, 1), site.first, site.second, false, chain.driver);
          if (!stage) {
            return "unrealizable clock wire repeater at " + sinks[tip.first].name;
          }
          tip = {tip.id, tip.first, stage->x_um, stage->y_um, drivers[chain.driver].input_ff, drivers[chain.driver].input_max_slew_ps};
          stages[side].push_back(std::move(*stage));
        }
      }
      root = fit_at(tips, middle.first, middle.second, false, {}, source);
      return root ? "" : "unrealizable clock fork at " + sinks[tips[0].first].name;
    };
    const Chain* best = nullptr;
    std::string refused;  // the reason of the best chain
    for (const bool clear : {!limits.obstacles.empty(), false}) {
      for (const auto& chain : chains) {
        if (auto reason = stand(chain, clear); reason.empty()) {
          best = &chain;
          break;
        } else if (&chain == &chains.front()) {
          refused = std::move(reason);
        }
      }
      if (best || !clear) {
        break;
      }
    }
    if (!best) {
      throw Clock_infeasible(refused);
    }
    std::ranges::copy(children, tips.begin());
    for (size_t side = 0; side < tips.size(); ++side) {
      for (auto& stage : stages[side]) {
        tips[side] = store_branch(std::span(&tips[side], 1), std::move(stage), tree.branches.size());
      }
    }
    tree.wire_repeaters += tips.size() * best->depth;
    if (source) {
      return tips.front();
    }
    balance_arms(tips, *root);
    return store_branch(tips, std::move(*root), tree.branches.size());
  }

  Repeated_wire repeated_wire() const {
    constexpr double none = std::numeric_limits<double>::infinity();
    Repeated_wire wire;
    for (const bool vertical : {true, false}) {
      double& pace = wire.ps_um[vertical] = none;
      for (size_t d = 0; d < drivers.size(); ++d) {
        double least = none;
        for (double um = 2; um < 5000; um *= 1.25) {
          const double ps_um = stage_ps(d, d, um, vertical) / um;
          if (ps_um == none || ps_um > 1.1 * least) {
            break;
          }
          least = std::min(least, ps_um);
          if (ps_um < pace) {
            pace = ps_um;
            wire.stage_um[vertical] = um;
            wire.driver = d;
          }
        }
      }
      pace = std::max(pace, 1e-3);
    }
    for (size_t d = 0; d < drivers.size(); ++d) {
      wire.ahead.push_back(stage_ps(wire.driver, d, wire.stage_um[0] / 2, false));
    }
    const auto mean = [&](double Clock_driver::* value) {
      return std::ranges::fold_left(drivers | std::views::transform(value), 0., std::plus{}) / double(drivers.size());
    };
    wire.slew_gain = mean(&Clock_driver::slew_gain);
    wire.reference_slew_ps = mean(&Clock_driver::reference_slew_ps);
    // A buffer of the smallest size has to bring a clock pin four stage delays: that many are about a tenth of a clock period, and the
    // buffer about a tenth of the area that a design has for each of its flops.
    if (const double least = std::ranges::min(drivers | std::views::transform(&Clock_driver::area_um2)); least > 0) {
      wire.area_price = 4 * std::ranges::min(wire.ps_um) * std::ranges::max(wire.stage_um) / least;
    }
    return wire;
  }

  // From the input of a stage to the input of the next one; infinite when it does not reach so far.
  double stage_ps(size_t driver, size_t next, double um, bool vertical) const {
    const Load input{0, 0, vertical ? 0 : um, vertical ? um : 0, drivers[next].input_ff, drivers[next].input_max_slew_ps};
    const auto stage = fit_uncached(std::span(&input, 1), 0, 0, false, driver, nullptr, 0U, std::numeric_limits<double>::infinity());
    return stage ? stage->delay_ps : std::numeric_limits<double>::infinity();
  }

  Trunk_ways& grown() { return cache && cache->state ? cache->state->grown : own_trunk; }
  const Trunk_ways& grown() const { return cache && cache->state ? cache->state->grown : own_trunk; }
  const Repeated_wire& long_wire() {
    auto& wire = grown().wire;
    return wire ? *wire : wire.emplace(repeated_wire());
  }

  // Finds the ways from the source to the leaves. False when no stage reaches along a wire, or a leaf cannot be reached.
  bool find_ways(std::span<const Load> leaves, const Clock_source& source) {
    auto& known = grown();
    const auto& reach = long_wire().stage_um;
    if (reach[0] <= 0 || reach[1] <= 0) {
      return false;
    }
    std::vector<std::pair<double, double>> ends{
        {source.x_um, source.y_um}
    };
    for (const auto& leaf : leaves) {
      ends.emplace_back(leaf.x, leaf.y);
    }
    if (known.ends == ends) {
      return !known.places.empty();
    }
    if (source_reaches(leaves, source)) {
      known.places = {
          {source.x_um, source.y_um, 0, {0}}
      };
    } else {
      const double grain = std::ranges::min(reach) / 64;
      std::map<std::tuple<double, bool, size_t, size_t>, double> wires;
      const auto bare_ps = [&](const std::pair<double, double>& from, const std::pair<double, double>& to) {
        const double side = room(from.first, from.second) + 1e-9;
        const double dx = std::abs(from.first - to.first), dy = std::abs(from.second - to.second), um = std::ceil((dx + dy) / grain) * grain;
        const auto fitting = size_t(std::ranges::count_if(drivers, [&](const Clock_driver& d) { return d.side_um <= side; }));
        const size_t next = landing(to.first, to.second);
        const auto [it, fresh] = wires.try_emplace({um, dy > dx, fitting, next}, std::numeric_limits<double>::infinity());
        for (size_t d = 0; fresh && d < drivers.size(); ++d) {
          if (drivers[d].side_um <= side) {
            it->second = std::min(it->second, stage_ps(d, next, um, dy > dx));
          }
        }
        return it->second;
      };
      known.places = clock_ways(std::span(ends).subspan(1), ends.front(), limits.obstacles, {known.wire->ps_um, bare_ps, std::ranges::min(reach)});
    }
    known.ends = std::move(ends);
    known.trunk.reset();
    return !known.places.empty();
  }
  // The source reaches the only leaf without a stage between them.
  bool source_reaches(std::span<const Load> leaves, const Clock_source& source) const {
    return leaves.size() == 1 && within_reach(leaves.front(), source.x_um, source.y_um);
  }
  // One stage of a long wire reaches from (x, y) to p.
  bool within_reach(const Load& p, double x, double y) const {
    const auto& reach = grown().wire->stage_um;
    return std::abs(p.x - x) / reach[0] + std::abs(p.y - y) / reach[1] <= 1;
  }
  // The wire over a macro reaches farthest to the smallest input that has room on the other side.
  size_t landing(double x, double y) const {
    const double side = room(x, y) + 1e-9;
    size_t least = 0;
    for (size_t d = 1; d < drivers.size(); ++d) {
      const bool fits = drivers[d].side_um <= side, better = drivers[d].input_ff < drivers[least].input_ff;
      if (fits && (better || drivers[least].side_um > side)) {
        least = d;
      }
    }
    return least;
  }

  double pins_below(size_t id) const {
    double sum = 0;
    for (const auto child : tree.branches[id].children) {
      sum += tree.branches[id].leaf ? sinks[child].weight : pins_below(child);
    }
    return sum;
  }
  // The stages that a leaf can be, one for each drive step.
  const std::vector<Clock_branch>& leaf_sizes(const Clock_branch& leaf) {
    const auto [it, fresh] = grown().leaf_sizes.try_emplace(leaf.children);
    if (fresh) {
      const auto members = leaf_loads(leaf);
      for (unsigned steps = 0; steps <= limits.leaf_drive_steps; ++steps) {
        auto fit = fit_at(members, leaf.x_um, leaf.y_um, true, {}, nullptr, steps);
        if (!fit || fit->drive_steps != steps) {
          break;
        }
        it->second.push_back(std::move(*fit));
      }
    }
    return it->second;
  }

  // The delay of a stage, with what its transition adds behind each of its loads: a clock pin reacts to it like a buffer.
  double felt_ps(const Clock_branch& stage) const {
    const auto& wire = *grown().wire;
    return stage.delay_ps + wire.slew_gain * (stage.far_slew_ps - wire.reference_slew_ps);
  }
  // What a stage costs in the measure of clock_trunk.hpp, before clock pins of this weight.
  double stage_cost(const Clock_branch& stage, double weight) const {
    return weight * felt_ps(stage) + grown().wire->area_price * drivers[stage.driver].area_um2;
  }

  // A strong driver does not help a leaf whose pins stand far apart. Cuts it in two where one more stage with a leaf on each side costs less.
  void divide_wide_leaves(std::vector<Load>& top, size_t first) {
    if (std::ranges::min(long_wire().stage_um) <= 0) {
      return;
    }
    for (size_t i = first; i < top.size();) {
      if (auto pins = leaf_loads(tree.branches[top[i].id]); !divide_leaf(top, i, pins)) {
        ++i;
      }
    }
  }
  bool divide_leaf(std::vector<Load>& top, size_t index, std::vector<Load>& pins) {
    const size_t mid = closest_halves(pins);
    if (!mid) {
      return false;
    }
    const auto weight
        = [&](std::span<const Load> group) { return std::ranges::fold_left(group, 0., [&](double sum, const Load& p) { return sum + sinks[p.id].weight; }); };
    const auto least = [&](const Clock_branch& leaf, double pins_behind) -> const Clock_branch& {
      return *std::ranges::min_element(leaf_sizes(leaf), {}, [&](const Clock_branch& size) { return stage_cost(size, pins_behind); });
    };
    const double all = weight(pins);
    const std::array halves{std::span(pins).first(mid), std::span(pins).subspan(mid)};
    std::array<Clock_branch, 2> parts;
    std::vector<Load> inputs;
    double cost = 0;
    for (size_t k = 0; k < halves.size(); ++k) {
      auto part = fit(halves[k], bounds(halves[k]), true);
      if (!part) {
        return false;
      }
      auto alone = *part;
      std::ranges::sort(halves[k], {}, [&](const Load& p) { return sinks[p.id].name; });
      for (const auto& p : halves[k]) {
        alone.children.push_back(p.id);
      }
      const auto& size = least(alone, weight(halves[k]));
      const auto& driver = drivers[size.driver];
      cost += stage_cost(size, weight(halves[k]));
      inputs.push_back({halves[k].front().id, halves[k].front().id, size.x_um, size.y_um, driver.input_ff, driver.input_max_slew_ps});
      parts[k] = std::move(*part);
    }
    const auto& leaf = tree.branches[top[index].id];
    const auto stage = fit_at(inputs, leaf.x_um, leaf.y_um, false);
    if (!stage || cost + stage_cost(*stage, all) >= stage_cost(least(leaf, all), all)) {
      return false;
    }
    top[index] = store_branch(halves[0], std::move(parts[0]), top[index].id);
    top.push_back(store_branch(halves[1], std::move(parts[1]), tree.branches.size()));
    return true;
  }
  // Orders the pins so that those before and those after the returned place stand close together. Zero when a discrete gate fork, which
  // stays whole, leaves nothing to cut.
  size_t closest_halves(std::vector<Load>& pins) const {
    const auto fork = [&](const Load& p) -> const Pin_label& { return sinks[p.id].coupled_group; };
    std::vector<Load> best;
    double least = std::numeric_limits<double>::infinity();
    size_t mid = 0;
    for (const bool vertical : {false, true}) {
      std::ranges::sort(pins, {}, [&](const Load& p) {
        const bool alone = fork(p).empty();
        const auto box = alone ? Bounds{p.x, p.y, p.x, p.y} : groups.at(fork(p));
        const double x = std::midpoint(box.xl, box.xh), y = std::midpoint(box.yl, box.yh);
        return std::tuple{vertical ? y : x, vertical ? x : y, !alone, alone ? sinks[p.id].name : fork(p), sinks[p.id].name};
      });
      // The wire delay of each part grows with the square of its size.
      const auto spread = [&](std::span<const Load> group) {
        const auto box = bounds(group);
        return std::pow(box.xh - box.xl + box.yh - box.yl, 2)
               * std::ranges::fold_left(group, 0., [&](double sum, const Load& p) { return sum + sinks[p.id].weight; });
      };
      size_t cut = 0;
      for (size_t i = 1; i < pins.size(); ++i) {
        if (!fork(pins[i]).empty() && fork(pins[i]) == fork(pins[i - 1])) {
          continue;
        }
        if (const double both = spread(std::span(pins).first(i)) + spread(std::span(pins).subspan(i)); both < least) {
          least = both;
          cut = i;
        }
      }
      if (cut) {
        best = pins;
        mid = cut;
      }
    }
    if (mid) {
      pins = std::move(best);
    }
    return mid;
  }

  // Chooses the trunk of clock_trunk.hpp. With `sizes` the loads are leaves, and get their drivers in the same choice, except those with a
  // schedule. False when there is no such trunk.
  bool choose_trunk(std::span<Load> loads, const Clock_source& source, bool sizes) {
    if (!find_ways(loads, source)) {
      return false;
    }
    const auto& wire = long_wire();
    std::vector<Trunk_pin> pins;
    for (const auto& load : loads) {
      Trunk_pin pin{load.x, load.y, pins_below(load.id)};
      const auto& leaf = tree.branches[load.id];
      if (sizes && std::ranges::none_of(leaf.children, [&](size_t id) { return sinks[id].drive_steps.has_value(); })) {
        for (const auto& size : leaf_sizes(leaf)) {
          const auto& driver = drivers[size.driver];
          pin.sizes.push_back({driver.input_ff, driver.input_max_slew_ps, felt_ps(size), driver.area_um2});
        }
      }
      if (pin.sizes.empty()) {
        pin.sizes.push_back({load.cap, load.max_slew});
      }
      pins.push_back(std::move(pin));
    }
    const auto base = limits.directional_rc.value_or(std::array{limits.wire_ohm_um, limits.wire_ff_um, limits.wire_ohm_um, limits.wire_ff_um});
    Trunk_model model{.drivers = drivers,
                      .rc = limits.trunk_rc.value_or(base),
                      .fanout = limits.stage_fanout(false),
                      .max_slew_ps = limits.target_slew_ps,
                      .area_price = wire.area_price,
                      .reference_slew_ps = wire.reference_slew_ps,
                      .slew_gain = wire.slew_gain,
                      .room = [&](double x, double y) { return room(x, y); },
                      .source = source.driver,
                      .source_sizes = source.sizes};
    const bool ideal = source.driver.arcs.empty() && source.driver.resistance_ohm <= 0;  // a port: it would drive any wire at no cost
    const size_t most = source.driver.max_fanout ? std::min(model.fanout, source.driver.max_fanout) : model.fanout;
    model.source_inputs = ideal ? source_reaches(loads, source) : limits.allow_source_fork && source.direct.empty() ? most : 1;
    for (const auto& pin : source.direct) {
      model.source_ff += pin.cap_ff + std::abs(pin.x_um - source.x_um) * base[1] + std::abs(pin.y_um - source.y_um) * base[3];
    }
    auto& known = grown();
    std::vector<std::pair<std::string, double>> others;
    for (const auto& size : source.sizes) {
      others.emplace_back(size.driver.master, size.price_ps);
    }
    const std::tuple from{source.driver.master, source.driver.reference_slew_ps, model.source_ff, model.source_inputs, std::move(others)};
    if (!known.trunk || known.pins != pins || known.source != from) {
      known.trunk = plan_trunk(known.places, pins, model);
      known.pins = std::move(pins);
      known.source = from;
    }
    for (size_t i = 0; known.trunk && i < loads.size(); ++i) {
      if (known.pins[i].sizes.size() > 1) {
        auto& leaf = tree.branches[loads[i].id];
        if (const auto& size = leaf_sizes(leaf).at(known.trunk->sizes[i]); size.drive_steps != leaf.drive_steps) {
          auto members = leaf_loads(leaf);
          loads[i] = store_branch(members, size, loads[i].id);
        }
      }
    }
    return known.trunk.has_value();
  }

  // The source in front of the pins of its only leaf, without a buffer: in the size that costs least, when that is less than the chosen trunk.
  struct Bare_leaf {
    std::optional<size_t> size;  // one of the sizes of the source
    double delay_ps;
  };
  std::optional<Bare_leaf> without_buffer(const Load& load, const Clock_source& source) const {
    const auto& leaf = tree.branches[load.id];
    if (std::ranges::any_of(leaf.children, [&](size_t id) { return sinks[id].drive_steps.has_value(); })) {
      return {};  // a schedule names its buffer
    }
    const auto pins = leaf_loads(leaf);
    const double weight = pins_below(load.id);
    double least = grown().trunk->cost;
    std::optional<Bare_leaf> best;
    const auto offer = [&](const Clock_driver& driver, double price, std::optional<size_t> size) {
      if (const auto stage = fit_at(pins, source.x_um, source.y_um, true, {}, &driver)) {
        if (const double cost = weight * felt_ps(*stage) + price; cost < least) {
          least = cost;
          best = {size, stage->delay_ps};
        }
      }
    };
    offer(source.driver, 0, {});
    for (size_t k = 0; k < source.sizes.size(); ++k) {
      const auto& other = source.sizes[k];
      offer(other.driver, other.price_ps + grown().wire->area_price * (other.driver.area_um2 - source.driver.area_um2), k);
    }
    return best;
  }
  Clock_tree drive_pins(const Load& load, Clock_source source, std::optional<size_t> size) const {
    if (size) {
      source.driver = Clock_driver(source.sizes.at(*size).driver);
    }
    source.direct = sinks;
    const std::vector<Clock_sink> none;
    auto bare = Planner(none, drivers, limits, nullptr).run(std::move(source), Plan_depth::tree);
    bare.source_size = size;
    bare.source_pins = tree.branches[load.id].children;
    bare.arrival_ps = std::exchange(bare.retained_arrival_ps, {});
    return bare;
  }
  // From the source through the chosen trunk to the last pin of the only leaf.
  double trunk_delay(std::span<const Load> leaf, const Clock_source& source) {
    const auto branches = tree.branches.size(), repeaters = tree.wire_repeaters;
    double ps = 0;
    try {
      auto driven = build_trunk(leaf, source);
      if (driven.empty()) {
        driven.push_back(leaf.front());
      }
      if (const auto stage = fit_at(driven, source.x_um, source.y_um, false, {}, &source.driver)) {
        ps = stage->delay_ps;
      }
      for (size_t id = driven.front().id;; id = tree.branches[id].children.front()) {
        ps += tree.branches[id].delay_ps;
        if (tree.branches[id].leaf) {
          break;
        }
      }
    } catch (const Clock_infeasible&) {  // so the plan will not have this trunk either
    }
    tree.branches.resize(branches);
    tree.wire_repeaters = repeaters;
    return ps;
  }

  // Its stages, as branches. Returns what the source drives; nothing when it drives the only leaf itself.
  std::vector<Load> build_trunk(std::span<const Load> leaves, const Clock_source& source) {
    const auto& trunk = *grown().trunk;
    const auto& places = grown().places;
    std::vector<Load> stages, driven;
    const auto add_stage = [&](std::vector<Load>& loads, double x, double y, std::optional<size_t> driver) {
      auto branch = fit_at(loads, x, y, false, driver);
      if (!branch && driver) {
        branch = fit_at(loads, x, y, false);
      }
      if (!branch || tree.wire_repeaters + tree.balance_buffers + tree.schedule_buffers >= limits.repeater_sites) {
        throw Clock_infeasible("no legal clock trunk stage at " + sinks[loads.front().first].name);
      }
      tree.wire_repeaters += loads.size() == 1;
      return store_branch(loads, std::move(*branch), tree.branches.size());
    };
    for (const auto& stage : trunk.stages) {
      std::vector<Load> loads;
      for (const auto pin : stage.pins) {
        loads.push_back(leaves[pin]);
      }
      for (const auto below : stage.stages) {
        loads.push_back(stages[below]);
      }
      stages.push_back(add_stage(loads, places[stage.place].x, places[stage.place].y, stage.driver));
    }
    for (const auto pin : trunk.pins) {
      driven.push_back(leaves[pin]);
    }
    for (const auto root : trunk.roots) {
      driven.push_back(stages[root]);
    }
    if (stages.empty() && driven.size() == 1) {
      driven.clear();
    }
    // The choice counts the wires along the ways, with the RC of the trunk. On its own net the source may be too weak for all of them.
    if (driven.size() > 1 && !fit_at(driven, source.x_um, source.y_um, false, {}, &source.driver)) {
      driven.assign(1, add_stage(driven, places.back().x, places.back().y, {}));
    }
    return driven;
  }

  // The trunk of a tree that is not balanced, on the ways of clock_ways.hpp. From their ends inward a stage stands where its loads reach
  // the limits of the drivers, or where one more stage is faster than a longer wire. Where ways meet, the latest loads stay on the wire
  // and a stage takes the others off it. Returns what the source drives; nothing when it reaches the only leaf itself.
  std::vector<Load> grow_from_source(std::span<const Load> leaves, const Clock_source& source) {
    if (!find_ways(leaves, source) || source_reaches(leaves, source)) {
      return {};
    }
    const auto& ways = grown().places;
    ahead = grown().wire->ahead;
    std::map<size_t, double> below;  // from the input of a stage to its last leaf
    const auto latency = [&](const Load& p) {
      if (const auto it = below.find(p.id); it != below.end()) {
        return it->second;
      }
      size_t id = p.id;
      while (!tree.branches[id].leaf) {  // the padding of a leaf must not move the trunk
        id = tree.branches[id].children.front();
      }
      return tree.branches[id].delay_ps;
    };
    const auto last = [&](std::span<const Load> loads) { return std::ranges::max(loads | std::views::transform(latency)); };
    const auto add_stage = [&](std::vector<Load>& loads, double x, double y, std::optional<size_t> only_driver = {}) {
      auto stage = fit_at(loads, x, y, false, only_driver);
      if (!stage || tree.wire_repeaters + tree.balance_buffers + tree.schedule_buffers >= limits.repeater_sites) {
        throw Clock_infeasible("no legal clock trunk stage at " + sinks[loads.front().first].name);
      }
      const double ps = stage->delay_ps + last(loads);
      tree.wire_repeaters += loads.size() == 1;
      const Load input = store_branch(loads, std::move(*stage), tree.branches.size());
      below[input.id] = ps;
      loads.assign(1, input);
    };
    struct Arm {
      std::vector<Load> loads;
      double x, y;  // the last place where one stage drives them
    };
    std::vector<std::vector<Arm>> arms(ways.size());
    for (size_t i = 0; i < ways.size(); ++i) {
      const double x = ways[i].x, y = ways[i].y;
      auto here = std::move(arms[i]);
      for (const auto leaf : ways[i].leaves) {
        const auto [leaf_x, leaf_y] = clear_site(limits.obstacles, leaves[leaf].x, leaves[leaf].y);
        here.push_back({{leaves[leaf]}, leaf_x, leaf_y});
      }
      for (auto& arm : here) {
        if (!std::ranges::all_of(arm.loads, [&](const Load& p) { return within_reach(p, x, y); }) || !fit_at(arm.loads, x, y, false)) {
          add_stage(arm.loads, arm.x, arm.y);
          if (!fit_at(arm.loads, x, y, false)) {
            add_stage(arm.loads, arm.x, arm.y, landing(arm.x, arm.y));
          }
          if (!fit_at(arm.loads, x, y, false)) {
            throw Clock_infeasible("no legal clock trunk wire at " + sinks[arm.loads.front().first].name);
          }
        }
      }
      for (bool whole = false; here.size() > 1;) {
        std::ranges::stable_sort(here, std::ranges::greater{}, [&](const Arm& arm) { return last(arm.loads); });
        std::vector<Arm> joined;
        for (auto& arm : here) {
          const auto home = std::ranges::find_if(joined, [&](const Arm& other) {
            auto all = other.loads;
            all.insert(all.end(), arm.loads.begin(), arm.loads.end());
            return fit_at(all, x, y, false).has_value();
          });
          if (home == joined.end()) {
            joined.push_back(std::move(arm));
          } else {
            home->loads.insert(home->loads.end(), arm.loads.begin(), arm.loads.end());
          }
        }
        const bool same = joined.size() == here.size();
        here = std::move(joined);
        if (same && whole) {
          throw Clock_infeasible("clock trunk stages cannot join at " + sinks[here.front().loads.front().first].name);
        }
        // The latest group stays on the wire, unless that brings nothing.
        for (size_t k = same ? 0 : 1; k < here.size(); ++k) {
          if (auto& loads = here[k].loads; loads.size() > 1 || loads.front().x != x || loads.front().y != y) {
            add_stage(loads, x, y);
          }
        }
        whole = same;
      }
      auto& arm = here.front();
      if (i + 1 < ways.size()) {
        arm.x = x;
        arm.y = y;
        arms[ways[i].up].push_back(std::move(arm));
        continue;
      }
      if (!limits.allow_source_fork || !source.direct.empty() || arm.loads.size() < 2 || !faster_direct_fork(arm.loads, source)) {
        add_stage(arm.loads, x, y);
      }
      return std::move(arm.loads);
    }
    return {};
  }

  // Keep a relocated phase pin from shifting every median in its domain.
  // Reconstruct the original spatial partitions, assign each fork to the
  // region containing its stationary pin, and refit at the real positions.
  void partition_moved_phases(const std::vector<Load>& flops, std::vector<Load>& top) {
    auto seed_loads = flops;
    for (auto& load : seed_loads) {
      if (const auto& previous = sinks[load.id].previous_position) {
        std::tie(load.x, load.y) = *previous;
      }
    }
    Planner seed(sinks, drivers, limits, nullptr);
    std::vector<Load> seed_roots;
    seed.partition(seed_loads, 0, seed_loads.size(), true, seed_roots);
    std::unordered_map<size_t, size_t> region;
    std::map<Pin_label, size_t> anchors;
    for (size_t i = 0; i < seed.tree.branches.size(); ++i) {
      for (const auto pin : seed.tree.branches[i].children) {
        region[pin] = i;
        const auto& s = sinks[pin];
        if (!s.coupled_group.empty()) {
          const auto [it, inserted] = anchors.try_emplace(s.coupled_group, pin);
          const auto& old = sinks[it->second];
          if (!inserted && std::pair{s.previous_position.has_value(), s.name} < std::pair{old.previous_position.has_value(), old.name}) {
            it->second = pin;
          }
        }
      }
    }
    std::vector<std::vector<Load>> batches(seed.tree.branches.size());
    for (const auto& load : flops) {
      const auto& group = sinks[load.id].coupled_group;
      batches[region.at(group.empty() ? load.id : anchors.at(group))].push_back(load);
    }
    for (auto& batch : batches) {
      if (!batch.empty()) {
        partition(batch, 0, batch.size(), true, top);
      }
    }
  }

  void split_scheduled_leaf(std::vector<Load>& top, size_t index) {
    const size_t id = top[index].id;
    auto members = leaf_loads(tree.branches[id]);
    std::map<Pin_label, unsigned> fork_steps;
    for (const auto& load : members) {
      const auto& s = sinks[load.id];
      if (s.drive_steps && !s.coupled_group.empty()) {
        const auto [it, fresh] = fork_steps.emplace(s.coupled_group, *s.drive_steps);
        if (!fresh && it->second != *s.drive_steps) {
          throw std::invalid_argument("conflicting clock leaf schedule in discrete gate fork " + s.coupled_group);
        }
      }
    }
    std::map<unsigned, std::vector<Load>> groups_by_drive;
    for (const auto& load : members) {
      const auto& s = sinks[load.id];
      const auto fork = fork_steps.find(s.coupled_group);
      const auto drive = fork == fork_steps.end() ? s.drive_steps.value_or(tree.branches[id].drive_steps) : fork->second;
      groups_by_drive[drive].push_back(load);
    }
    std::vector<Load> replacements;
    for (auto& [drive, group] : groups_by_drive) {
      partition(group, 0, group.size(), true, replacements, replacements.empty() ? std::optional{id} : std::nullopt);
    }
    top[index] = replacements.front();
    top.insert(top.end(), replacements.begin() + 1, replacements.end());
  }

  void partition(std::vector<Load>& loads, size_t lo, size_t hi, bool leaf, std::vector<Load>& parents, std::optional<size_t> replace = {}) {
    const size_t n = hi - lo;
    auto group = std::span(loads).subspan(lo, n);
    const auto b = bounds(group);
    if (auto branch = fit(group, b, leaf)) {
      if (!leaf) {
        balance_arms(group, *branch);
      }
      parents.push_back(store_branch(group, std::move(*branch), replace.value_or(tree.branches.size())));
      return;
    }
    if (n == 1) {
      throw Clock_infeasible("no legal clock driver for " + sinks[loads[lo].first].name);
    }
    if (!leaf && n == 2) {
      // The middle of a shortest way between them, so both arms are equally long.
      const auto &one = group[0], &other = group[1];
      const double half = (std::abs(one.x - other.x) + std::abs(one.y - other.y)) / 2;
      const std::pair middle{std::midpoint(b.xl, b.xh), std::midpoint(b.yl, b.yh)};
      if (!limits.obstacles.empty()) {
        const auto way = way_sites(limits.obstacles, one.x, one.y, other.x, other.y, std::span(&half, 1));
        const auto site = way.empty() ? clear_site(limits.obstacles, middle.first, middle.second) : way.front();
        if (site != middle) {
          try {
            parents.push_back(bridge(group, site.first, site.second));
            return;
          } catch (const Clock_infeasible&) {
            // The way past the macros can be too long for the drivers. The straight one is left.
          }
        }
      }
      parents.push_back(bridge(group, middle.first, middle.second));
      return;
    }
    const bool horizontal = b.xh - b.xl >= b.yh - b.yl;
    size_t mid = lo + n / 2;
    if (const size_t cap = limits.stage_fanout(leaf); n > cap) {
      // More than a group's worth: cut whole groups' worth off, so the pieces fill to the limit. Halving by count
      // alone leaves 25 pins as 12 and 13, and 51,677 as 4,096 leaves of about 12 instead of 2,154 of 24.
      const size_t g = (n + cap - 1) / cap;
      mid = lo + n * (g / 2) / g;
    }
    // A discrete gate fork with more pins than a leaf may drive has no common leaf at any site (NVDLA partition_o: 45
    // latches and their gate on one synthesis buffer, 50 pins across the die). Its pins are cut by position like
    // flops, each piece on its own leaf, and the balanced tree above bounds the skew between them.
    const auto& fork = sinks[group.front().id].coupled_group;
    const bool oversize_fork = leaf && !fork.empty() && group_sizes.contains(fork) && group_sizes.at(fork) > limits.fanout
                               && std::ranges::all_of(group, [&](const Load& p) { return sinks[p.id].coupled_group == fork; });
    const auto by_position = [&] {
      const auto order = [&](const Load& a, const Load& c) {
        return horizontal ? std::tie(a.x, a.y, sinks[a.first].name) < std::tie(c.x, c.y, sinks[c.first].name)
                          : std::tie(a.y, a.x, sinks[a.first].name) < std::tie(c.y, c.x, sinks[c.first].name);
      };
      if (leaf && n <= limits.fanout) {
        // Electrical or radius failure. Isolate the spatial outliers across the widest gap.
        std::ranges::sort(group, order);
        const auto gap = [&](size_t i) { return horizontal ? loads[i].x - loads[i - 1].x : loads[i].y - loads[i - 1].y; };
        for (size_t i = lo + 1; i < hi; ++i) {
          if (gap(i) > gap(mid)) {
            mid = i;
          }
        }
      } else {
        std::nth_element(loads.begin() + lo, loads.begin() + mid, loads.begin() + hi, order);
      }
    };
    if (leaf && !groups.empty() && !oversize_fork) {
      const auto key = [&](const Load& p) {
        const auto& sink = sinks[p.id];
        double x = p.x, y = p.y;
        if (!sink.coupled_group.empty()) {
          const auto& box = groups.at(sink.coupled_group);
          x = std::midpoint(box.xl, box.xh);
          y = std::midpoint(box.yl, box.yh);
        }
        return std::tuple{horizontal ? x : y, horizontal ? y : x, !sink.coupled_group.empty(), sink.coupled_group.empty() ? sink.name : sink.coupled_group,
                          sink.name};
      };
      std::ranges::sort(group, {}, key);
      const auto& name = sinks[loads[mid].id].coupled_group;
      if (!name.empty() && sinks[loads[mid - 1].id].coupled_group == name) {
        size_t left = mid - 1, right = mid + 1;
        while (left > lo && sinks[loads[left - 1].id].coupled_group == name) {
          --left;
        }
        while (right < hi && sinks[loads[right].id].coupled_group == name) {
          ++right;
        }
        if (left == lo && right == hi) {
          // The whole group is one fork and no legal leaf driver reaches its pins. A fork the caller found unfit at its
          // placed pins is cut by position like an oversize fork, and listed for the report.
          auto what = std::format("{} ({} pins spanning {:.1f} by {:.1f} um)", name.str(), n, b.xh - b.xl, b.yh - b.yl);
          if (!limits.cut_forks.contains(name)) {
            throw Clock_fork_infeasible("no legal common clock leaf for discrete gate fork " + what);
          }
          if (cut_fork_names.insert(name).second) {
            tree.cut_forks.push_back(std::move(what));
          }
          by_position();
        } else {
          mid = (right == hi || (left != lo && mid - left <= right - mid)) ? left : right;
        }
      }
    } else {
      by_position();
    }
    partition(loads, lo, mid, leaf, parents, replace);
    partition(loads, mid, hi, leaf, parents);
  }
};

Clock_tree plan(const std::vector<Clock_sink>& sinks, const std::vector<Clock_driver>& drivers, const Clock_limits& limits,
                const std::optional<Clock_source>& source, Clock_plan_cache* cache, Plan_depth depth) {
  if (limits.fanout < 2 || limits.fanout > 30 || !Planner::nonnegative(limits.wire_ff_um) || !Planner::nonnegative(limits.wire_ohm_um)
      || !Planner::nonnegative(limits.skew_bound_ps) || !Planner::nonnegative(limits.radius_um) || !std::isfinite(limits.dbu_per_um) || limits.dbu_per_um <= 0
      || (limits.directional_rc && !std::ranges::all_of(*limits.directional_rc, Planner::nonnegative))
      || (limits.leaf_rc && !std::ranges::all_of(*limits.leaf_rc, Planner::nonnegative))
      || (limits.trunk_rc && !std::ranges::all_of(*limits.trunk_rc, Planner::nonnegative))
      || (limits.source_fork_cap_ff && !Planner::nonnegative(*limits.source_fork_cap_ff)) || limits.source_drive_stages > 2) {
    throw std::invalid_argument("invalid PCRS clock limits");
  }
  for (const auto& d : drivers) {
    if (d.master.empty() || d.input.empty() || d.output.empty() || !Planner::nonnegative(d.input_ff) || !Planner::nonnegative(d.max_load_ff)
        || !Planner::nonnegative(d.area_um2) || !Planner::nonnegative(d.resistance_ohm) || !Planner::nonnegative(d.max_slew_ps)) {
      throw std::invalid_argument("invalid PCRS clock buffer " + d.master);
    }
  }
  if (source
      && (!std::isfinite(source->x_um) || !std::isfinite(source->y_um) || !Planner::nonnegative(source->driver.max_load_ff)
          || !Planner::nonnegative(source->driver.max_slew_ps) || !Planner::nonnegative(source->driver.resistance_ohm))) {
    throw std::invalid_argument("invalid PCRS clock source");
  }
  auto trial = limits;
  trial.leaf_drive_steps = std::min<size_t>(trial.leaf_drive_steps, drivers.size());
  for (;;) {
    try {
      if (std::ranges::any_of(sinks, [](const auto& sink) { return sink.previous_position.has_value(); })) {
        try {
          return Planner(sinks, drivers, trial, cache).run(source, depth, true);
        } catch (const Clock_infeasible&) {
          // The original region may have no legal trunk after the move.
        }
      }
      return Planner(sinks, drivers, trial, cache).run(source, depth);
    } catch (const Clock_infeasible&) {
      if (!trial.leaf_drive_steps) {
        throw;
      }
      --trial.leaf_drive_steps;
    }
  }
}
}  // namespace

double clock_stage_delay_ps(const std::vector<Clock_driver>& drivers, const Clock_limits& limits) {
  return Planner({}, drivers, limits, nullptr).stage_quantum();
}

Clock_tree plan_clock_tree(const std::vector<Clock_sink>& sinks, const std::vector<Clock_driver>& drivers, const Clock_limits& limits,
                           const std::optional<Clock_source>& source, Clock_plan_cache* cache) {
  return plan(sinks, drivers, limits, source, cache, Plan_depth::tree);
}

std::vector<Clock_branch> plan_clock_leaves(const std::vector<Clock_sink>& sinks, const std::vector<Clock_driver>& drivers, const Clock_limits& limits) {
  return plan(sinks, drivers, limits, {}, nullptr, Plan_depth::leaves).branches;
}
std::vector<Clock_branch> plan_gated_leaves(const std::vector<Clock_sink>& sinks, const Clock_driver& gate, Clock_limits limits, size_t source_fanout) {
  if (sinks.empty() || gate.arcs.empty() || gate.input_ff <= 0 || gate.input.empty() || gate.output.empty() || limits.leaf_drive_steps) {
    return {};
  }
  limits.fanout = std::min(limits.fanout, source_fanout);
  if (gate.max_fanout) {
    limits.fanout = std::min(limits.fanout, gate.max_fanout);
  }
  if (limits.fanout < 2) {
    return {};
  }
  std::map<std::tuple<Name, Name, uint64_t, double, double>, std::vector<size_t>> groups;
  for (size_t i = 0; i < sinks.size(); ++i) {
    const auto& s = sinks[i];
    if (s.macro || !s.coupled_group.empty() || s.drive_steps || s.separate_leaf || s.leaf_delay_ps || s.cap_ff <= 0 || !std::isfinite(s.tail_lo_ps())
        || !std::isfinite(s.tail_hi_ps())) {
      return {};
    }
    groups[{s.chunk, s.leaf_class, s.leaf_part, s.tail_lo_ps(), s.tail_hi_ps()}].push_back(i);
  }
  std::vector<Clock_branch> leaves;
  try {
    for (const auto& [key, members] : groups) {
      std::vector<Clock_sink> local;
      local.reserve(members.size());
      for (auto i : members) {
        local.push_back(sinks[i]);
      }
      for (auto& branch : plan_clock_leaves(local, {gate}, limits)) {
        for (auto& child : branch.children) {
          child = members.at(child);
        }
        leaves.push_back(std::move(branch));
      }
    }
  } catch (const Clock_infeasible&) {
    return {};
  } catch (const Clock_drive_unavailable&) {
    return {};
  }
  return leaves;
}

}  // namespace livehd::pcrs
