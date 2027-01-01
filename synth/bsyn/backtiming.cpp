// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backtiming.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <set>
#include <stdexcept>

#include "backcontrol.hpp"
#include "color_groups.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "node_util.hpp"
#include "pass/synth/physical_record.hpp"
#include "pass/timing/tree_plan.hpp"
#include "synth/ware/identity.hpp"

namespace livehd::bsyn {
namespace {
double standard_area(const fast::Bound_graph& bound, bool combinational_only = false) {
  const auto& nl = *bound.netlist;
  double area = 0;
  for (uint32_t i = 0; i < nl.cells(); ++i) {
    const auto& type = nl.types().type(nl.type_of(i));
    if (!type.memory && (!combinational_only || !type.sequential) && bound.cell_node[i].is_valid()) {
      area += type.area;
    }
  }
  return area;
}
constexpr float eps = 0.0001f;

// The timer knows less of `next` than of `ref`: pins without a driver, cells without a model, registers without a clock.
bool less_timed(const Score& next, const Score& ref) {
  return next.unresolved > ref.unresolved || next.unsupported > ref.unsupported || next.unclocked > ref.unclocked;
}

// `trade`: a design that meets setup gives slack away for area. It has to keep meeting setup and may otherwise get slower.
// `allowance`: each path may get slower by this much. One with more slack than that stays on time, and without
// Options::band_passing every one that is on time does. The caller prices the total slack.
// `late`: each path that fails may get slower by the critical band of its own budget.
bool protects(const Score& ref, const Score& stretched, const Score& next, const Options& options, std::string* reason = nullptr, float allowance = 0,
              bool trade = false, bool late = false) {
  const bool yields = !options.strict && ref.worst < 0 && next.total > ref.total + eps;
  const auto worst_floor = std::min(trade ? std::min(ref.worst, 0.f) : ref.worst, yields ? options.least_worst : ref.worst) - allowance;
  const auto tns_floor = allowance > 0 ? -std::numeric_limits<float>::infinity() : ref.total;
  // Clocks are ideal here. Any short path misses hold by a few ps, whatever drives it, and is padded once the clock tree is
  // known. The worst hold slack may fall by the critical band of the longest path, so that only a new kind of violation, like
  // one against the skew of a clock, refuses an edit. Measured only when an endpoint needs it.
  std::optional<float> envelope;
  const auto hold_envelope = [&] {
    if (!envelope) {
      float worst = 0;
      for (const auto& [name, e] : ref.endpoints) {
        if (std::isfinite(e.hold)) {
          worst = std::min(worst, e.hold);
        }
      }
      envelope = worst - static_cast<float>(options.critical_band) * std::max(ref.max_arrival, -worst);
    }
    return *envelope;
  };
  // Pin limit excursions guide resizing and buffering. Their effect on
  // timing is priced in the trial. Do not veto a gain on the global sum.
  // Where the timer cuts a combinational loop, and in how many places, depends on the order of the pins and on the cells it is
  // made of. Only a loop more is less timing, and with hundreds of loops their number moves by a few between two netlists.
  const bool opened = next.loops > ref.loops && next.cuts > ref.cuts + ref.cuts / 100;
  if (next.over > ref.over || next.excess > ref.excess || opened || less_timed(next, ref) || next.total + eps < tns_floor || next.worst + eps < worst_floor) {
    if (reason) {
      *reason
          = next.total + eps < tns_floor     ? "TNS"
            : next.worst + eps < worst_floor ? "WNS"
            : next.over > ref.over           ? std::format("nets over the fanout limit {} -> {}", ref.over, next.over)
            : next.excess > ref.excess
                ? std::format("fanout excess {} -> {}", ref.excess, next.excess)
                : std::format("coverage: loops {} -> {}, cuts {} -> {}, unresolved {} -> {}, unsupported {} -> {}, unclocked {} -> {}", ref.loops, next.loops,
                              ref.cuts, next.cuts, ref.unresolved, next.unresolved, ref.unsupported, next.unsupported, ref.unclocked, next.unclocked);
    }
    return false;
  }
  for (const auto& [name, e] : ref.endpoints) {
    const auto found = next.endpoints.find(name), control = stretched.endpoints.find(name);
    if (found == next.endpoints.end() || control == stretched.endpoints.end()) {
      if (reason) {
        *reason = "missing " + name;
        // A renamed endpoint shows up as one missing here and one that the reference does not have.
        for (const auto& [other, unused] : next.endpoints) {
          if (!ref.endpoints.contains(other)) {
            *reason += ", new " + other;
            break;
          }
        }
      }
      return false;
    }
    const auto& n = found->second;
    if (n.arrivals.size() != e.arrivals.size()) {
      if (reason) {
        *reason = "launch groups of " + name;
      }
      return false;
    }
    for (size_t i = 0; i < e.arrivals.size(); ++i) {
      if (std::isfinite(e.arrivals[i]) && std::isfinite(e.required[i]) && !(std::isfinite(n.arrivals[i]) && std::isfinite(n.required[i]))) {
        if (reason) {
          *reason = std::format("no path to {} from group {}, was {:.3f} of {:.3f}", name, i, e.arrivals[i], e.required[i]);
        }
        return false;
      }
    }
    // Ordinary strict timing lets a positive slack fall to zero. When a
    // clock shift relies on some of that slack, only the rest is free.
    if (!options.lent.empty()) {
      if (const auto it = options.lent.find(name); it != options.lent.end()) {
        const auto lost = [](float before, float after, double reserve) {
          return reserve > 0 && std::isfinite(before) && (!std::isfinite(after) || after + eps < std::min<double>(before, reserve));
        };
        if (lost(e.setup, n.setup, it->second.setup_ps) || lost(e.hold, n.hold, it->second.hold_ps)) {
          if (reason) {
            *reason = "clock credit at " + name;
          }
          return false;
        }
      }
    }
    float floor = setup_floor(e, ref, next, options);
    if (allowance > 0) {
      floor = e.setup < 0 || options.band_passing ? std::min(0.f, e.setup - allowance) : 0.f;
    }
    if (!options.strict && e.setup < 0) {
      floor = std::min(floor, control->second.setup);
    }
    if (!options.strict && e.budget_ps > 0 && std::isfinite(e.budget_ps)) {
      floor -= static_cast<float>(options.wire_drift * e.budget_ps);
    }
    if (late && e.setup < 0 && e.budget_ps > 0 && std::isfinite(e.budget_ps)) {
      floor = std::min(floor, e.setup - static_cast<float>(options.critical_band * e.budget_ps));
    }
    if (std::isfinite(e.setup) && (!std::isfinite(n.setup) || n.setup + eps < floor)) {
      if (reason) {
        *reason = std::format("setup {} {:.3f} -> {:.3f} floor {:.3f}", name, e.setup, n.setup, floor);
      }
      return false;
    }
    if (std::isfinite(e.hold) && (!std::isfinite(n.hold) || n.hold + eps < std::min(0.f, e.hold))
        && (options.strict || !std::isfinite(n.hold) || n.hold + eps < hold_envelope())) {
      if (reason) {
        *reason = std::format("hold {} {:.3f} -> {:.3f}", name, e.hold, n.hold);
      }
      return false;
    }
  }
  return true;
}

// First differing field, for the publication-check failure message.
std::string first_difference(const Score& a, const Score& b) {
  if (a.worst != b.worst || a.total != b.total) {
    return std::format("wns {} -> {}, tns {} -> {}", a.worst, b.worst, a.total, b.total);
  }
  if (a.area != b.area || a.buffer_area != b.buffer_area || a.buffer_count != b.buffer_count || a.trees != b.trees) {
    return std::format("area {} -> {}, buffer area {} -> {}, buffers {} -> {}, trees {} -> {}", a.area, b.area, a.buffer_area, b.buffer_area, a.buffer_count,
                       b.buffer_count, a.trees, b.trees);
  }
  if (a.electrical != b.electrical || a.wire_cap_ff != b.wire_cap_ff) {
    return std::format("electrical {} -> {}, wire cap {} -> {}", a.electrical, b.electrical, a.wire_cap_ff, b.wire_cap_ff);
  }
  if (a.over != b.over || a.excess != b.excess || a.violations != b.violations || a.cuts != b.cuts || a.unresolved != b.unresolved
      || a.unsupported != b.unsupported || a.unclocked != b.unclocked) {
    return std::format("counts over {}/{} excess {}/{} violations {}/{} cuts {}/{} unresolved {}/{} unsupported {}/{} unclocked {}/{}", a.over, b.over,
                       a.excess, b.excess, a.violations, b.violations, a.cuts, b.cuts, a.unresolved, b.unresolved, a.unsupported, b.unsupported, a.unclocked,
                       b.unclocked);
  }
  if (a.endpoints.size() != b.endpoints.size()) {
    return std::format("{} -> {} endpoints", a.endpoints.size(), b.endpoints.size());
  }
  for (const auto& [name, e] : a.endpoints) {
    auto it = b.endpoints.find(name);
    if (it == b.endpoints.end()) {
      return std::format("endpoint {} missing", name);
    }
    if (!(e == it->second)) {
      return std::format("endpoint {} setup {} -> {}, hold {} -> {}, budget {} -> {}", name, e.setup, it->second.setup, e.hold, it->second.hold, e.budget_ps,
                         it->second.budget_ps);
    }
  }
  if (a.loads.size() != b.loads.size()) {
    return std::format("{} -> {} loads", a.loads.size(), b.loads.size());
  }
  const auto values = [](const Score& score) {
    std::vector<float> out;
    out.reserve(score.loads.size());
    for (const auto& [name, load] : score.loads) {
      out.push_back(load);
    }
    std::ranges::sort(out);
    return out;
  };
  const auto va = values(a), vb = values(b);
  for (size_t i = 0; i < va.size(); ++i) {
    if (va[i] != vb[i]) {
      return std::format("load #{} of {} sorted {} -> {}", i, va.size(), va[i], vb[i]);
    }
  }
  return {};
}

// Compare the published seed with the measured cover. Driver names may differ
// across copies, so compare loads by value. Everything else must match exactly.
bool same_cover(const Score& timed, const Score& published) { return first_difference(timed, published).empty(); }
}  // namespace

float setup_floor(const Endpoint& endpoint, const Score& ref, const Score& next, const Options& options) {
  // Freeze both WNS and the launch/capture relation on the reference.
  // No positive, finite budget means no additional slack to trade.
  const float held = std::min(endpoint.setup, 0.f);
  if (!options.strict && options.critical_band > 0 && (held < 0 || options.band_passing) && endpoint.budget_ps > 0 && std::isfinite(endpoint.budget_ps)
      && next.worst > ref.worst + eps && next.total > ref.total + eps) {
    const float edge = ref.worst + static_cast<float>(options.critical_band * endpoint.budget_ps);
    return std::min(held, edge);
  }
  if (!options.strict && held < 0 && next.total > ref.total + eps && next.worst + eps >= options.least_worst) {
    return held - options.yield;
  }
  return held;
}

bool improves_cover(const Score& base, const Score& incumbent, const Score& next, const Options& options) {
  if (options.strict || options.mode == Mode::cells || !(options.critical_band > 0) || !std::isfinite(next.worst) || !std::isfinite(next.total)
      || (options.max_area > 0 && next.area > options.max_area)) {
    return false;
  }
  const auto improves = [&](const Score& ref) {
    return next.worst > ref.worst + eps && next.total > ref.total + eps && next.priced_area() < ref.priced_area() - 1e-6 && next.violations <= ref.violations
           && protects(ref, ref, next, options, nullptr, 0, false, true);
  };
  return improves(base) && (&base == &incumbent || improves(incumbent));
}

bool better(const Score& a, const Score& b) { return std::tuple{a.worst, a.total, -a.area} > std::tuple{b.worst, b.total, -b.area}; }

float Score::limiting_budget() const {
  float budget = 0;
  if (worst < 0 && std::isfinite(worst)) {
    for (const auto& [name, check] : endpoints) {
      if (check.setup == worst && std::isfinite(check.budget_ps)) {
        budget = std::max(budget, check.budget_ps);
      }
    }
  }
  return budget;
}

// Compare already timed designs. A local arc saving is not a saving on the
// critical path. Ratios also keep the decision independent of Liberty units.
bool prefer_cover(const Score& a, const Score& b, double period, const Options& options) {
  if ((a.worst >= 0) != (b.worst >= 0)) {
    return a.worst >= 0;
  }
  const auto exponent = options.delay_exponent;
  // Slack past the constraint buys nothing. Once both covers close timing, area decides.
  if (exponent == 0 || (std::isfinite(exponent) && a.worst >= 0)) {
    return a.priced_area() != b.priced_area() ? a.priced_area() < b.priced_area() : better(a, b);
  }
  // A split target still has a price for one ps. Use the incumbent's
  // limiting check so changing the worst endpoint cannot change the price.
  if (period == 0) {
    period = b.limiting_budget();
  }
  const double da = period - a.worst, db = period - b.worst;
  if (options.strict || !std::isfinite(exponent) || !(period > 0 && da > 0 && db > 0 && a.area > 0 && b.area > 0)) {
    return better(a, b);
  }
  // In automatic mode retain timing priority outside the existing band.
  if (exponent < 0 && (options.match_window_percent <= 0 || std::abs(da - db) > options.critical_band * std::min(da, db))) {
    return better(a, b);
  }
  const double cost = std::log(a.priced_area() / b.priced_area()) + (exponent < 0 ? 2. : exponent) * std::log(da / db);
  return std::abs(cost) < 1e-10 ? better(a, b) : cost < 0;
}

bool growth_pays(float worst, double area, float next_worst, double next_area, double period, const Options& options) {
  const auto exponent = options.delay_exponent;
  if (worst < 0 || options.strict || !std::isfinite(exponent) || !(period > 0) || !std::isfinite(period) || !(area > 0)) {
    return true;
  }
  const double before = period - worst, after = period - next_worst;
  if (!(before > 0 && after > 0)) {
    return true;
  }
  return std::log(next_area / area) + (exponent < 0 ? 2. : exponent) * std::log(after / before) < 0;
}

double trade_cost(float worst, float total, double area, const Options& options) {
  const double delay = options.trade_period - worst - total / static_cast<double>(std::max<size_t>(1, options.trade_failing));
  const auto exponent = options.delay_exponent;
  return std::log(std::max(1e-12, area)) + (exponent < 0 ? 2. : exponent) * std::log(std::max({1e-6, options.trade_floor, delay}));
}

bool trade_pays(float worst, float total, double area, float next_worst, float next_total, double next_area, const Options& options) {
  const float least = worst < 0 ? std::min(worst, options.least_worst) : 0.f;
  if (!options.cell_trade || options.trade_period <= 0 || !std::isfinite(next_worst) || !std::isfinite(next_total) || next_worst + eps < least
      || next_total + eps < total) {
    return false;
  }
  return trade_cost(next_worst, next_total, next_area, options) < trade_cost(worst, total, area, options) - 1e-9;
}

bool accept(const Score& seed, const Score& current, const Score& next, const Score& seed_stretched, const Score& current_stretched, const Options& options,
            std::string* reason) {
  const bool trade = options.mode == Mode::cells && next.violations <= current.violations
                     && trade_pays(current.worst, current.total, current.area, next.worst, next.total, next.area, options);
  if (options.mode == Mode::cells && !trade
      && (next.max_arrival > current.max_arrival || next.worst < current.worst || next.total < current.total || next.area > current.area + 1e-6
          || next.violations > current.violations)) {
    if (reason) {
      *reason = next.violations > current.violations     ? std::format("limit violations {} -> {}", current.violations, next.violations)
                : next.max_arrival > current.max_arrival ? std::format("latest arrival {:.4f} -> {:.4f}", current.max_arrival, next.max_arrival)
                                                         : "no gain";
    }
    return false;
  }
  if (!std::isfinite(next.worst) || !std::isfinite(next.total) || (options.max_area > 0 && next.area > options.max_area)) {
    return false;
  }
  if (!protects(seed, seed_stretched, next, options, reason, 0, trade)
      || ((&seed != &current || &seed_stretched != &current_stretched) && !protects(current, current_stretched, next, options, reason, 0, trade))) {
    return false;
  }
  if (trade) {
    return true;
  }
  if (next.priced_area() > seed.priced_area() + 1e-6 && next.worst <= seed.worst + eps) {
    return false;
  }
  if (next.worst > current.worst + eps) {
    return true;
  }
  return next.priced_area() < current.priced_area() - 1e-6 || (next.priced_area() <= current.priced_area() + 1e-6 && next.total > current.total + eps);
}

void Timer::index_gates() {
  const auto& types = timing.bound().netlist->types();
  gate.assign(types.types(), fast::no_index);
  for (uint32_t g = 0; g < cells.size(); ++g) {
    auto t = types.find(cells.gate(g).name);
    if (t != fast::no_index) {
      gate[t] = g;
    }
  }
}

Timer::Timer(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& lib, const Options& limits, Stats& counts)
    : in(inputs), cells(lib), options(limits), stats(counts), timing(top, inputs, &fanout) {
  ++stats.calls;
  index_gates();
  double smallest = std::numeric_limits<double>::infinity();
  for (uint32_t g = 0; g < cells.size(); ++g) {
    if (cells.cells().is_identity(g)) {
      smallest = std::min<double>(smallest, cells.gate(g).area);
    }
  }
  repair_buffer_area = std::isfinite(smallest) ? smallest : 0;
  if (options.placement) {
    if (options.calls < 3) {
      throw std::invalid_argument("placed backward synthesis needs at least three timer calls");
    }
    geometry.emplace(*options.placement);
    ++stats.calls;
    timing.evaluate([&](const auto& bound, auto& wires) { stats.anchors = geometry->apply(bound, wires, false); });
  }
  // The winning cover may be larger than the original. Its nominal binding
  // is only a starting point. Verify the actual publication at the scale
  // used in the competition, including the original virtual-buffer budget.
  if (limits.covers) {
    const auto& covers = *limits.covers;
    reference = covers.base.area;
    reference_buffer_area = covers.base.buffer_area;
    const bool same = fixed_spacing() || spread(standard_area(timing.bound()) + (in.virtual_data_limits ? timing.engine().virtual_buffer_area() : 0)) == 1;
    initial = same && !geometry ? capture() : measure(top);
    const auto& timed = covers.winner ? *covers.winner : covers.base;
    if (!same_cover(timed, initial)) {
      throw std::runtime_error("published backward seed differs from the timed cover: " + first_difference(timed, initial));
    }
    return;
  }
  initial = capture();
  reference = initial.area;
  reference_buffer_area = initial.buffer_area;
}

bool Timer::fixed_spacing() const {
  // Final cell choices must pass at the wire scale used by the published STA.
  // Do not credit a smaller design with hypothetical shorter wires here.
  // Color lengths already follow the area of each color.
  return options.mode == Mode::cells || reference <= 0 || in.wire.color;
}

double Timer::spread(double area) const {
  if (fixed_spacing()) {
    return 1;
  }
  const double ratio = area / reference;
  return std::abs(ratio - 1) <= options.respace ? 1 : ratio;
}

void Timer::space(fast::Wire_model& wires) const {
  const auto [load, delay] = spacing();
  if (scale == 1) {
    return;
  }
  for (auto& c : wires.net_cap_ff) {
    c *= load;
  }
  for (auto& r : wires.sink_res_kohm) {
    r *= load;
  }
  for (auto& d : wires.sink_delay_ps) {
    d *= delay;
  }
  for (auto& d : wires.sink_slew_ps) {
    d *= delay;
  }
}

Score Timer::respace(double factor, Loads loads) {
  ++stats.calls;
  scale = factor;
  timing.evaluate([&](const fast::Bound_graph&, fast::Wire_model& wires) { space(wires); });
  return capture(loads);
}

namespace {
// Any other cell of the design is logic. Such a cell is only checked where it gates a clock in place of a clock gate cell.
bool has_state(const fast::Bound_graph& bound, uint32_t cell) {
  const auto& type = bound.netlist->types().type(bound.netlist->type_of(cell));
  return type.sequential || type.latch || type.memory || type.clock_gate;
}
bool gates_clock(const fast::Bound_graph& bound, uint32_t cell) { return bound.cell_node[cell].is_valid() && !has_state(bound, cell); }
}  // namespace

void Timer::each_endpoint(const std::function<void(uint32_t, const std::string&)>& visit) const {
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  std::map<uint32_t, std::string_view> ports;
  for (const auto& p : nl.ports()) {
    ports.emplace(p.cell, p.name);
  }
  const auto& engine = const_cast<fast::Synth_timing&>(timing).engine();
  const auto pins = engine.endpoint_pins();
  // The default name of unnamed state is its type and node id (`latch_31624`), and that id moves when a cover adds or
  // drops other nodes. Its rank among such names on the same path does not: use that, so covers compare like with like.
  std::map<std::string, std::map<std::pair<uint64_t, uint32_t>, std::string*>> minted;  // path and type -> by id
  std::map<uint32_t, std::string> renamed;
  for (const auto pin : pins) {
    const auto c = nl.cell_of(pin);
    if (!b.cell_node[c].is_valid() || renamed.contains(c)) {
      continue;
    }
    const std::string_view name = b.name(c);
    const auto digits = name.find_last_not_of("0123456789") + 1;
    const auto start = name.find_last_of("./") + 1;
    if (digits == name.size() || digits <= start + 1 || name[digits - 1] != '_') {
      continue;
    }
    const auto type = name.substr(start, digits - 1 - start);
    uint64_t id = 0;
    const bool state = type == Ntype::get_name(Ntype_op::Flop) || type == Ntype::get_name(Ntype_op::Latch) || type == Ntype::get_name(Ntype_op::Fflop)
                       || type == Ntype::get_name(Ntype_op::Memory);
    if (state && std::from_chars(name.data() + digits, name.data() + name.size(), id).ec == std::errc{}) {
      minted[std::string(name.substr(0, digits - 1))].emplace(std::pair{id, c}, &renamed[c]);
    }
  }
  for (const auto& [base, members] : minted) {
    size_t rank = 0;
    for (const auto& [id, name] : members) {
      *name = std::format("{}#{}", base, rank++);
    }
  }
  // Extraction can renumber transparent region wrappers. Compare the logical register only when
  // it identifies one physical cell. Repeated leaves keep their full paths and all endpoint guards.
  if (std::ranges::any_of(pins, [&](auto pin) {
        const auto c = nl.cell_of(pin);
        return b.cell_node[c].is_valid() && b.name(c).contains(graph_util::transparent_instance_prefix);
      })) {
    std::map<std::string, uint32_t> owners;
    for (const auto pin : pins) {
      const auto c = nl.cell_of(pin);
      if (!b.cell_node[c].is_valid()) {
        continue;
      }
      const auto at = renamed.find(c);
      const auto name = at == renamed.end() ? std::string_view(b.name(c)) : std::string_view(at->second);
      auto [owner, fresh] = owners.try_emplace(graph_util::logical_hier_name(name), c);
      if (!fresh && owner->second != c) {
        owner->second = fast::no_index;
      }
    }
    for (const auto& [name, c] : owners) {
      if (c != fast::no_index && b.name(c).contains(graph_util::transparent_instance_prefix)) {
        renamed[c] = name;
      }
    }
  }
  const auto name_of = [&](uint32_t c) {
    const auto at = renamed.find(c);
    return at != renamed.end() ? at->second : b.cell_node[c].is_valid() ? std::string(b.name(c)) : std::format("port:{}", ports.at(c));
  };
  // Such a gate is cells of a region, and every mapping numbers those again. What it clocks stays: the first of those
  // names is the name of the gate, for each of its inputs and for the gates in a row with it.
  std::map<uint32_t, std::string> gates;
  const auto first_clocked = [&](const auto& self, uint32_t c) -> std::string {
    if (!gates_clock(b, c)) {
      return name_of(c);
    }
    const auto [at, fresh] = gates.try_emplace(c);
    if (!fresh) {
      return at->second;
    }
    std::string first;
    for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
      const auto pin = nl.pin(c, local), net = nl.net_of(pin);
      if (net == fast::no_index || nl.driver_of(net) != pin) {
        continue;
      }
      for (const auto sink : nl.sinks_of(net)) {
        if (!engine.clock_network(sink)) {
          continue;
        }
        if (auto name = self(self, nl.cell_of(sink)); !name.empty() && (first.empty() || name < first)) {
          first = std::move(name);
        }
      }
    }
    return at->second = std::move(first);
  };
  for (const auto pin : pins) {
    const auto c = nl.cell_of(pin);
    if (gates_clock(b, c)) {
      if (const auto name = first_clocked(first_clocked, c); !name.empty()) {
        visit(pin, name + ":gate");
        continue;
      }
    }
    visit(pin, b.cell_node[c].is_valid() ? std::format("{}:{}", name_of(c), nl.pin_type(pin).name) : name_of(c));
  }
}

