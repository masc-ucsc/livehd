// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trunk.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <tuple>

namespace livehd::pcrs {
namespace {
constexpr double none = std::numeric_limits<double>::infinity();
constexpr uint32_t nothing = std::numeric_limits<uint32_t>::max();

// How a plan is built: a pin, two plans on one net, or a stage in front of a plan.
struct Part {
  enum class Kind : uint8_t { pin, join, stage } kind = Kind::pin;
  uint32_t a = nothing, b = nothing;  // the pin and its size, both plans, or the plan and the driver
  uint32_t place = 0;                 // of a stage
};
// One way to build everything behind a place. The net that ends there has no driver yet.
struct Plan {
  double cap = 0, wire_ps = 0;  // of that net: its load, and the delay to its farthest input
  double cost = 0;              // the arrivals from here, times the weights, and the area
  double max_slew = none;       // the least limit of its inputs
  uint32_t inputs = 0;
  Part made{};
  uint32_t part = nothing;  // the index of `made`, once the plan is kept
};
struct Arm {
  std::vector<Plan> plans{};
  double weight = 0;  // of the pins behind it
};

class Trunk_planner {
public:
  Trunk_planner(std::span<const Clock_place> w, std::span<const Trunk_pin> p, const Trunk_model& m) : ways(w), pins(p), model(m), half(m.fanout) {
    const auto count = [&](const Clock_driver& driver) {
      for (const auto& arc : driver.arcs) {
        wire_slew = std::max(wire_slew, arc.wire_slew_factor);
      }
    };
    for (const auto& driver : model.drivers) {
      half = driver.max_fanout ? std::min(half, driver.max_fanout) : half;
      count(driver);
    }
    half /= 2;
    count(model.source);
    for (const auto& size : model.source_sizes) {
      count(size.driver);
    }
  }

  std::optional<Trunk> run() {
    std::vector<std::vector<Arm>> arms(ways.size());  // the nets that meet at a place
    for (size_t i = 0; i < ways.size(); ++i) {
      for (const auto leaf : ways[i].leaves) {
        const auto& pin = pins[leaf];
        Arm arm{.weight = pin.weight};
        for (size_t k = 0; k < pin.sizes.size(); ++k) {
          const auto& size = pin.sizes[k];
          arm.plans.push_back({
              .cap = size.cap_ff,
              .cost = pin.weight * size.delay_ps + model.area_price * size.area_um2,
              .max_slew = size.max_slew_ps > 0 ? size.max_slew_ps : none,
              .inputs = 1,
              .made = {Part::Kind::pin, uint32_t(leaf), uint32_t(k)}
          });
        }
        prune(arm);
        keep(arm.plans);
        run_wire(arm, pin.x_um - ways[i].x, pin.y_um - ways[i].y);
        arms[i].push_back(std::move(arm));
      }
      if (arms[i].empty()) {
        return {};
      }
      std::multimap<double, Arm> nets;  // by weight
      for (auto& arm : arms[i]) {
        if (arms[i].size() > 1) {  // a stage takes the load of this one off the others
          offer_stages(arm, i);
        }
        nets.emplace(arm.weight, std::move(arm));
      }
      arms[i].clear();
      while (nets.size() > 1) {  // the two that count least go together first, and can share a stage: so any number of nets fits a driver
        const auto a = nets.extract(nets.begin()), b = nets.extract(nets.begin());
        Arm both = join(a.mapped(), b.mapped());
        if (!nets.empty()) {
          offer_stages(both, i);
        }
        nets.emplace(both.weight, std::move(both));
      }
      Arm here = std::move(nets.begin()->second);
      if (i + 1 == ways.size()) {
        return finish(here, with_stage(here, i));
      }
      offer_stages(here, i);
      const size_t up = ways[i].up;
      run_wire(here, ways[up].x - ways[i].x, ways[up].y - ways[i].y);
      arms[up].push_back(std::move(here));
    }
    return {};
  }

private:
  std::span<const Clock_place> ways;
  std::span<const Trunk_pin> pins;
  const Trunk_model& model;
  size_t half;             // of the inputs that any stage may drive: two nets with no more than this fit one stage
  double wire_slew = 2.2;  // the most that a transition grows with each ps of the wire in front of it
  std::vector<Part> parts;

  void keep(std::vector<Plan>& plans) {
    for (auto& plan : plans) {
      if (plan.part == nothing) {
        plan.part = uint32_t(parts.size());
        parts.push_back(plan.made);
      }
    }
  }