Score Timer::capture(Loads loads) {
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  auto& e = timing.engine();
  const auto& rep = e.report();
  if (!rep.hold_computed) {
    throw std::runtime_error("backward timing requires hold analysis");
  }
  Score s{};
  if (options.mode == Mode::cells) {
    for (auto pin : e.endpoint_pins()) {
      for (size_t corner = 0; corner < e.corners(); ++corner) {
        for (unsigned edge = 0; edge < 2; ++edge) {
          s.max_arrival = std::max(s.max_arrival, e.arrival(pin, corner, edge));
        }
      }
    }
  }
  s.worst = e.wns();
  s.total = e.tns();
  s.area = standard_area(b);
  if (in.virtual_data_limits) {
    s.trees = e.virtual_tree_nets();
    s.buffer_count = e.virtual_buffer_count();
    s.buffer_area = e.virtual_buffer_area();
    s.area += s.buffer_area;
  }
  s.cuts = nl.loop_pins().size();
  s.loops = nl.loops();
  s.unresolved = b.unresolved_sinks + b.multiple_driver_sinks + b.undriven_sinks;
  s.unsupported = timing.unsupported().size() + rep.unsupported.size() + nl.untimed_cells();
  // A trial may introduce a master that was absent from the verified seed.
  if (options.clock_balance || options.clock_priority || in.predict_gate_insertion || in.clock_plan) {
    s.unsupported += !nl.model_conflict().empty();
  }
  s.unclocked = rep.unclocked_endpoints + rep.unclocked_flops;
  s.violations = rep.slew_violations + rep.capacitance_violations + rep.fanout_violations;
  s.electrical = rep.electrical_excess;
  if (const auto& over = e.electrical_pins(); !over.empty()) {
    std::set<uint32_t> nets;
    for (const auto& pin : over) {
      const auto net = nl.net_of(pin.pin);
      const auto driver = net == fast::no_index ? fast::no_index : nl.driver_of(net);
      if (driver != fast::no_index && b.cell_node[nl.cell_of(driver)].is_valid()) {
        nets.insert(net);
      }
    }
    s.repair_area = static_cast<double>(nets.size()) * repair_buffer_area;
  }
  each_endpoint([&](uint32_t pin, const std::string& name) {
    Endpoint next{e.endpoint_setup_slack(pin), e.hold_slack(pin), {}, {}};
    if (options.critical_band > 0 && !options.strict && (next.setup < 0 || options.band_passing)) {
      next.budget_ps = e.setup_budget_ps(pin);
    }
    next.arrivals.reserve(2 * e.groups());
    next.required.reserve(2 * e.groups());
    for (size_t group = 0; group < e.groups(); ++group) {
      for (unsigned t = 0; t < 2; ++t) {
        next.arrivals.push_back(e.arrival(pin, 0, t, group));
        next.required.push_back(e.required(pin, 0, t, group));
      }
    }
    const auto [at, fresh] = s.endpoints.try_emplace(name, next);
    if (fresh) {
      return;
    }
    if (!gates_clock(b, nl.cell_of(pin))) {
      throw std::runtime_error("ambiguous backward timing endpoint " + name);
    }
    // The checks in front of the same registers count as one, the tightest.
    auto& worst = at->second;
    if (next.setup < worst.setup) {
      worst.setup = next.setup;
      worst.budget_ps = next.budget_ps;
    }
    worst.hold = std::min(worst.hold, next.hold);
    const auto timed = [](const Endpoint& p, size_t i) { return std::isfinite(p.arrivals[i]) && std::isfinite(p.required[i]); };
    for (size_t i = 0; i < next.arrivals.size(); ++i) {
      if (timed(next, i) && (!timed(worst, i) || next.required[i] - next.arrivals[i] < worst.required[i] - worst.arrivals[i])) {
        worst.arrivals[i] = next.arrivals[i];
        worst.required[i] = next.required[i];
      }
    }
  });
  const auto limits = tmap::fanout_limits(b, options.max_fanout);
  std::vector<bool> primary_clock;
  const auto roles = tmap::fanout_roles(b, fanout, cells, gate, &primary_clock);
  for (uint32_t n = 0; n < nl.nets(); ++n) {
    const auto d = nl.driver_of(n);
    if (d == fast::no_index) {
      continue;
    }
    const auto src = fanout.sources.find(d);
    const bool primary = src != fanout.sources.end() && src->second.primary;
    const bool clock = roles[n] & attrs::signal_clock;
    const bool reset = roles[n] & attrs::signal_reset;
    if (in.virtual_data_limits && !clock && e.timed_as_tree(n)) {
      continue;
    }
    if (primary && !clock && !in.virtual_data_limits && (options.fanout.virtual_inputs || !in.virtual_input_buffer.empty())) {
      continue;
    }
    const auto clock_cap = primary_clock[n] ? options.fanout.clock_max : options.fanout.icg_fanout;
    const auto cap = clock ? clock_cap : reset && options.fanout.reset_max ? options.fanout.reset_max : limits[n];
    auto count = nl.sinks_of(n).size();
    if (auto memory = fanout.memory_clocks.find(d); memory != fanout.memory_clocks.end()) {
      count += memory->second.size();
    }
    if (cap >= 2 && count > cap) {
      ++s.over;
      s.excess += count - cap;
    }
  }
  if (loads == Loads::record) {
    record_loads(s);
  }
  return s;
}

namespace {
Timer::Drivers::value_type driver_name(const fast::Bound_graph& bound, uint32_t net) {
  const auto& nl = *bound.netlist;
  const auto pin = nl.driver_of(net);
  return {std::string(bound.name(nl.cell_of(pin))), std::string(nl.pin_type(pin).name)};
}
}  // namespace

Timer::Drivers Timer::broken_drivers() const {
  Drivers result;
  for (const auto net : new_fanout_violations({})) {
    result.insert(driver_name(timing.bound(), net));
  }
  return result;
}

std::vector<uint32_t> Timer::new_fanout_violations(const Drivers& before, hhds::Graph* candidate) const {
  const auto check = [&](const fast::Bound_graph& bound, const fast::Fanout_binding& binding) {
    auto audit = tmap::check_design_fanout(bound, binding, in, cells, options.max_fanout, options.fanout);
    if (!before.empty()) {
      std::erase_if(audit.broken, [&](uint32_t net) { return before.contains(driver_name(bound, net)); });
    }
    return std::move(audit.broken);
  };
  if (!candidate) {
    return check(timing.bound(), fanout);
  }
  // Prefix trials need connectivity only. Leave the timer bound to the full batch.
  fast::Fanout_binding binding;
  const auto bound = fast::bind_hier(*candidate, timing.bound().netlist->types(), nullptr, &binding);
  return check(bound, binding);
}

std::vector<uint32_t> Timer::net_limits(std::vector<uint8_t>* clocks) const {
  const auto& b = timing.bound();
  auto limits = tmap::fanout_limits(b, options.max_fanout);
  const auto roles = tmap::fanout_roles(b, fanout, cells, gate);
  if (clocks) {
    clocks->assign(limits.size(), 0);
  }
  const bool virtual_inputs = !in.virtual_data_limits && (options.fanout.virtual_inputs || !in.virtual_input_buffer.empty());
  for (uint32_t net = 0; net < limits.size() && net < roles.size(); ++net) {
    const bool clock = (roles[net] & attrs::signal_clock) != 0;
    if (clocks) {
      (*clocks)[net] = clock;
    }
    if (clock) {
      continue;
    }
    // A primary input whose tree is deferred has no physical root cap in this trial, just as in capture().
    if (virtual_inputs) {
      const auto src = fanout.sources.find(b.netlist->driver_of(net));
      if (src != fanout.sources.end() && src->second.primary) {
        limits[net] = 0;
        continue;
      }
    }
    if ((roles[net] & attrs::signal_reset) && options.fanout.reset_max) {
      limits[net] = options.fanout.reset_max;
    }
  }
  return limits;
}

absl::flat_hash_map<uint32_t, Timer::Crossing> Timer::crossings() const {
  absl::flat_hash_map<uint32_t, Crossing> out;
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  if (!options.fanout.color_edges || in.virtual_data_limits) {
    return out;
  }
  const auto roles = tmap::fanout_roles(b, fanout, cells, gate);
  for (uint32_t net = 0; net < nl.nets(); ++net) {
    const auto driver = nl.driver_of(net);
    if (driver == fast::no_index || (roles[net] & attrs::signal_clock)) {
      continue;
    }
    const auto src = fanout.sources.find(driver);
    if (src != fanout.sources.end() && src->second.primary) {
      continue;
    }
    const bool always = !options.fanout.direct_data || (roles[net] & attrs::signal_reset);
    if (!always && (options.fanout.planned_crossings || !tmap::fixed_driver(b, fanout, gate, driver, options.fanout.register_ladders))) {
      continue;
    }
    if (const auto from = gate[nl.type_of(nl.cell_of(driver))]; from != fast::no_index && cells.cells().is_identity(from)) {
      continue;  // a buffer may distribute to any color
    }
    // Readers that break no rule now, each on an input bit of its own, may stay.
    const bool held = always || tmap::needs_tree_isolation(b, fanout, cells, gate, driver, net, options.fanout.register_ladders);
    out.emplace(net, Crossing{held ? std::max<size_t>(1, tmap::color_fanout(b, fanout, net).remote) : 1, always});
  }
  return out;
}

void Timer::record_loads(Score& s) {
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  auto& e = timing.engine();
  // Sum the first corner of the actual wire model, including the
  // spacing adjustment on unchanged nets. Exclude cell pin loads.
  const auto& caps = e.wire().net_cap_ff;
  s.wire_cap_ff = 0;
  for (size_t n = 0; n < caps.size(); n += e.corners()) {
    s.wire_cap_ff += caps[n];
  }
  std::map<uint32_t, std::string_view> ports;
  for (const auto& p : nl.ports()) {
    ports.emplace(p.cell, p.name);
  }
  s.loads.reserve(nl.nets());
  for (uint32_t n = 0; n < nl.nets(); ++n) {
    const auto d = nl.driver_of(n);
    if (d == fast::no_index) {
      continue;
    }
    const auto c = nl.cell_of(d);
    auto key = b.cell_node[c].is_valid() ? std::format("{}:{}", b.name(c), nl.pin_type(d).name) : std::format("port:{}", ports.at(c));
    if (const auto [it, fresh] = s.loads.try_emplace(std::move(key), e.net_load_ff(n, 0)); !fresh) {
      throw std::runtime_error("ambiguous backward driver " + it->first);
    }
  }
}

std::optional<Timer::Rank> Timer::split_rank(uint32_t cell, std::span<const uint32_t> moved, double area) {
  const auto& nl = *timing.bound().netlist;
  auto& engine = timing.engine();
  if (in.clock_plan || geometry || nl.types().corners() != 1 || moved.empty()) {
    return {};
  }
  auto type = nl.type_of(cell);
  const auto& master = cells.cells().type(gate.at(type));
  auto output = nl.pin(cell, master.output);
  std::map<uint32_t, std::vector<uint32_t>> changed;
  const auto remember = [&](uint32_t driver) -> auto& {
    auto [at, added] = changed.try_emplace(driver);
    if (added) {
      auto sinks = nl.sinks_of(nl.net_of(driver));
      at->second.assign(sinks.begin(), sinks.end());
    }
    return at->second;
  };
  auto& left = remember(output);
  for (auto p : moved) {
    if (std::erase(left, p) != 1) {
      return {};
    }
  }
  if (left.empty()) {
    return {};
  }
  // set_net cannot replan a tree. Splitting only removes loads from the old output,
  // but two or more inputs of the clone can add loads to the same driver.
  if (engine.timed_as_tree(nl.net_of(output))) {
    return {};
  }
  const auto& trees = engine.wire().net_virtual;
  for (const auto& name : master.inputs) {
    const auto pin = nl.pin(cell, name);
    const auto net = pin == fast::no_index ? fast::no_index : nl.net_of(pin);
    if (net == fast::no_index || nl.driver_of(net) == fast::no_index || engine.timed_as_tree(net)) {
      return {};
    }
    auto& pins = remember(nl.driver_of(net));
    if (net < trees.size() && trees[net].buffer_type != fast::no_index && pins.size() >= trees[net].fanout) {
      return {};
    }
    // append_cell places the clone's pins immediately after the existing pins.
    pins.push_back(nl.pins() + nl.local_of(pin));
  }
  auto undo = engine.mark();
  // Without trees the count below is part of the timer budget. A priced pool is bounded on its own.
  stats.calls += !options.price_copies;
  ++stats.journaled;
  try {
    const auto clone = engine.add_cell(type);
    const auto connect = [&](uint32_t driver, std::span<const uint32_t> pins) {
      std::vector<float> zero(pins.size());
      engine.set_net(driver, pins, std::array{0.f}, zero, zero);
    };
    for (const auto& [driver, pins] : changed) {
      connect(driver, pins);
    }
    auto copy = nl.pin(clone, master.output);
    connect(copy, moved);
    changed[copy].assign(moved.begin(), moved.end());
    if (in.wire.active()) {
      std::vector<uint32_t> contexts;
      if (in.wire.color) {
        contexts = timing.bound().cell_context;
        contexts.resize(nl.cells());
        contexts[clone] = contexts[cell];
      }
      auto places = timing.bound().cell_place;
      if (!places.empty()) {
        places.resize(nl.cells());
        places[clone] = places[cell];
      }
      const auto wires = fast::star_wire(nl, in.wire, contexts, places);
      const double factor = spread(area);
      for (const auto& [driver, pins] : changed) {
        auto n = nl.net_of(driver);
        std::vector<float> resistance;
        for (auto p : pins) {
          resistance.push_back(static_cast<float>(wires.sink_res_kohm[p] * factor));
        }
        const std::vector<float> none(pins.size());
        engine.set_net_wire(n, std::array{static_cast<float>(wires.net_cap_ff[n] * factor)}, pins, none, none, resistance);
      }
    }
    Rank result{engine.wns(), engine.tns()};
    engine.rollback(undo);
    return result;
  } catch (const std::domain_error&) {
    engine.rollback(undo);
    ++stats.fallback;
    return {};
  }
}

Score Timer::measure(hhds::Graph& top, double scale_area, Loads loads) {
  ++stats.calls;
  fanout = {};
  const auto adjust = [&](const fast::Bound_graph& b, fast::Wire_model& wires) {
    if (geometry) {
      geometry->apply(b, wires, scale_area > 0);
      return;
    }
    space(wires);
  };
  // Only area-dependent spacing needs an area pass before timing and a possible buffer correction.
  const bool fixed = geometry || fixed_spacing();
  timing.rebind(
      top, in,
      [&](const fast::Bound_graph& b, fast::Wire_model& wires) {
        scale = fixed ? 1 : spread(scale_area > 0 ? scale_area : standard_area(b) + reference_buffer_area);
        adjust(b, wires);
      },
      &fanout, reload_models);
  if (reload_models) {
    index_gates();
    reload_models = false;
  }
  // One correction for a different buffer budget. Evaluate from fresh
  // unscaled wires both times.
  if (in.virtual_data_limits && !fixed && scale_area <= 0) {
    const auto actual = spread(standard_area(timing.bound()) + timing.engine().virtual_buffer_area());
    if (actual != scale) {
      ++stats.calls;
      scale = actual;
      timing.evaluate(adjust);
    }
  }
  return capture(loads);
}

void Timer::fit(const fast::Bound_graph& b, fast::Wire_model& wires) {
  if (geometry) {
    geometry->apply(b, wires, false);
  } else {
    space(wires);
  }
}

fast::Clock_reaches Timer::clock_reach() {
  return timing.clock_reach([&](const fast::Bound_graph& b, fast::Wire_model& wires) { fit(b, wires); });
}

Score Timer::keep_trees(hhds::Graph& top) {
  if (!timing.tree_plan()) {
    timing.keep_trees();
  }
  timing.store_trees(top, fanout);
  return measure(top);
}