  void run_wire(Arm& arm, double dx, double dy) const {
    const double ohm = std::abs(dx) * model.rc[0] + std::abs(dy) * model.rc[2], ff = std::abs(dx) * model.rc[1] + std::abs(dy) * model.rc[3];
    for (auto& plan : arm.plans) {
      const double ps = 1e-3 * ohm * (ff / 2 + plan.cap);
      plan.cap += ff;
      plan.wire_ps += ps;
      plan.cost += arm.weight * ps;
    }
  }

  // A plan pays unless another one with no more load costs no more, accepts as slow a transition, and leaves room for as many other inputs.
  // What a longer wire may add to the transition counts as cost.
  void prune(Arm& arm) const {
    auto& plans = arm.plans;
    std::ranges::sort(plans, {}, [](const Plan& p) { return std::tuple{p.cap, p.cost, p.wire_ps, p.made.kind, p.made.a, p.made.b, p.part}; });
    const double wire_cost = arm.weight * model.slew_gain * wire_slew;
    const auto covers = [&](const Plan& a, const Plan& b, double more) {
      return a.cost + wire_cost * std::max(0., a.wire_ps - b.wire_ps) <= b.cost + more && a.max_slew >= b.max_slew
             && a.inputs <= std::max<size_t>(b.inputs, half);
    };
    const auto thin_out = [&](double worth) {
      std::vector<Plan> least;  // of the plans so far, those that no other one covers
      size_t kept = 0;
      for (const auto& plan : plans) {
        if (std::ranges::none_of(least, [&](const Plan& p) { return covers(p, plan, worth); })) {
          std::erase_if(least, [&](const Plan& p) { return covers(plan, p, 0); });
          least.push_back(plan);
          plans[kept++] = plan;
        }
      }
      plans.resize(kept);
    };
    double worth = .001 * arm.weight;  // a thousandth of a picosecond, at every place again
    thin_out(worth);
    // Every pin with several sizes can double the plans that pay. Of too many of them only the larger differences count.
    constexpr size_t most = 1000;
    if (plans.size() > most) {
      const auto [low, high] = std::ranges::minmax(plans, {}, &Plan::cost);
      for (const double range = high.cost - low.cost; plans.size() > most && worth < range;) {
        worth = std::max(4 * worth, range / most);
        thin_out(worth);
      }
    }
  }

  Arm join(const Arm& here, const Arm& arm) {
    Arm both{.weight = here.weight + arm.weight};
    both.plans.reserve(here.plans.size() * arm.plans.size());
    for (const auto& a : here.plans) {
      for (const auto& b : arm.plans) {
        if (a.inputs + b.inputs <= model.fanout) {
          both.plans.push_back({
              .cap = a.cap + b.cap,
              .wire_ps = std::max(a.wire_ps, b.wire_ps),
              .cost = a.cost + b.cost,
              .max_slew = std::min(a.max_slew, b.max_slew),
              .inputs = a.inputs + b.inputs,
              .made = {Part::Kind::join, a.part, b.part}
          });
        }
      }
    }
    prune(both);
    keep(both.plans);
    return both;
  }

  double slew_ps(const Arm& arm, double slew) const { return arm.weight * model.slew_gain * (slew - model.reference_slew_ps); }

  // The same net with a stage in front of it, too.
  void offer_stages(Arm& arm, size_t place) {
    const auto stages = with_stage(arm, place);
    arm.plans.insert(arm.plans.end(), stages.begin(), stages.end());
    prune(arm);
    keep(arm.plans);
  }

  // The best plan behind a stage of each driver at the place.
  std::vector<Plan> with_stage(const Arm& arm, size_t place) const {
    std::vector<Plan> stages;
    const double side = model.room ? model.room(ways[place].x, ways[place].y) + 1e-9 : none;
    for (size_t d = 0; d < model.drivers.size(); ++d) {
      const auto& driver = model.drivers[d];
      if (driver.side_um > side) {
        continue;
      }
      Plan best{.cost = none};
      for (const auto& plan : arm.plans) {
        if ((driver.max_load_ff > 0 && plan.cap > driver.max_load_ff) || (driver.max_fanout && plan.inputs > driver.max_fanout)) {
          continue;
        }
        const auto [delay, slew] = clock_drive(driver, plan.cap, plan.wire_ps);
        if (slew > plan.max_slew || (driver.max_slew_ps > 0 && slew > driver.max_slew_ps) || (model.max_slew_ps > 0 && slew > model.max_slew_ps)) {
          continue;
        }
        if (const double cost = plan.cost + arm.weight * delay + slew_ps(arm, slew) + model.area_price * driver.area_um2; cost < best.cost) {
          best = {
              .cap = driver.input_ff,
              .cost = cost,
              .max_slew = driver.input_max_slew_ps > 0 ? driver.input_max_slew_ps : none,
              .inputs = 1,
              .made = {Part::Kind::stage, plan.part, uint32_t(d), uint32_t(place)}
          };
        }
      }
      if (best.cost < none) {
        stages.push_back(best);
      }
    }
    return stages;
  }