std::optional<Score> Timer::order_trees(hhds::Graph& top, const std::function<bool(const Score&)>& good) {
  if (!timing.tree_plan()) {
    return {};
  }
  // Rebinding the winning batch has just measured these loads. Reuse
  // its slack unless placement geometry can change the wire adjustment.
  const auto reordered = geometry ? std::nullopt : timing.engine().reorder_evaluated_trees();
  if (reordered == false) {
    return {};
  }
  const auto before = *timing.tree_plan();
  const auto adjust = [&](const fast::Bound_graph& b, fast::Wire_model& wires) { fit(b, wires); };
  if (reordered) {
    timing.keep_trees();
  } else {
    timing.order_trees(adjust);
  }
  if (!good(capture(Loads::defer))) {
    timing.use_trees(before);
    timing.evaluate(adjust);
    return {};
  }
  auto next = keep_trees(top);
  if (good(next)) {
    return next;
  }
  // The graph could not keep what made the difference.
  timing.use_trees(before);
  keep_trees(top);
  return {};
}

Cover_search::Cover_search(std::unique_ptr<Library> base, std::string name, fast::Report_inputs in, std::shared_ptr<const tmap::Match_library> lib,
                           Options options)
    : baseline(std::move(base))
    , top(std::move(name))
    , inputs(std::move(in))
    , cells(std::move(lib))
    , limits(std::move(options))
    , timer(*baseline->find_io(top)->get_graph(), inputs, *cells, limits, stats) {}

std::shared_ptr<synth::Cone_plan> Cover_search::critical_cones(const synth::Cone_plan& available, bool cleanup) {
  if (bound || !std::isfinite(initial().worst) || initial().worst >= 0) {
    return {};
  }
  return failing_cones(*baseline, initial().worst, available, cleanup, {}, limits.match_window_percent);
}

std::set<std::pair<std::string, int>> Cover_search::arithmetic_colors(const synth::Cone_plan& paths, const synth::Backsynth_seeds& seeds) {
  std::set<std::pair<std::string, int>> colors;
  for (const auto& [name, choice] : paths.regions) {
    const auto at = seeds.places.find(name);
    if (!choice.prefix || at == seeds.places.end()) {
      continue;
    }
    const auto& place = at->second;
    colors.emplace(place.definition, place.color);
    if (paths.rest) {
      for (const auto& group : paths.rest->groups) {
        if (group.definition == place.definition && std::ranges::contains(group.colors, place.color)) {
          for (const int color : group.colors) {
            colors.emplace(place.definition, color);
          }
        }
      }
    }
  }
  return colors;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::arithmetic_paths(const synth::Cone_plan& available) {
  if (!winner || !bound || !(winner->worst < 0) || !can_try(Wires::nominal, 1)) {
    return {};
  }
  timer.measure(*bound->find_io(top)->get_graph(), 0, Timer::Loads::defer);
  return failing_cones(*bound, winner->worst, available, false, {}, limits.match_window_percent);
}

std::shared_ptr<const synth::Cone_plan> Cover_search::follow_up(const synth::Cone_plan& available, const synth::Cone_plan& applied) {
  if (!winner || !bound || !std::isfinite(winner->worst) || winner->worst >= 0 || !can_try(Wires::scaled, 1)
      || std::ranges::any_of(applied.regions, [](const auto& r) { return r.second.split_late; })) {
    return {};
  }
  timer.measure(*bound->find_io(top)->get_graph());  // an area control may have timed the baseline last
  auto plan = failing_cones(*bound, winner->worst, available, false, applied, limits.match_window_percent);
  if (plan) {
    plan->regions.insert(applied.regions.begin(), applied.regions.end());
  }
  return plan;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::refresh(const synth::Cone_plan& available, const synth::Cone_plan& applied,
                                                              const synth::Backsynth_seeds& mapped, double fraction, bool worst_only) {
  if (!winner || !bound || !std::isfinite(winner->worst) || winner->worst >= 0 || !can_try(Wires::scaled, 1)) {
    return {};
  }
  timer.measure(*bound->find_io(top)->get_graph());  // an area control may have timed the baseline last
  const auto plan = failing_cones(*bound, winner->worst, available, false, {}, worst_only ? 0.5 : limits.match_window_percent);
  const auto timed = plan ? clocked(*plan, available, fraction) : nullptr;
  if (!timed) {
    return {};
  }
  auto next = std::make_shared<synth::Cone_plan>(*timed);
  // A region mapped again keeps the form it chose: only its arrivals and required times moved.
  for (auto& [name, choice] : next->regions) {
    const auto seed = mapped.regions.find(name);
    if (applied.regions.contains(name) && seed != mapped.regions.end() && seed->second) {
      choice.form = seed->second->form;
    }
  }
  // A region that no longer limits the design keeps the request it was mapped for, and so its cells.
  next->regions.insert(applied.regions.begin(), applied.regions.end());
  return next->regions == applied.regions ? nullptr : next;
}

std::shared_ptr<synth::Cone_plan> Cover_search::failing_cones(Library& library, float worst, const synth::Cone_plan& available, bool cleanup,
                                                              const synth::Cone_plan& applied, double window_percent) {
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->cache_directory = available.cache_directory;
  plan->rest = available.rest;
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  const auto& engine = timer.timing.engine();
  bool attributed = false;
  // Use each endpoint's own launch/capture relation. A half-cycle violation
  // must not disappear behind a longer path with positive slack. Include all
  // tied endpoints and charge a shared definition only once.
  auto window = engine.setup_window(window_percent);
  const auto pins = window ? std::move(window->pins) : engine.endpoint_pins();
  for (const auto pin : pins) {
    const auto slack = engine.endpoint_setup_slack(pin);
    if (!std::isfinite(slack) || slack >= 0) {
      continue;
    }
    if (!window && !cleanup && slack > worst + limits.critical_band * engine.setup_budget_ps(pin) + eps) {
      continue;
    }
    if (!engine.endpoint_path_covers_worst(pin)) {
      continue;
    }
    for (const auto& point : engine.worst_path(pin)) {
      if (!nl.is_driver(point.pin) || engine.clock_network(point.pin)) {
        continue;
      }
      const auto c = nl.cell_of(point.pin);
      if (c == fast::no_index || binding.cell_node[c].is_invalid() || nl.types().type(nl.type_of(c)).sequential) {
        continue;
      }
      const auto at = available.regions.find(binding.cell_node[c].get_graph()->get_name());
      if (at == available.regions.end()) {
        continue;
      }
      const auto& choice = at->second;
      if (const auto done = applied.regions.find(at->first);
          done != applied.regions.end()
          && std::tie(done->second.prefix, done->second.reverse, done->second.clean) == std::tie(choice.prefix, choice.reverse, choice.clean)) {
        continue;
      }
      attributed |= slack <= worst + eps;
      if (cleanup) {
        plan->regions.try_emplace(at->first, synth::Cone_choice{.clean = true});
      } else if (choice.clean || choice.prefix || choice.reverse) {
        plan->regions.insert(*at);
      }
    }
  }
  if (!attributed) {
    return nullptr;
  }
  add_arrivals(library, *plan);
  return plan;
}

// Each region is mapped alone. Tell the failing ones when their inputs arrive: otherwise a late signal from another
// color enters as deep as the logic was written.
void Cover_search::add_arrivals(Library& library, synth::Cone_plan& plan, const std::map<std::string, const void*, std::less<>>& together) {
  const float unit = cells->reference_delay_ps();
  if (!cells->timed() || !(unit > 0)) {
    return;
  }
  struct Region {
    synth::Cone_choice* choice;
    const void* joined = nullptr;
    std::multimap<std::string, std::pair<std::string, std::string>, std::less<>> pins;  // cell -> its pin, the input bit
    std::multimap<std::string, std::pair<std::string, std::string>, std::less<>> outs;  // cell -> its pin, the output bit
  };
  std::map<hhds::Gid, Region> regions;
  for (const auto gid : library.all_gids()) {
    const auto graph = library.get_graph(gid);
    const auto at = graph ? plan.regions.find(graph->get_name()) : plan.regions.end();
    if (at == plan.regions.end()) {
      continue;
    }
    auto& region = regions[gid];
    region.choice = &at->second;
    if (const auto joined = together.find(at->first); joined != together.end()) {
      region.joined = joined->second;
    }
    for (auto& port : synth::region_ports(*graph)) {
      auto& side = port.output ? region.outs : region.pins;
      side.emplace(std::move(port.cell), std::pair{std::move(port.pin), std::move(port.name)});
    }
  }
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  const auto& engine = timer.timing.engine();
  const auto keep_late = [&](synth::Cone_choice& choice, const std::string& bit, uint32_t pin) {
    const auto arrival = std::max(engine.arrival(pin, 0, 0), engine.arrival(pin, 0, 1));
    if (std::isfinite(arrival) && arrival >= unit) {
      auto& units = choice.late[bit];  // the latest occurrence
      units = std::max(units, static_cast<uint32_t>(arrival / unit));
    }
  };
  const auto keep_due = [&](synth::Cone_choice& choice, const std::string& bit, float deadline) {
    const auto units = static_cast<int32_t>(std::clamp<double>(double{deadline} / unit, INT32_MIN, INT32_MAX));
    const auto [due, fresh] = choice.due.try_emplace(bit, units);
    due->second = fresh ? units : std::min(due->second, units);  // the tightest occurrence
  };
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto& node = binding.cell_node[c];
    const auto at = node.is_invalid() ? regions.end() : regions.find(node.get_definition_index().gid);
    if (at == regions.end()) {
      continue;
    }
    const auto [first, last] = at->second.pins.equal_range(node.get_name());
    for (auto it = first; it != last; ++it) {
      for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
        const auto pin = nl.pin(c, local);
        if (nl.pin_type(pin).name != it->second.first) {
          continue;
        }
        keep_late(*at->second.choice, it->second.second, pin);
      }
    }
    // What the design leaves each output. Another region on the path may ask for the same spare time, so each takes half.
    const auto [begin, end] = at->second.outs.equal_range(node.get_name());
    for (auto it = begin; it != end; ++it) {
      for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
        const auto pin = nl.pin(c, local);
        if (!nl.is_driver(pin) || (!it->second.first.empty() && nl.pin_type(pin).name != it->second.first)) {
          continue;
        }
        // The latest arrival and the worst slack can belong to different launch edges. Keep each setup requirement
        // with its own arrival before taking the tightest deadline across the paths through this pin.
        std::vector<uint32_t> readers;
        bool own = false;
        if (at->second.joined) {
          for (const auto sink : nl.sinks_of(nl.net_of(pin))) {
            const auto& reader = binding.cell_node[nl.cell_of(sink)];
            const auto region = reader.is_invalid() ? regions.end() : regions.find(reader.get_definition_index().gid);
            if (region != regions.end() && region->second.joined == at->second.joined) {
              own = true;
            } else {
              readers.push_back(sink);
            }
          }
        }
        float deadline = std::numeric_limits<float>::infinity();
        for (size_t group = 0; group < engine.groups(); ++group) {
          for (unsigned t = 0; t < 2; ++t) {
            const auto arrival = engine.arrival(pin, 0, t, group);
            auto required = engine.required(pin, 0, t, group);
            if (own) {
              required = std::numeric_limits<float>::infinity();
              for (const auto sink : readers) {
                const auto slack = engine.required(sink, 0, t, group) - engine.arrival(sink, 0, t, group);
                if (std::isfinite(slack)) {
                  required = std::min(required, arrival + slack);
                }
              }
            }
            if (std::isfinite(arrival) && std::isfinite(required)) {
              deadline = std::min(deadline, required - 0.5F * std::max(0.F, required - arrival));
            }
          }
        }
        if (std::isfinite(deadline)) {
          keep_due(*at->second.choice, it->second.second, deadline);
        }
      }
    }
  }
  // The pins of a memory are no ports of the region around it. The words it reads are there at the clock edge. What its
  // inputs leave belongs to that region alone.
  for (const auto& bit : binding.memory_pins) {
    const auto at = bit.input ? regions.find(bit.memory.get_definition_index().gid) : regions.end();
    const auto port = at == regions.end() ? std::string{} : synth::memory_port(bit.memory, bit.port, true);
    if (port.empty()) {
      continue;
    }
    const auto pin = nl.pin(bit.cell, 0);
    float deadline = std::numeric_limits<float>::infinity();
    for (size_t group = 0; group < engine.groups(); ++group) {
      for (unsigned t = 0; t < 2; ++t) {
        if (const auto required = engine.required(pin, 0, t, group); std::isfinite(engine.arrival(pin, 0, t, group)) && std::isfinite(required)) {
          deadline = std::min(deadline, required);
        }
      }
    }
    if (std::isfinite(deadline)) {
      keep_due(*at->second.choice, std::format("{}[{}]", port, bit.bit), deadline);
    }
  }
  // The mapper gives every register the whole period. Name the ones that read their input before it ends, as on the other
  // edge of the clock. What the design leaves them belongs to the region alone too.
  const auto period = longest_period();
  for (const auto pin : engine.endpoint_pins()) {
    const auto c = nl.cell_of(pin);
    if (c == fast::no_index || !nl.types().type(nl.type_of(c)).sequential) {
      continue;
    }
    const auto& node = binding.cell_node[c];
    const auto at = node.is_invalid() ? regions.end() : regions.find(node.get_definition_index().gid);
    if (at == regions.end()) {
      continue;
    }
    if (const auto budget = engine.setup_budget_ps(pin); !(budget > 0 && budget + unit < period)) {
      continue;
    }
    float deadline = std::numeric_limits<float>::infinity();
    for (size_t group = 0; group < engine.groups(); ++group) {
      for (unsigned t = 0; t < 2; ++t) {
        if (const auto required = engine.required(pin, 0, t, group); std::isfinite(engine.arrival(pin, 0, t, group)) && std::isfinite(required)) {
          deadline = std::min(deadline, required);
        }
      }
    }
    if (std::isfinite(deadline)) {
      keep_due(*at->second.choice, "=" + std::string(node.get_name()), deadline);
    }
  }
}

Cover_search::Cone_trials Cover_search::cone_trials(const synth::Cone_plan& available, bool balanced, bool widen_late) {
  Cone_trials trials;
  trials.critical = critical_cones(available, false);
  if (!trials.critical || trials.critical->regions.empty()) {
    return trials;
  }
  for (const auto& [name, c] : trials.critical->regions) {
    trials.prefix += c.prefix;
    trials.reverse += c.reverse;
    trials.clean += c.clean;
  }
  // A losing combination need not mean every region should change.
  // Restore the baseline outside late receivers. In those receivers
  // preserve the original operators and try the late input last.
  if (balanced && limits.match_window_percent > 0) {
    auto late = std::make_shared<synth::Cone_plan>();
    late->cache_directory = available.cache_directory;
    late->rest = available.rest;
    for (const auto& [name, c] : trials.critical->regions) {
      if (!c.late.empty()) {
        late->regions.emplace(name, synth::Cone_choice{.late = c.late, .split_late = true});
      }
    }
    if (!late->regions.empty()) {
      // Only the last retry can widen an implicit window. Collect its inputs
      // now, while the timer still describes the original mapping.
      if (widen_late && limits.match_window_percent < 20) {
        if (auto wider = failing_cones(*baseline, initial().worst, available, false, {}, 20)) {
          for (auto& [name, c] : wider->regions) {
            if (!c.late.empty()) {
              late->regions.try_emplace(name, synth::Cone_choice{.late = std::move(c.late), .split_late = true});
            }
          }
        }
      }
      trials.late = std::move(late);
    }
  }
  if (balanced && (trials.clean || (trials.reverse && trials.prefix))) {
    // In mixed control logic, try cleanup on failing paths with the
    // original arithmetic networks before abandoning the search.
    auto cleanup = critical_cones(available, true);
    if (cleanup && (cleanup->regions.size() != trials.clean || trials.critical->regions.size() != trials.clean)) {
      trials.alternate = std::move(cleanup);
      trials.alternate_name = "cones_clean";
      // A path crossing both control and operators may be limited by the
      // surrounding logic. Try simplifying it before paying for wider trees.
      trials.cleanup_first = trials.clean && (trials.prefix || trials.reverse);
    }
  }
  return trials;
}

float Cover_search::longest_period() {
  float period = 0;
  for (const auto port : timer.timing.engine().constraints().port_period_ps) {
    if (std::isfinite(port)) {
      period = std::max(period, port);
    }
  }
  for (const auto& clock : timer.timing.engine().constraints().clocks) {
    if (std::isfinite(clock.period_ps)) {
      period = std::max(period, clock.period_ps);
    }
  }
  return period;
}

float Timer::shortest_period() {
  float period = std::numeric_limits<float>::infinity();
  for (const auto port : timing.engine().constraints().port_period_ps) {
    if (port > 0) {
      period = std::min(period, port);
    }
  }
  for (const auto& clock : timing.engine().constraints().clocks) {
    if (clock.period_ps > 0) {
      period = std::min(period, clock.period_ps);
    }
  }
  return period;
}

namespace {
// Rounded to `bits` binary digits, so that a small edit elsewhere leaves a request, and the cached mapping behind it, alone.
double rounded(double value, int bits) {
  int scale = 0;
  const auto digits = std::frexp(value, &scale);
  return std::ldexp(std::round(std::ldexp(digits, bits)), scale - bits);
}
}  // namespace

std::map<std::string, uint32_t, std::less<>> Cover_search::copies() const {
  struct Definition {
    uint64_t cell;  // the first one seen stands for all of them
    std::string_view name;
    uint32_t count = 0;
  };
  std::map<hhds::Gid, Definition> definitions;
  for (const auto& node : timer.timing.bound().cell_node) {
    if (node.is_invalid()) {
      continue;
    }
    const auto [gid, cell] = node.get_definition_index();
    auto at = definitions.find(gid);
    if (at == definitions.end()) {
      at = definitions.emplace(gid, Definition{static_cast<uint64_t>(cell), node.get_graph()->get_name()}).first;
    }
    at->second.count += at->second.cell == static_cast<uint64_t>(cell);
  }
  std::map<std::string, uint32_t, std::less<>> counts;
  for (const auto& [gid, definition] : definitions) {
    counts.emplace(definition.name, definition.count);
  }
  return counts;
}

float Cover_search::price_of_a_ps(float period, int bits, uint32_t copies) const {
  // One ps of a design of area A and delay D is worth 2A/D under area x delay^2. Every copy of a region pays for its area.
  const auto& score = leading();
  return static_cast<float>(rounded(2 * score.area / (period - score.worst) / std::max(1U, copies), bits));
}

namespace {
uint32_t count_of(const std::map<std::string, uint32_t, std::less<>>& copies, std::string_view region) {
  const auto at = copies.find(region);
  return at == copies.end() ? 1 : at->second;
}
}  // namespace

std::shared_ptr<const synth::Cone_plan> Cover_search::clocked(const synth::Cone_plan& plan, const synth::Cone_plan& available, double fraction) {
  const auto period = longest_period();
  const auto target = static_cast<float>(fraction * period);
  // A required time says as much about a region that starts at the clock edge as arrivals do about a later one.
  const auto timed = [](const synth::Cone_choice& c) { return !c.late.empty() || !c.due.empty(); };
  if (!(target > 0) || std::ranges::none_of(plan.regions, [&](const auto& r) { return timed(r.second); })) {
    return {};
  }
  const auto counts = copies();
  auto next = std::make_shared<synth::Cone_plan>(plan);
  for (auto& [name, choice] : next->regions) {
    const auto open = available.regions.find(name);
    if (!timed(choice) || open == available.regions.end()) {
      continue;
    }
    for (auto& [bit, units] : choice.due) {
      units = static_cast<int32_t>(units * fraction);
    }
    choice = {.prefix = open->second.prefix,
              .reverse = open->second.reverse,
              .late = std::move(choice.late),
              .target = target,
              .due = std::move(choice.due),
              .price = price_of_a_ps(period, 8, count_of(counts, name))};
  }
  return next;
}

void Cover_search::work_towards(fast::Clock_periods periods) {
  const auto calls = stats.calls;
  inputs.setup_periods = std::move(periods);
  timer.initial = timer.measure(*baseline->find_io(top)->get_graph());
  retired.reset();
  if (winner) {
    const bool traded = winner->traded;
    winner = timer.measure(*bound->find_io(top)->get_graph());
    winner->traded = traded;
  }
  stats.calls = calls;
}

void Cover_search::restore(std::optional<Score> previous, std::unique_ptr<Library> netlist) {
  winner = std::move(previous);
  if (winner && netlist && !inputs.setup_periods.empty()) {
    const auto calls = stats.calls;
    const bool traded = winner->traded;
    winner = timer.measure(*netlist->find_io(top)->get_graph());
    winner->traded = traded;
    stats.calls = calls;
  }
  retired.reset();
  bound = std::move(netlist);
}

fast::Clock_reaches Cover_search::clock_reach() {
  const auto calls = stats.calls;
  timer.measure(*(winner ? bound : baseline)->find_io(top)->get_graph(), 0, Timer::Loads::defer);
  stats.calls = calls;
  return timer.clock_reach();
}

double Cover_search::path_share(double share) const {
  const double window = limits.match_window_percent / 100;
  return window > 0 && !timer.timing.aimed() ? std::max(share, 1 - window) : share;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::whole_design(const synth::Backsynth_seeds& mapped) {
  const auto period = longest_period();
  if (bound || !(period > 0) || !(initial().area > 0)) {
    return {};
  }
  auto measured = std::make_shared<synth::Cone_plan>();
  const auto counts = copies();
  for (const auto& [name, seed] : mapped.regions) {
    if (seed) {  // coarser prices: every region depends on the whole design
      measured->regions.emplace(name, synth::Cone_choice{.target = period, .price = price_of_a_ps(period, 5, count_of(counts, name)), .form = seed->form});
    }
  }
  add_arrivals(*baseline, *measured);
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->rest = std::move(measured);
  plan->register_file = mapped.available.register_file;
  return plan;
}

std::map<std::string, Cover_search::Region_share, std::less<>> Cover_search::region_shares(const synth::Backsynth_seeds& mapped, const Library& library) {
  std::map<hhds::Gid, std::string> names;
  for (const auto gid : library.all_gids()) {
    if (const auto graph = library.get_graph(gid); graph && mapped.regions.contains(std::string(graph->get_name()))) {
      names.emplace(gid, graph->get_name());
    }
  }
  std::map<std::string, Region_share, std::less<>> shares;
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  auto& engine = timer.timing.engine();
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto& node = binding.cell_node[c];
    const auto at = node.is_invalid() ? names.end() : names.find(node.get_definition_index().gid);
    if (at == names.end()) {
      continue;
    }
    auto& share = shares[at->second];
    const auto& type = nl.types().type(nl.type_of(c));
    if (!type.memory) {
      share.area += type.area;
    }
    for (uint32_t local = 0; local < type.pin_count; ++local) {
      const auto pin = nl.pin(c, local);
      if (!nl.is_driver(pin)) {
        continue;
      }
      for (size_t group = 0; group < engine.groups(); ++group) {
        for (unsigned edge = 0; edge < 2; ++edge) {
          if (const auto slack = engine.required(pin, 0, edge, group) - engine.arrival(pin, 0, edge, group); std::isfinite(slack)) {
            share.slack = std::min(share.slack, slack);
          }
        }
      }
    }
  }
  return shares;
}

std::vector<std::vector<std::string>> Cover_search::join_spare(const synth::Backsynth_seeds& mapped, const synth::Cone_plan* rest, size_t limit,
                                                               const std::optional<Cone_record::Joined>& last) {
  if (limit == 0) {
    return {};
  }
  const auto shares = region_shares(mapped, *baseline);
  const float window = static_cast<float>(limits.match_window_percent / 100);
  const float period = longest_period(), slowest = std::max(period, period - initial().worst);
  const bool met = initial().worst >= 0;
  // Whether every path through a color is at least this many timing windows shorter than the slowest one. In a design that
  // meets its clock no path is too slow for that: the group is asked for the times that the design measures.
  const auto spare = [&](const std::string& name, const synth::Backsynth_seeds::Place& place, float windows) {
    const auto share = shares.find(name);
    return (met || share == shares.end() || share->second.slack >= period - (1 - windows * window) * slowest)
           && (!rest || std::ranges::none_of(rest->groups, [&](const auto& group) {
                return !group.spare && group.definition == place.definition && std::ranges::contains(group.colors, place.color);
              }));
  };
  std::vector<std::vector<std::string>> groups;
  std::set<std::string_view> done;
  if (last) {
    // A group whose logic is the same stays until its paths get well into the window: the edit of another color moves them a little.
    // A cached region can still belong to a group that exceeds the current join limit.
    const auto reusable = [&](const auto& members) {
      size_t left = limit;
      for (const auto& name : members) {
        const auto place = mapped.places.find(name);
        const auto seed = mapped.regions.find(name);
        if (place == mapped.places.end() || seed == mapped.regions.end() || !seed->second || last->changed.contains(name)
            || place->second.definition != mapped.places.at(members.front()).definition || !spare(name, place->second, .5F)) {
          return false;
        }
        const auto size = seed->second->subject_size();
        if (size > left) {
          return false;
        }
        left -= size;
      }
      return !members.empty();
    };
    for (const auto& members : last->spare) {
      if (reusable(members)) {
        groups.push_back(members);
        done.insert(members.begin(), members.end());
      }
    }
  }
  struct Definition {
    std::vector<std::string> names;
    std::vector<size_t> sizes;
    std::map<synth::Source_pin, Color_net> nets;
  };
  std::map<std::string_view, Definition> definitions;
  for (const auto& [name, place] : mapped.places) {
    const auto seed = mapped.regions.find(name);
    if (done.contains(name) || seed == mapped.regions.end() || !seed->second || !spare(name, place, 1)) {
      continue;
    }
    auto& definition = definitions[place.definition];
    const auto color = static_cast<uint32_t>(definition.names.size());
    definition.names.push_back(name);
    definition.sizes.push_back(seed->second->subject_size());
    for (const auto* pins : {&place.reads, &place.writes}) {
      for (const auto& [pin, bits] : *pins) {
        auto& net = definition.nets[pin];
        net.bits = std::max(net.bits, bits);
        if (net.colors.empty() || net.colors.back() != color) {
          net.colors.push_back(color);
        }
      }
    }
  }
  for (const auto& [of, definition] : definitions) {
    std::vector<Color_net> nets;
    for (const auto& [pin, net] : definition.nets) {
      nets.push_back(net);
    }
    for (const auto& group : group_colors(definition.sizes, nets, limit)) {
      auto& members = groups.emplace_back();
      for (const auto color : group) {
        members.push_back(definition.names[color]);
      }
    }
  }
  return groups;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::spare_time(const synth::Backsynth_seeds& mapped, double share, size_t limit,
                                                                 const std::optional<Cone_record::Joined>& last) {
  if (bound || !cells->timed()) {
    return {};
  }
  const auto* before = mapped.available.rest.get();
  auto groups = join_spare(mapped, before, limit, last);
  std::set<std::string_view> grouped;
  for (const auto& members : groups) {
    grouped.insert(members.begin(), members.end());
  }
  if (before) {
    // What an earlier mapping joined to save area gets the times that are left for it now.
    for (const auto& [name, place] : mapped.places) {
      if (!grouped.contains(name) && std::ranges::any_of(before->groups, [&](const auto& group) {
            return group.spare && group.definition == place.definition && std::ranges::contains(group.colors, place.color);
          })) {
        groups.push_back({name});
        grouped.insert(name);
      }
    }
  }
  auto rest = before ? std::make_shared<synth::Cone_plan>(*before) : std::make_shared<synth::Cone_plan>();
  struct Region {
    std::multimap<std::string, std::pair<std::string, std::string>, std::less<>> outs;  // cell -> the output pin and the port it drives
    std::map<std::string, float, std::less<>> slack;                                    // named as in Cone_choice::spare
    std::string name;
  };
  std::map<hhds::Gid, Region> regions;
  for (const auto gid : baseline->all_gids()) {
    const auto graph = baseline->get_graph(gid);
    const auto at = graph ? mapped.regions.find(std::string(graph->get_name())) : mapped.regions.end();
    if (at == mapped.regions.end() || !at->second) {
      continue;
    }
    if (const auto place = mapped.places.find(at->first); place != mapped.places.end() && !rest->find(at->first)) {
      const auto joins = [&](const auto& g) { return g.definition == place->second.definition && std::ranges::contains(g.colors, place->second.color); };
      if (std::ranges::any_of(rest->groups, joins)) {
        continue;  // on the slowest paths
      }
    }
    if (grouped.contains(at->first)) {
      continue;
    }
    auto& choice = rest->regions[at->first];
    choice.form = at->second->form;
    choice.spare.clear();
    if (at->second->tight) {
      auto& region = regions[gid];
      region.name = at->first;
      for (auto& port : synth::region_ports(*graph)) {
        if (port.output) {
          region.outs.emplace(std::move(port.cell), std::pair{std::move(port.pin), std::move(port.name)});
        }
      }
    }
  }
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  auto& engine = timer.timing.engine();
  const auto region_of = [&](uint32_t cell) {
    const auto& node = binding.cell_node[cell];
    return node.is_invalid() ? regions.end() : regions.find(node.get_definition_index().gid);
  };
  const auto lower = [](Region& region, std::string name, float slack) {  // a definition can occur several times
    if (std::isfinite(slack)) {
      const auto at = region.slack.try_emplace(std::move(name), slack).first;
      at->second = std::min(at->second, slack);
    }
  };
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto at = region_of(c);
    if (at == regions.end()) {
      continue;
    }
    const auto [begin, end] = at->second.outs.equal_range(binding.cell_node[c].get_name());
    for (auto it = begin; it != end; ++it) {
      const auto& [name, port] = it->second;
      for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
        const auto pin = nl.pin(c, local);
        if (!nl.is_driver(pin) || (!name.empty() && nl.pin_type(pin).name != name)) {
          continue;
        }
        for (size_t group = 0; group < engine.groups(); ++group) {
          for (unsigned edge = 0; edge < 2; ++edge) {
            lower(at->second, port, engine.required(pin, 0, edge, group) - engine.arrival(pin, 0, edge, group));
          }
        }
      }
    }
  }
  for (const auto pin : engine.endpoint_pins()) {
    if (const auto c = nl.cell_of(pin); c != fast::no_index) {
      if (const auto at = region_of(c); at != regions.end()) {
        lower(at->second, "=" + std::string(binding.cell_node[c].get_name()), engine.endpoint_setup_slack(pin));
      }
    }
  }
  for (const auto& bit : binding.memory_pins) {
    const auto at = bit.input ? regions.find(bit.memory.get_definition_index().gid) : regions.end();
    if (auto port = at == regions.end() ? std::string{} : synth::memory_port(bit.memory, bit.port, true); !port.empty()) {
      lower(at->second, std::format("{}[{}]", port, bit.bit), engine.endpoint_setup_slack(nl.pin(bit.cell, 0)));
    }
  }
  bool any = false;
  for (const auto& [gid, region] : regions) {
    auto& spare = rest->regions.at(region.name).spare;
    for (const auto& [name, slack] : region.slack) {
      if (slack > 0) {
        spare.emplace(name, static_cast<float>(rounded(share * slack, 5)));
        any = true;
      }
    }
  }
  if (!groups.empty()) {
    join(mapped, groups, 1, true, *rest);
    any = true;
  }
  if (!any) {
    return {};
  }
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->rest = std::move(rest);
  plan->register_file = mapped.available.register_file;
  return plan;
}