  // The plan that is best behind the source, and the best of the cells that can be the source.
  std::optional<Trunk> finish(const Arm& bare, std::vector<Plan> stages) {
    std::optional<uint32_t> best;
    std::optional<size_t> size;
    double least = none;
    const auto offer = [&](const Plan& plan, bool must_fit) {
      const double load = plan.cap + model.source_ff;
      const auto behind = [&](const Clock_driver& source, double price, std::optional<size_t> other) {
        const auto [delay, slew] = clock_drive(source, load, plan.wire_ps);
        const bool fits = (source.max_load_ff <= 0 || load <= source.max_load_ff) && (source.max_slew_ps <= 0 || slew <= source.max_slew_ps)
                          && slew <= plan.max_slew && (!source.max_fanout || plan.inputs <= source.max_fanout);
        if (const double cost = plan.cost + bare.weight * delay + slew_ps(bare, slew) + price; (fits || !must_fit) && cost < least) {
          least = cost;
          best = plan.part;
          size = other;
        }
      };
      behind(model.source, 0, {});
      for (size_t k = 0; k < model.source_sizes.size(); ++k) {
        const auto& other = model.source_sizes[k];
        behind(other.driver, other.price_ps + model.area_price * (other.driver.area_um2 - model.source.area_um2), k);
      }
    };
    keep(stages);
    for (const auto& plan : stages) {
      offer(plan, true);
    }
    for (const auto& plan : bare.plans) {
      if (plan.inputs <= model.source_inputs) {
        offer(plan, true);
      }
    }
    if (!best) {  // the planner repairs a source that is too weak for every one of them
      std::ranges::for_each(stages, [&](const Plan& plan) { offer(plan, false); });
    }
    if (!best) {
      return {};
    }
    auto trunk = build(*best);
    trunk.source_size = size;
    trunk.cost = least;
    return trunk;
  }

  Trunk build(uint32_t root) const {
    Trunk trunk{.sizes = std::vector<size_t>(pins.size())};
    // From the source out, a stage at a time. Reversed, every stage comes after the ones that it drives.
    std::vector<std::pair<uint32_t, size_t>> open;  // what a net is made of, and which stage drives it
    constexpr size_t source = std::numeric_limits<size_t>::max();
    open.emplace_back(root, source);
    while (!open.empty()) {
      const auto [index, driver] = open.back();
      open.pop_back();
      const auto& part = parts[index];
      if (part.kind == Part::Kind::join) {
        open.emplace_back(part.a, driver);
        open.emplace_back(part.b, driver);
      } else if (part.kind == Part::Kind::pin) {
        (driver == source ? trunk.pins : trunk.stages[driver].pins).push_back(part.a);
        trunk.sizes[part.a] = part.b;
      } else {
        const size_t stage = trunk.stages.size();
        (driver == source ? trunk.roots : trunk.stages[driver].stages).push_back(stage);
        trunk.stages.push_back({part.b, part.place});
        open.emplace_back(part.a, stage);
      }
    }
    const size_t last = trunk.stages.size() - 1;
    std::ranges::reverse(trunk.stages);
    for (auto& stage : trunk.stages) {
      std::ranges::sort(stage.pins);
      for (auto& below : stage.stages) {
        below = last - below;
      }
      std::ranges::sort(stage.stages);
    }
    for (auto& below : trunk.roots) {
      below = last - below;
    }
    std::ranges::sort(trunk.pins);
    std::ranges::sort(trunk.roots);
    return trunk;
  }
};
}  // namespace

std::optional<Trunk> plan_trunk(std::span<const Clock_place> ways, std::span<const Trunk_pin> pins, const Trunk_model& model) {
  return ways.empty() ? std::nullopt : Trunk_planner(ways, pins, model).run();
}
}  // namespace livehd::pcrs