std::vector<Cover_search::Crossing> Cover_search::critical_crossings(const synth::Backsynth_seeds& mapped) {
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  const auto& engine = timer.timing.engine();
  std::vector<const std::string*> names;
  std::map<hhds::Gid, uint32_t> definitions;
  for (const auto& [name, place] : mapped.places) {
    const auto seed = mapped.regions.find(name);
    const auto io = seed != mapped.regions.end() && seed->second ? baseline->find_io(name) : nullptr;
    if (io && io->get_graph()) {
      definitions.emplace(io->get_graph()->get_gid(), static_cast<uint32_t>(names.size()));
      names.push_back(&name);
    }
  }
  // The region whose logic a cell is. No path goes through a register.
  std::vector<uint32_t> region(nl.cells(), fast::no_index);
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    const auto& node = binding.cell_node[c];
    if (!node.is_invalid() && !nl.types().type(nl.type_of(c)).sequential) {
      if (const auto at = definitions.find(node.get_definition_index().gid); at != definitions.end()) {
        region[c] = at->second;
      }
    }
  }
  // What drives a pin, behind the buffers between the regions.
  const auto source = [&](uint32_t pin) {
    constexpr unsigned kBuffers = 32;
    for (unsigned level = 0; level < kBuffers; ++level) {
      const auto net = nl.net_of(pin), driver = net == fast::no_index ? fast::no_index : nl.driver_of(net);
      const auto c = driver == fast::no_index ? fast::no_index : nl.cell_of(driver);
      if (c == fast::no_index || region[c] != fast::no_index) {
        return c == fast::no_index ? c : region[c];
      }
      const auto& type = nl.types().type(nl.type_of(c));
      if (type.sequential || type.pin_count != 2) {
        break;
      }
      pin = nl.pin(c, nl.pin(c, 0) == driver ? 1 : 0);
    }
    return fast::no_index;
  };
  // What misses the clock by the least slack, or by up to one timing window less.
  const float window = static_cast<float>(limits.match_window_percent / 100), period = longest_period();
  const float limit = window > 0 ? std::min(0.F, period - (1 - window) * (period - initial().worst)) : 0;
  std::map<std::pair<uint32_t, uint32_t>, float> slacks;
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    if (region[c] == fast::no_index) {
      continue;
    }
    for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
      const auto pin = nl.pin(c, local);
      if (nl.is_driver(pin) || engine.clock_network(pin)) {
        continue;
      }
      const auto slack = engine.slack(pin);
      if (!(slack < limit)) {
        continue;
      }
      if (const auto from = source(pin); from != fast::no_index && from != region[c]) {
        const auto [at, fresh] = slacks.try_emplace({from, region[c]}, slack);
        at->second = fresh ? slack : std::min(at->second, slack);
      }
    }
  }
  std::vector<Crossing> crossings;
  for (const auto& [regions, slack] : slacks) {
    crossings.push_back({slack, names[regions.first], names[regions.second]});
  }
  std::ranges::stable_sort(crossings, {}, &Crossing::slack);
  return crossings;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::join_critical(const synth::Backsynth_seeds& mapped, double fraction, size_t limit,
                                                                    const std::optional<Cone_record::Joined>& last) {
  if (bound || !(longest_period() > 0) || !(initial().area > 0) || !(initial().worst < 0)) {
    return {};
  }
  const auto crossings = critical_crossings(mapped);
  struct Group {
    std::vector<std::string> members;
    size_t size;
  };
  std::map<std::string, std::shared_ptr<Group>, std::less<>> group_of;
  const auto group = [&](const std::string& name) -> std::shared_ptr<Group>& {
    auto& at = group_of[name];
    if (!at) {
      at = std::make_shared<Group>(std::vector{name}, mapped.regions.at(name)->subject_size());
    }
    return at;
  };
  const auto join = [&](const std::string& one, const std::string& other) {
    auto a = group(one), b = group(other);
    if (a == b || a->size + b->size > limit || mapped.places.at(one).definition != mapped.places.at(other).definition) {
      return;
    }
    a->size += b->size;
    a->members.insert(a->members.end(), b->members.begin(), b->members.end());
    for (const auto& name : b->members) {
      group_of[name] = a;
    }
  };
  // What the last run joined stays joined while a slow path crosses between its regions. A group is made again from the
  // crossings of its regions when the logic of one of them changed. Elsewhere only a region with new logic joins others.
  std::set<std::string_view> open;
  if (last) {
    open.insert(last->changed.begin(), last->changed.end());
    std::set<std::string_view> slow;
    for (const auto& crossing : crossings) {
      slow.insert({*crossing.from, *crossing.to});
    }
    const auto same = [&](const std::string& name) {
      const auto seed = mapped.regions.find(name);
      return seed != mapped.regions.end() && seed->second && mapped.places.contains(name) && !last->changed.contains(name);
    };
    for (const auto& members : last->groups) {
      if (!std::ranges::all_of(members, same)) {
        open.insert(members.begin(), members.end());
      } else if (std::ranges::any_of(members, [&](const auto& name) { return slow.contains(name); })) {
        for (const auto& name : members) {
          join(members.front(), name);
        }
      }
    }
  }
  for (const auto& crossing : crossings) {
    if (!last || open.contains(*crossing.from) || open.contains(*crossing.to)) {
      join(*crossing.from, *crossing.to);
    }
  }
  std::erase_if(group_of, [](const auto& g) { return g.second->members.size() < 2; });
  std::vector<std::vector<std::string>> groups;
  std::set<const Group*> done;
  for (const auto& [first, joined] : group_of) {
    if (done.insert(joined.get()).second) {
      groups.push_back(joined->members);
    }
  }
  // The other regions keep what they were mapped for, and so their cells.
  auto rest = std::make_shared<synth::Cone_plan>(mapped.available.rest ? *mapped.available.rest : synth::Cone_plan{});
  this->join(mapped, groups, fraction, false, *rest);
  const auto others = join_spare(mapped, rest.get(), limit, last);
  this->join(mapped, others, 1, true, *rest);
  if (groups.empty() && others.empty()) {
    return {};
  }
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->rest = std::move(rest);
  plan->register_file = mapped.available.register_file;
  return plan;
}

void Cover_search::join(const synth::Backsynth_seeds& mapped, const std::vector<std::vector<std::string>>& groups, double fraction, bool spare,
                        synth::Cone_plan& rest) {
  const auto period = longest_period();
  synth::Cone_plan measured;
  std::map<std::string, const void*, std::less<>> together;
  for (const auto& members : groups) {
    for (const auto& name : members) {
      measured.regions[name];
      together.emplace(name, &members);
    }
  }
  add_arrivals(*baseline, measured, together);
  const auto counts = copies();
  using Source_bit = std::pair<synth::Source_pin, int>;
  for (const auto& members : groups) {
    uint32_t count = 1;  // the same for all members, except for one without a cell
    for (const auto& name : members) {
      count = std::max(count, count_of(counts, name));
    }
    synth::Cone_group next{.definition = mapped.places.at(members.front()).definition,
                           .target = static_cast<float>(fraction * period),
                           .price = price_of_a_ps(period, 5, count),
                           .spare = spare};
    std::map<Source_bit, Source_bit> passed;
    for (const auto& name : members) {
      const auto& place = mapped.places.at(name);
      next.colors.push_back(place.color);
      rest.regions.erase(name);  // the joined region can have the name of a member, whose form and times are not the group's
      const auto source_bit = [&](const std::string& bit) -> std::optional<Source_bit> {
        if (const auto at = place.drivers.find(bit); at != place.drivers.end()) {
          return std::pair{at->second, 0};
        }
        const auto split = bit.rfind('[');
        const auto at = split == std::string::npos ? place.drivers.end() : place.drivers.find(std::string_view(bit).substr(0, split));
        return at == place.drivers.end() ? std::nullopt : std::optional(std::pair{at->second, std::atoi(bit.c_str() + split + 1)});
      };
      const auto& request = measured.regions.at(name);
      for (const auto& [bit, units] : request.late) {
        if (const auto at = source_bit(bit)) {
          auto& latest = next.late[*at];
          latest = std::max(latest, units);
        }
      }
      for (const auto& [bit, units] : request.due) {
        const auto share = static_cast<int32_t>(units * fraction);
        if (bit.starts_with('=')) {
          next.registers.emplace(bit, share);
        } else if (const auto at = source_bit(bit)) {
          const auto [due, fresh] = next.due.try_emplace(*at, share);
          due->second = fresh ? share : std::min(due->second, share);
        }
      }
      const auto io = baseline->find_io(name);
      if (!io || !io->get_graph()) {
        continue;  // the design does not use this region
      }
      for (const auto& [output, input] : synth::passed_bits(*io->get_graph())) {
        const auto to = source_bit(output), from = source_bit(input);
        if (to && from) {
          passed.emplace(*to, *from);
        }
      }
    }
    // A bit that a member only passes on has no cell in it that tells its times. Joined, it is logic of another member or an
    // input of the region: it is due when that logic is, and that input is as late as the readers of the bit saw it.
    const auto source_of = [&](Source_bit bit) {
      for (size_t left = passed.size(); left > 0; --left) {
        const auto at = passed.find(bit);
        if (at == passed.end()) {
          break;
        }
        bit = at->second;
      }
      return bit;
    };
    for (const auto& [bit, from] : passed) {
      const auto source = source_of(from);
      if (const auto late = next.late.find(bit); late != next.late.end()) {
        const auto units = late->second;
        auto& latest = next.late[source];
        latest = std::max(latest, units);
      }
      if (const auto due = next.due.find(source); due != next.due.end()) {
        next.due.insert_or_assign(bit, due->second);
      }
    }
    // A member that is a group already brings all of its colors.
    std::erase_if(rest.groups, [&](const auto& old) {
      const bool taken = old.definition == next.definition && std::ranges::any_of(old.colors, [&](int c) { return std::ranges::contains(next.colors, c); });
      if (taken) {
        next.colors.insert(next.colors.end(), old.colors.begin(), old.colors.end());
      }
      return taken;
    });
    std::ranges::sort(next.colors);
    next.colors.erase(std::ranges::unique(next.colors).begin(), next.colors.end());
    rest.groups.push_back(std::move(next));
  }
}

void Cover_search::include_macro(std::string_view name, std::string_view liberty) {
  if (timer.timing.bound().netlist->types().find(name) == fast::no_index) {
    inputs.include_macro(name, liberty);
    timer.reload_models = true;
  }
}

namespace {
bool in_group(const synth::Cone_group& group, const synth::Backsynth_seeds::Place& place) {
  return group.definition == place.definition && std::ranges::contains(group.colors, place.color);
}
}  // namespace

std::optional<Cover_search::Rival::Mix> Cover_search::best_mix(const synth::Backsynth_seeds& lead, const synth::Backsynth_seeds& seeds,
                                                               const fast::Clock_reaches& reach, const Rival& rival) {
  constexpr double kBeyond = .05;      // how much faster than both designs their mix may be
  constexpr double kWorthwhile = .01;  // of area x delay^exponent: less than that is not worth another mapping
  // Time both designs at two shares of the periods that the baseline passes. The slack of a path moves with the period, so
  // that of a region at a period between the two is at least the one on the straight line.
  using Slacks = std::array<float, 2>;
  const std::array scales{std::max(1., rival.period), std::min(1., rival.period) * (1 - kBeyond)};
  const auto scaled = [&](double scale) {
    auto next = reach;
    for (auto& [name, clock] : next) {
      clock.shortest_ps = std::max(clock.requested_ps, static_cast<float>(scale * std::max(clock.shortest_ps, clock.requested_ps)));
    }
    return next;
  };
  const auto aims = inputs.setup_periods;
  const auto timed = [&](const synth::Backsynth_seeds& of, Library& library) {
    std::array<std::map<std::string, Region_share, std::less<>>, scales.size()> shares;
    for (size_t i = 0; i < scales.size(); ++i) {
      for (const auto& [name, clock] : scaled(scales[i])) {
        inputs.setup_periods[name] = clock.shortest_ps;
        if (!clock.port_key.empty()) {
          inputs.setup_periods[clock.port_key] = clock.shortest_ps;
        }
      }
      timer.measure(*library.find_io(top)->get_graph(), 0, Timer::Loads::defer);
      shares[i] = region_shares(of, library);
    }
    inputs.setup_periods = aims;
    return shares;
  };
  const auto theirs = timed(seeds, *retired), ours = timed(lead, *(winner ? bound : baseline));

  struct Region {
    const std::string* name;
    double grown;        // its area less that of the same logic in the baseline
    Slacks was{}, is{};  // the least slack in the baseline, and now
  };
  std::vector<Region> regions;
  constexpr auto inf = std::numeric_limits<float>::infinity();
  for (const auto& [name, share] : theirs.front()) {
    Region region{
        .name = &name, .grown = share.area, .is = {share.slack, theirs.back().at(name).slack}
    };
    region.was.fill(-inf);  // without logic there: it cannot go back
    const auto place = seeds.places.find(name);
    const auto* request = seeds.available.rest.get();
    const synth::Cone_group* group = nullptr;
    if (request && place != seeds.places.end()) {
      const auto at = std::ranges::find_if(request->groups, [&](const auto& g) { return in_group(g, place->second); });
      group = at == request->groups.end() ? nullptr : &*at;
    }
    for (const auto& [old, at] : lead.places) {
      if (group ? !in_group(*group, at) : old != name) {
        continue;
      }
      for (size_t i = 0; i < scales.size(); ++i) {
        const auto found = ours[i].find(old);
        const auto slack = found == ours[i].end() ? inf : found->second.slack;
        region.was[i] = region.was[i] == -inf ? slack : std::min(region.was[i], slack);
      }
      if (const auto found = ours.front().find(old); found != ours.front().end()) {
        region.grown -= found->second.area;
      }
    }
    regions.push_back(region);
  }

  // Of the clocks where a form gets late or in time, the best one. Each region takes the smaller form that is in time.
  const auto exponent = limits.delay_exponent < 0 ? 2. : limits.delay_exponent;
  const auto tolerance = 1e-3F * longest_period();
  std::set<double> clocks{1., rival.period};
  for (const auto& region : regions) {
    for (const auto* slack : {&region.was, &region.is}) {
      if ((slack->front() < 0) != (slack->back() < 0)) {
        clocks.insert(std::lerp(scales.front(), scales.back(), double{slack->front()} / (slack->front() - slack->back())));
      }
    }
  }
  std::optional<Rival::Mix> best;
  for (const auto clock : clocks) {
    const auto in_time = [&](const Slacks& slack) {
      const auto share = (clock - scales.front()) / (scales.back() - scales.front());
      return std::isinf(slack.front()) || std::isinf(slack.back()) ? slack.back() > 0
                                                                   : std::lerp(double{slack.front()}, double{slack.back()}, share) >= -tolerance;
    };
    Rival::Mix next{.back = {}, .area = rival.area, .period = period_ratio(reach, scaled(clock))};
    bool possible = true;
    for (const auto& region : regions) {
      const bool was = in_time(region.was), is = in_time(region.is);
      possible = possible && (was || is);
      if (was && (!is || region.grown > 0)) {
        next.back.insert(*region.name);
        next.area -= region.grown / initial().priced_area();
      }
    }
    if (possible && (!best || worth(next.area / best->area, next.period / best->period, exponent))) {
      best = std::move(next);
    }
  }
  const auto beats = [&](double area, double period) { return worth(best->area / area / (1 - kWorthwhile), best->period / period, exponent); };
  if (!best || best->back.empty() || !beats(1, 1) || (rival.wins && !beats(rival.area, rival.period))) {
    return {};
  }
  return best;
}

std::shared_ptr<const synth::Cone_plan> Cover_search::keep_lead(const synth::Cone_plan& plan, const synth::Backsynth_seeds& lead,
                                                                const synth::Backsynth_seeds& seeds, const std::set<std::string, std::less<>>& back,
                                                                double budget) {
  if (!plan.rest) {
    return {};
  }
  auto rest = std::make_shared<synth::Cone_plan>(*plan.rest);
  const auto* was = lead.available.rest.get();
  const auto keep = [&](const std::string& region) {
    if (const auto* request = was ? was->find(region) : nullptr) {
      rest->regions.insert_or_assign(region, *request);
    } else if (budget > 0) {
      rest->regions.insert_or_assign(region, synth::Cone_choice{.budget = budget});
    } else {
      rest->regions.erase(region);
    }
  };
  for (const auto& region : back) {
    const auto place = seeds.places.find(region);
    if (place == seeds.places.end()) {
      continue;
    }
    const auto group = std::ranges::find_if(rest->groups, [&](const auto& g) { return in_group(g, place->second); });
    if (group == rest->groups.end()) {
      if (lead.places.contains(region)) {
        keep(region);
      }
      continue;
    }
    // The colors that were joined for this mapping go back to the regions they had.
    const auto joined = std::move(*group);
    rest->groups.erase(group);
    for (const auto& [name, at] : lead.places) {
      if (!in_group(joined, at)) {
        continue;
      }
      if (was) {
        if (const auto old = std::ranges::find_if(was->groups, [&](const auto& g) { return in_group(g, at); }); old != was->groups.end()) {
          rest->groups.push_back(*old);
          continue;
        }
      }
      keep(name);
    }
  }
  if (rest->regions == plan.rest->regions && rest->groups.size() == plan.rest->groups.size()) {
    return {};
  }
  auto next = std::make_shared<synth::Cone_plan>(plan);
  next->rest = std::move(rest);
  return next;
}

Cover_search::Rival Cover_search::compare(std::unique_ptr<Library> other, const synth::Backsynth_seeds* lead, const synth::Backsynth_seeds* seeds) {
  const auto calls = stats.calls;
  const auto trace_paths = [&](const char* which) {
    const char* wanted = debug::env<"LHD_TMP_PATH">();
    if (!wanted || !diag::enabled("pass.tmap", "cover-path")) {
      return;
    }
    const auto& b = timer.timing.bound();
    const auto& nl = *b.netlist;
    const auto& e = timer.timing.engine();
    std::vector<std::pair<float, uint32_t>> ends;
    for (uint32_t p = 0; p < nl.pins(); ++p) {
      if (!nl.is_driver(p) && !e.clock_network(p) && std::isfinite(e.endpoint_setup_slack(p))) {
        ends.emplace_back(e.endpoint_setup_slack(p), p);
      }
    }
    std::ranges::sort(ends);
    std::set<std::string> seen;
    size_t shown = 0;
    for (const auto& [slack, end] : ends) {
      const auto place = nl.cell_of(end) == fast::no_index ? std::string("port") : std::string(b.name(nl.cell_of(end)));
      const bool named = std::strlen(wanted) > 1 && place.find(wanted) != std::string::npos;
      if (!named && shown >= 5) {
        continue;
      }
      std::string line, last, chain;
      uint32_t pin = end;
      for (unsigned step = 0; step < 400; ++step) {
        const auto net = nl.net_of(pin), driver = net == fast::no_index ? fast::no_index : nl.driver_of(net);
        const auto c = driver == fast::no_index ? fast::no_index : nl.cell_of(driver);
        if (c == fast::no_index) {
          break;
        }
        const auto& node = b.cell_node[c];
        const std::string module = node.is_invalid() ? "-" : std::string(node.get_graph()->get_name());
        const auto arrival = std::max(e.arrival(driver, 0, 0), e.arrival(driver, 0, 1));
        if (module != last) {
          line += std::format("\n    {}:", module);
          chain += module;
          last = module;
        }
        line += std::format(" {:.0f} {}/{}", arrival, nl.types().type(nl.type_of(c)).name, nl.sinks_of(net).size());
        uint32_t next = fast::no_index;
        for (uint32_t local = 0; local < nl.types().type(nl.type_of(c)).pin_count; ++local) {
          const auto in = nl.pin(c, local);
          if (!nl.is_driver(in) && !e.clock_network(in) && (next == fast::no_index || e.slack(in) < e.slack(next))) {
            next = in;
          }
        }
        if (nl.types().type(nl.type_of(c)).sequential || next == fast::no_index) {
          line += std::format(" from {}", b.name(c));
          break;
        }
        pin = next;
      }
      if (seen.insert(chain).second) {
        ++shown;
        diag::info("pass.tmap", "cover-path", "time").msg("{} slack {:.1f} at {}{}", which, slack, place, line).emit();
      }
    }
  };
  retired = std::move(other);  // the timer holds it until the next measurement
  const auto score = timer.measure(*retired->find_io(top)->get_graph(), 0, Timer::Loads::defer);
  trace_paths("rival");
  const auto after = timer.clock_reach();
  // Measure the baseline last. A rejected rival must not supply paths or arrivals to the next cone trial.
  const auto before = clock_reach();
  trace_paths("baseline");
  Rival rival;
  rival.period = period_ratio(before, after);
  rival.area = score.priced_area() / initial().priced_area();
  const bool comparable = [&] {
    // An endpoint whose logic became constant is gone, and that is no loss. The loops of another netlist are cut elsewhere.
    if (!(rival.period > 0 && rival.area > 0)) {
      rival.refusal = "no comparable period or area";
      return false;
    }
    if (less_timed(score, initial())) {
      const auto& base = initial();
      rival.refusal = std::format("timing coverage, unresolved {} -> {}, unsupported {} -> {}, unclocked {} -> {}", base.unresolved, score.unresolved,
                                  base.unsupported, score.unsupported, base.unclocked, score.unclocked);
      return false;
    }
    if (limits.max_area > 0 && score.area > limits.max_area) {
      rival.refusal = std::format("area {:.4f} exceeds {:.4f}", score.area, limits.max_area);
      return false;
    }
    if (std::ranges::any_of(before, [](const auto& clock) { return clock.second.shortest_ps > clock.second.requested_ps; })) {
      rival.wins = prefers(rival, {.area = 1, .period = 1});
      if (!rival.wins) {
        rival.refusal = "area and delay cost";
      }
      return true;
    }
    // The search and the last sizing gain more than this, so a design that is a little late still ends in time.
    constexpr double kLate = .01;
    double late = std::max(1., 1 - double{score.worst} / longest_period());
    for (const auto& [name, clock] : after) {
      late = std::max(late, double{clock.shortest_ps} / clock.requested_ps);
    }
    rival.wins = late <= 1 + kLate && rival.area * late * late < 1;
    if (!rival.wins) {
      rival.refusal = late > 1 + kLate ? "misses a met clock" : "area and delay cost";
    }
    return true;
  }();
  if (comparable && lead && seeds) {
    rival.mix = best_mix(*lead, *seeds, before, rival);
    timer.measure(*(winner ? bound : baseline)->find_io(top)->get_graph(), 0, Timer::Loads::defer);
  }
  retired.reset();
  stats.calls = calls;
  return rival;
}

bool Cover_search::prefers(const Rival& a, const Rival& b) const {
  return worth(a.area / b.area, a.period / b.period, limits.delay_exponent < 0 ? 2. : limits.delay_exponent);
}

bool Cover_search::relaxed_setup(double window) {
  // Compare the worst actual setup slack (including clock controls) with
  // the longest period so a short unrelated clock cannot trigger recovery.
  const float period = longest_period();
  return cells->timed() && period > 0 && std::isfinite(initial().worst) && initial().worst >= window * period;
}

bool Cover_search::can_try(Wires wires, size_t preceding) const {
  // One candidate, at most one stretched control, then bind and verify
  // the selected graph. Virtual trees can need a second spacing pass.
  const size_t reserved = preceding * (inputs.virtual_data_limits ? 3 : 2);
  return stats.calls + reserved + minimum_calls(bool(inputs.virtual_data_limits)) - 2 + (wires == Wires::nominal ? 1 : 0) <= limits.calls;
}

namespace {
// The instance a generator named when the operation has one, else the module it fills.
std::map<std::string, Cover_search::Block> block_slack(fast::Synth_timing& timing) {
  const auto& bound = timing.bound();
  const auto& nl = *bound.netlist;
  auto& engine = timing.engine();
  struct Window {
    float arrival = -std::numeric_limits<float>::infinity(), required = std::numeric_limits<float>::infinity();
  };
  struct Instance {
    Cover_search::Block* block;
    std::vector<Window> windows;
  };
  std::map<std::string, Cover_search::Block> blocks;
  std::map<std::string, Instance, std::less<>> instances;
  std::vector<Instance*> owner(nl.cells());
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    if (!bound.cell_node[c].is_valid()) {
      continue;
    }
    const auto name = bound.name(c);
    const auto id = ware::identify(name);
    if (!id) {
      continue;
    }
    auto path = name.substr(0, name.find_last_of("./") + 1);
    auto it = instances.find(path);
    if (it == instances.end()) {
      const auto at = path.rfind(ware::kIdentityPrefix);
      const auto key = at == std::string_view::npos ? std::format("@{}", bound.cell_node[c].get_graph()->get_name())
                                                    : std::string(path.substr(at, path.find_first_of("./", at) - at));
      it = instances.emplace(path, Instance{&blocks[key], std::vector<Window>(engine.groups())}).first;
    }
    owner[c] = &it->second;
    owner[c]->block->storage |= id->role == "hold" || id->role == "dec" || id->role.starts_with("rd");
  }
  if (instances.empty()) {
    return blocks;
  }
  // Measure on the inside of each boundary. Arrival includes the incoming
  // wire, required time already accounts for the load and downstream logic.
  // A shared definition can have an early, tight use and a late, loose use.
  for (uint32_t c = 0; c < nl.cells(); ++c) {
    auto* instance = owner[c];
    if (!instance) {
      continue;
    }
    const auto outside = [&](uint32_t p) { return p != fast::no_index && owner[nl.cell_of(p)] != instance; };
    for (auto pin = nl.first_pin(c); pin < nl.first_pin(c) + nl.types().type(nl.type_of(c)).pin_count; ++pin) {
      const auto net = nl.net_of(pin);
      const bool output = nl.is_driver(pin);
      if (output) {
        if (const auto slack = engine.slack(pin); std::isfinite(slack)) {
          instance->block->slack = std::min(instance->block->slack, slack);
          // Use the same per-relation window as sizing. Keep all actual
          // violations eligible even when the window is disabled or narrow.
          instance->block->critical |= slack < 0 || engine.criticality(pin) >= 0;
        }
      }
      if (net == fast::no_index || engine.clock_network(pin) || !(output ? std::ranges::any_of(nl.sinks_of(net), outside) : outside(nl.driver_of(net)))) {
        continue;
      }
      for (size_t group = 0; group < engine.groups(); ++group) {
        auto& w = instance->windows[group];
        for (unsigned t = 0; t < 2; ++t) {
          const float time = output ? engine.required(pin, 0, t, group) : engine.arrival(pin, 0, t, group);
          if (std::isfinite(time)) {
            if (output) {
              w.required = std::min(w.required, time);
            } else {
              w.arrival = std::max(w.arrival, time);
            }
          }
        }
      }
    }
  }
  for (auto& [path, instance] : instances) {
    for (const auto& w : instance.windows) {
      auto& block = *instance.block;
      if (w.required - w.arrival < block.window_ps) {
        block.window_ps = w.required - w.arrival;
        block.arrival_ps = w.arrival;
        block.required_ps = w.required;
      }
    }
  }
  return blocks;
}
// `score` still checks every endpoint of `base`, and what it has beside them needs no other look. A port or a register whose
// logic only `base` found constant is one more path in the sums. A generated bank can replace feedback muxes with clock
// gates: such a gate has to pass setup and hold, with the wires of `nominal` too.
bool only_adds_checks(Timer& timer, const Score& base, const Score& score, const Score* nominal) {
  if (score.endpoints.size() <= base.endpoints.size()) {
    return false;
  }
  const bool gates = nominal && clock_checks_complete(timer);
  const auto& bound = timer.timing.bound();
  const auto& nl = *bound.netlist;
  std::map<std::string, bool> extra;  // the checks that `base` does not have, and whether they are of the allowed kind
  timer.each_endpoint([&](uint32_t pin, const std::string& name) {
    if (base.endpoints.contains(name)) {
      return;
    }
    auto& allowed = extra.try_emplace(name, true).first->second;
    if (!clock_control(nl, pin)) {
      return;
    }
    const auto cell = nl.cell_of(pin);
    const auto id = ware::identify(bound.name(cell));
    const auto& node = bound.cell_node[cell];
    const bool generated = (id && id->role == "hold") || (!node.is_invalid() && node.attr(attrs::ware_slot).has());
    const auto passes = [&](const Score& timed) {
      const auto it = timed.endpoints.find(name);
      return it != timed.endpoints.end() && std::isfinite(it->second.setup) && it->second.setup >= 0 && std::isfinite(it->second.hold) && it->second.hold >= 0;
    };
    // A tied test-enable pin on the same gate has no timing check.
    allowed = allowed && gates && generated && (timer.timing.engine().case_fixed(pin) || (passes(score) && passes(*nominal)));
  });
  return base.endpoints.size() + static_cast<size_t>(std::ranges::count(extra, true, &std::pair<const std::string, bool>::second)) == score.endpoints.size();
}
}  // namespace

std::optional<Cover_search::Logic_cost> Cover_search::native_logic() {
  const auto& binding = timer.timing.bound();
  const auto& nl = *binding.netlist;
  const auto& engine = timer.timing.engine();
  const auto path = engine.worst_path();
  if (path.empty() || engine.constraints().clocks.size() != 1) {
    return {};
  }
  const auto flop = [&](uint32_t pin) {
    const auto c = nl.cell_of(pin);
    return c != fast::no_index && binding.cell_node[c].is_valid() && nl.types().type(nl.type_of(c)).sequential;
  };
  // Charge the native data tree to the logic being replaced. Taking the
  // latest arrival across all of its branches penalizes a different tree.
  const auto launch = std::ranges::find_if(path, [&](const auto& p) { return nl.is_driver(p.pin) && flop(p.pin); });
  if (launch == path.end() || !flop(path.back().pin) || engine.criticality(launch->pin) >= 0) {
    return {};
  }
  const double area = standard_area(binding, true) + initial().buffer_area;
  // A replacement may change the polarity of the limiting transition.
  const auto corner = engine.path_corner();
  const double arrival = std::max(engine.arrival(launch->pin, corner, 0), engine.arrival(launch->pin, corner, 1));
  const double required = std::min(engine.required(path.back().pin, corner, 0), engine.required(path.back().pin, corner, 1));
  const double window = required - arrival;
  if (!std::isfinite(window) || window <= 0 || area <= 0) {
    return {};
  }
  return Logic_cost{area, window};
}

Cover_search::Trial Cover_search::consider(std::unique_ptr<Library> candidate, Wires wires, std::optional<Score>* displaced) {
  if (!can_try(wires)) {
    throw std::logic_error("no timing budget for another cover");
  }
  // A failed measurement can leave the timer bound to either graph. Keep both alive.
  retired = std::move(bound);
  bound = std::move(candidate);
  const bool met = wires == Wires::nominal && timer.initial.worst >= 0;
  std::optional<Score> nominal;
  std::map<std::string, Block> blocks;
  if (wires == Wires::nominal) {
    nominal = timer.measure(*bound->find_io(top)->get_graph(), timer.initial.area, Timer::Loads::defer);
    blocks = block_slack(timer.timing);
  }
  auto score = timer.measure(*bound->find_io(top)->get_graph());
  if (wires != Wires::nominal) {
    blocks = block_slack(timer.timing);
  }
  retired.reset();
  const auto& base = timer.initial;
  const auto& incumbent = winner ? *winner : base;
  // Ordinary covers need no copies of the endpoint and load maps. Keep the scaled score intact for publication.
  std::optional<Score> adjusted;
  if (nominal && !met) {
    adjusted = score;
    for (auto& [name, endpoint] : adjusted->endpoints) {
      if (const auto at = nominal->endpoints.find(name); at != nominal->endpoints.end()) {
        endpoint.hold = at->second.hold;
      }
    }
  }
  const auto& ranked = met ? *nominal : adjusted ? *adjusted : score;
  const double period = timer.timing.engine().constraints().single_period().value_or(0.F);
  // A first, expensive cone edit can move the worst path and unlock a much faster second round. Keep that search
  // timing-first, except against an aim of our own: it follows every gain, and the price of each has to pay off by itself.
  const bool aimed = !inputs.setup_periods.empty();
  const bool wins = wires == Wires::local && !aimed               ? better(score, incumbent)
                    : met && std::isfinite(limits.delay_exponent) ? ranked.priced_area() < incumbent.priced_area() - 1e-6
                                                                  : prefer_cover(score, incumbent, period, limits);
  std::optional<Score> stretched;
  Trial trial{score.worst, score.total, score.area, false, "timing or coverage"};
  trial.repair_area = score.repair_area;
  if (score.endpoints.size() != base.endpoints.size() && !only_adds_checks(timer, base, score, nominal && !blocks.empty() ? &*nominal : nullptr)) {
    // Name one endpoint of the difference. A count alone does not say which checks a cover lost or added.
    const auto only_in = [](const Score& a, const Score& b) {
      for (const auto& [name, e] : a.endpoints) {
        if (!b.endpoints.contains(name)) {
          return name;
        }
      }
      return std::string{};
    };
    const auto lost = only_in(base, score), added = only_in(score, base);
    trial.reason = std::format("endpoint count {} -> {}{}{}", base.endpoints.size(), score.endpoints.size(), lost.empty() ? "" : ", lost " + lost,
                               added.empty() ? "" : ", new " + added);
    trial.coverage = true;
  } else if (met && (!std::isfinite(nominal->worst) || nominal->worst < 0 || nominal->total < 0)) {
    trial.reason = std::format("misses by {:.3f} ps with the wires of the report", -nominal->worst);
  } else if (!wins) {
    trial.reason = "rank";
    // A passing generated block in the timing window can still save area
    // after sizing. Keep it available for the final comparison only.
    trial.compare_after_sizing = displaced && met && score.worst >= 0 && nominal->worst > incumbent.worst && (!limits.max_area || score.area <= limits.max_area)
                                 && std::ranges::any_of(blocks, [](const auto& b) { return b.second.critical; }) && protects(base, base, *nominal, limits);
  } else if (limits.max_area > 0 && score.area > limits.max_area) {
    trial.reason = "area limit";
  } else {
    if (!limits.strict && score.area > base.area + 1e-6) {
      stretched = timer.measure(*baseline->find_io(top)->get_graph(), score.area, Timer::Loads::defer);
    }
    const auto& control = stretched ? *stretched : base;
    // With timing met, compare area among nominally passing covers. The winner's scaled slack is for replay only.
    std::optional<Score> passing;
    if (met) {
      passing = base;
      passing->worst = 0;
      if (std::isfinite(limits.delay_exponent)) {
        nominal->worst = 0;
      }
    }
    // Budget the trade once against the original whole design. Never
    // compound the allowance between covers or spend it on a local edit
    // that has to meet the requested clock. Where clocks or ports have
    // targets of their own, the limiting check has the price of one ps.
    const double target = period > 0 ? period : base.limiting_budget();
    // The paths behind the worst one count too, or what the next steps can gain there is sold as well.
    const auto pays = [&] {
      auto priced = limits;
      priced.trade_period = target;
      priced.trade_failing = static_cast<size_t>(std::ranges::count_if(base.endpoints, [](const auto& e) { return e.second.setup < 0; }));
      return trade_cost(ranked.worst, ranked.total, ranked.priced_area(), priced) < trade_cost(base.worst, base.total, base.priced_area(), priced);
    };
    const bool trade = (wires != Wires::local || aimed) && !met && !limits.strict && limits.mode != Mode::cells && base.worst < 0 && target > 0
                       && ranked.area < base.area - 1e-6 && std::isfinite(limits.delay_exponent)
                       && (limits.delay_exponent >= 0 || limits.match_window_percent > 0) && limits.critical_band > 0
                       && prefer_cover(ranked, base, period, limits) && ranked.violations <= base.violations && pays();
    const auto& reference = met ? *passing : base;
    const bool fits = accept(reference, reference, ranked, control, control, limits, &trial.reason);
    if (fits || (!met && improves_cover(base, incumbent, ranked, limits))
        || (trade && std::isfinite(ranked.worst) && std::isfinite(ranked.total)
            && protects(base, control, ranked, limits, &trial.reason, static_cast<float>((target - base.worst) * limits.critical_band)))) {
      trial.keep = true;
      trial.reason = "leading";
      if (displaced) {
        *displaced = std::move(winner);
      }
      score.traded = !fits;
      winner = std::move(score);
    }
  }
  trial.blocks = std::move(blocks);
  return trial;
}

bool Cover_search::would_lead(double delay, double area) {
  Score other;
  other.worst = static_cast<float>(shortest_period() - delay);
  other.total = leading().total;
  other.area = area;
  return prefer_cover(other, leading(), timer.timing.engine().constraints().single_period().value_or(0.F), limits);
}

Cover_selection Cover_search::finish() && {
  // No later edit brings back what a cover gave away in a trade. The endpoints of the first cover would refuse all of them.
  auto original = winner && !winner->traded ? std::move(baseline) : nullptr;
  return {std::move(timer.initial), std::move(winner), stats.calls, std::move(original)};
}
}  // namespace livehd::bsyn
