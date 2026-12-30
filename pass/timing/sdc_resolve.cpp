// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The typed SDC of a design as the constraints of the fast timing engine: objects to pins, clocks to source
// pins and to the relations between them, exceptions to cut pins, excluded endpoints and launch groups.
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "sdc.hpp"

namespace livehd::timing::fast {
namespace {
constexpr float inf = std::numeric_limits<float>::infinity();
using Kind = Sdc_object::Kind;

// From a rising edge of the launch clock: the time to the first later rising edge of the capture clock (setup),
// and to the last capture edge that is not later (hold; never positive), the tightest over the common period.
void relation(double launch_period, double launch_rise, double capture_period, double capture_rise, float& setup, float& hold) {
  size_t edges = 1;
  for (; edges < 1000; ++edges) {
    const double ratio = static_cast<double>(edges) * launch_period / capture_period;
    if (std::fabs(ratio - std::round(ratio)) < 1e-6 * std::max(1.0, ratio)) {
      break;
    }
  }
  double tightest = std::numeric_limits<double>::infinity(), closest = -std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < edges; ++i) {
    const double launch = launch_rise + static_cast<double>(i) * launch_period;
    double next = capture_rise + (std::floor((launch - capture_rise) / capture_period + 1e-9) + 1) * capture_period;
    if (next - launch < 1e-6 * capture_period) {
      next += capture_period;
    }
    tightest = std::min(tightest, next - launch);
    closest = std::max(closest, std::min(0.0, next - capture_period - launch));
  }
  setup = static_cast<float>(tightest);
  hold = static_cast<float>(closest);
}

// Of two setup relations given for the same paths: a false path (+inf) wins over a delay, and of two delays the smaller.
// NaN is no relation.
float tighter(float a, float b) { return a == inf || b == inf ? inf : std::fmin(a, b); }

// The setup relations given for some endpoints: +inf for a false path, a delay for set_max_delay. One that counts the
// latency of the clocks, as the arrivals and the checks do, and one that ignores it.
struct Relation {
  float counted = std::numeric_limits<float>::quiet_NaN(), ignoring = counted;
  auto operator<=>(const Relation&) const = default;
};
using Relations = std::map<uint32_t, Relation>;
void merge(Relations& into, uint32_t key, float value, bool ignoring = false) {
  auto& slot = ignoring ? into[key].ignoring : into[key].counted;
  slot = tighter(slot, value);
}

// What a start point launches into: its relation to every capture clock, and the endpoints that have a relation
// of their own for it.
struct Launch {
  std::vector<float> setup, hold, nominal;
  std::vector<uint8_t> fixed_setup;
  std::vector<std::pair<uint32_t, float>> relations;
  // Where a deadline of each kind starts: after the latency in these arrivals that it does not count.
  Relation origin{0, 0};
  // The deadline to an output without a delay. The first clock checks it, but no latency counts there.
  float open = inf;
  // The relation for these arrivals and a check with `capture` ps of clock latency.
  [[nodiscard]] float limit(const Relation& r, float capture = 0) const { return tighter(r.counted + origin.counted, r.ignoring + origin.ignoring - capture); }
  // A deadline in place of the relation to a capture clock with this latency, or a false path.
  void replace(uint32_t clock, const Relation& r, float latency) {
    setup[clock] = limit(r, latency);
    fixed_setup[clock] = setup[clock] != inf;
    if (clock == 0) {
      open = limit(r);
    }
  }
  auto operator<=>(const Launch&) const = default;
};

class Resolver {
public:
  Resolver(const Sdc& sdc, const Netlist& netlist, const Design_names* names, bool clock_tree, size_t physical_clocks = 0)
      : physical_clocks_(physical_clocks), clock_tree_(clock_tree), sdc_(sdc), netlist_(netlist), types_(netlist.types()), names_(names) {
    out_.unsupported = sdc.unsupported;
    out_.clock_derates = sdc.clock_derates;
    out_.has_absolute_setup = !sdc.max_delays.empty();
    noted_.insert(sdc.unsupported.begin(), sdc.unsupported.end());
    for (const auto& port : netlist_.ports()) {
      ports_.emplace(port.name, &port);
    }
  }

  Constraints run() {
    clocks();
    for (const auto& spec : sdc_.sink_latencies) {
      const auto pin = pin_of(spec.pin);
      if (pin == no_index || !launches(pin)) {
        note("set_clock_latency requires a sequential clock sink pin: " + spec.pin.name);
        continue;
      }
      auto [entry, fresh] = out_.sink_latencies.try_emplace(pin);
      if (fresh) {
        entry->second.fill(std::numeric_limits<float>::quiet_NaN());
      }
      for (size_t i = 0; i < 4; ++i) {
        if (spec.selected[i]) {
          entry->second[i] = spec.delay_ps;
        }
      }
    }
    relations();
    outputs();
    exceptions();
    path_delays();
    groups();
    emit_outputs();
    for (const auto& object : sdc_.disabled) {
      if (const auto pin = pin_of(object); pin != no_index) {
        out_.cut_pins.push_back(pin);
      } else {
        missing(object, "set_disable_timing");
      }
    }
    for (const auto& [object, value] : sdc_.cases) {
      if (const auto pin = pin_of(object); pin != no_index) {
        out_.cases[pin] = value;
      } else {
        missing(object, "set_case_analysis");
      }
    }
    out_.max_fanout = sdc_.max_fanout.value_or(0.f);
    const auto unique = [](std::vector<uint32_t>& v) {
      std::sort(v.begin(), v.end());
      v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    unique(out_.cut_pins);
    unique(out_.excluded_endpoints);
    return std::move(out_);
  }

private:
  void note(std::string text) { note(std::move(text), out_.unsupported); }
  void note(std::string text, std::vector<std::string>& list) {
    if (noted_.insert(text).second) {
      list.push_back(std::move(text));
    }
  }
  void missing(const Sdc_object& object, std::string_view what) {
    note(std::format("{}: {} '{}' is not in the netlist", what, object.kind == Kind::pin ? "pin" : object.kind == Kind::net ? "net" : "object", object.name));
  }

  [[nodiscard]] uint32_t pin_of(const Sdc_object& object) const {
    switch (object.kind) {
      case Kind::port: {
        const auto it = ports_.find(object.name);
        return it == ports_.end() ? no_index : netlist_.pin(it->second->cell, 0u);
      }
      case Kind::pin: {
        const auto slash = object.name.rfind('/');
        if (names_ == nullptr || slash == std::string::npos) {
          return no_index;
        }
        const auto cell = names_->cell(std::string_view(object.name).substr(0, slash));
        return cell == no_index ? no_index : netlist_.pin(cell, std::string_view(object.name).substr(slash + 1));
      }
      case Kind::net: {
        if (const auto it = ports_.find(object.name); it != ports_.end()) {
          const auto pin = netlist_.pin(it->second->cell, 0u);
          if (it->second->input) {
            return pin;
          }
          const auto net = netlist_.net_of(pin);
          return net == no_index ? no_index : netlist_.driver_of(net);
        }
        return names_ == nullptr ? no_index : names_->net_driver(object.name);
      }
      default: return no_index;
    }
  }
  [[nodiscard]] uint32_t clock_of(const std::string& name) const {
    for (uint32_t i = 0; i < sdc_.clocks.size(); ++i) {
      if (sdc_.clocks[i].name == name) {
        return i;
      }
    }
    return no_index;
  }
  // The clock pins of a sequential cell, and its checked data pins.
  [[nodiscard]] bool launches(uint32_t pin) const {
    const auto& type = types_.type(netlist_.type_of(netlist_.cell_of(pin)));
    return netlist_.pin_type(pin).clock && type.sequential && !type.clock_gate;
  }
  [[nodiscard]] bool checked(uint32_t pin) const {
    const auto cell = netlist_.cell_of(pin);
    if (netlist_.type_of(cell) == Cell_types::output_port_type) {
      return true;
    }
    for (const auto& arc : types_.arcs_into(netlist_.type_of(cell), netlist_.local_of(pin))) {
      if (arc.kind == Arc_kind::setup) {
        return true;
      }
    }
    return false;
  }

  // The explicit source latency of a clock edge. A propagated generated clock without one has that of the edge of its master
  // that it is made from: its registers get it through the clock path, and the ports that name the clock from here.
  [[nodiscard]] float source_latency(size_t clock, unsigned edge) const {
    const auto& clocks = sdc_.clocks;
    for (size_t step = 0; step < clocks.size(); ++step) {
      const auto& c = clocks[clock];
      const auto master = c.generated && (c.propagated || clock_tree_) && !c.source_given[edge] ? clock_of(c.master) : no_index;
      if (master == no_index) {
        break;
      }
      const auto& m = clocks[master];
      const unsigned fall = edge % 2;
      const auto meets = [&](unsigned other) {
        const double cycles = ((fall ? c.fall_ps : c.rise_ps) - (other ? m.fall_ps : m.rise_ps)) / m.period_ps;
        return std::abs(cycles - std::round(cycles)) < 1e-6;
      };
      if (!meets(fall) && meets(!fall)) {
        edge ^= 1;
      }
      clock = master;
    }
    return clocks[clock].source_latency[edge];
  }

  void clocks() {
    for (const auto& clock : sdc_.clocks) {
      Clock c{clock.name, "", static_cast<float>(clock.period_ps), clock.uncertainty_ps.value_or(0.f), clock.slew_ps.value_or(0.f), {}, 0};
      c.propagated = clock.propagated;
      c.network_latency = clock.network_latency;
      c.source_given = clock.source_given;
      // A companion clock has the latencies of the clock that it belongs to.
      const auto id = physical_clocks_ ? out_.clocks.size() % physical_clocks_ : out_.clocks.size();
      for (unsigned edge = 0; edge < c.source_latency.size(); ++edge) {
        c.source_latency[edge] = source_latency(id, edge);
      }
      if (clock.waveform_given || clock.generated) {
        const auto high = clock.fall_ps - clock.rise_ps;
        c.high_ps = static_cast<float>(high < 0 ? high + clock.period_ps : high);
      }
      if (clock.generated) {
        c.master = clock_of(clock.master);
        if (c.master == no_index) {
          note(std::format("generated clock {} has no resolved master", clock.name));
        }
      }
      for (const auto& source : clock.sources) {
        if (const auto pin = pin_of(source); pin != no_index) {
          c.source_pins.push_back(pin);
          clock_sources_.insert(pin);
        } else {
          note(std::format("clock {}: its source '{}' is not in the netlist", clock.name, source.name));
        }
      }
      if (!clock.sources.empty() && c.source_pins.empty()) {
        note(std::format("clock {} has no source in the netlist: it clocks nothing and only references IO delays", clock.name));
      }
      out_.clocks.push_back(std::move(c));
    }
  }

  void relations() {
    const size_t n = sdc_.clocks.size();
    setup_.assign(n * n, 0.f);
    hold_.assign(n * n, 0.f);
    for (size_t l = 0; l < n; ++l) {
      for (size_t c = 0; c < n; ++c) {
        relation(sdc_.clocks[l].period_ps, sdc_.clocks[l].rise_ps, sdc_.clocks[c].period_ps, sdc_.clocks[c].rise_ps, setup_[l * n + c], hold_[l * n + c]);
      }
    }
    if (physical_clocks_) {
      nominal_ = setup_;
    }
    if (!sdc_.clock_exceptions.empty()) {
      apply_clock_exceptions();
    }
    for (const auto& set : sdc_.clock_groups) {
      std::vector<int> group(n, -1);
      for (size_t g = 0; g < set.groups.size(); ++g) {
        for (const auto& name : set.groups[g]) {
          if (const auto c = clock_of(name); c != no_index) {
            group[c] = static_cast<int>(g);
          }
        }
      }
      for (size_t a = 0; a < n; ++a) {
        for (size_t b = 0; b < n; ++b) {
          // With one group the clocks that are not named are the other side.
          const bool apart = set.groups.size() == 1 ? (group[a] == 0) != (group[b] == 0) : group[a] >= 0 && group[b] >= 0 && group[a] != group[b];
          if (apart) {
            setup_[a * n + b] = hold_[a * n + b] = inf;
          }
        }
      }
    }
  }

  void apply_clock_exceptions() {
    using Clock_rule = Sdc::Clock_exception::Kind;
    const auto& clocks = sdc_.clocks;
    const auto matches = [](const auto& selection, const auto& clock) {
      return selection.empty() || std::ranges::any_of(selection, [&](const auto& object) { return object.name == clock.name; });
    };
    for (size_t l = 0; l < clocks.size(); ++l) {
      for (size_t c = 0; c < clocks.size(); ++c) {
        float setup_shift = 0, hold_shift = 0;
        std::optional<float> minimum;
        for (const auto& rule : sdc_.clock_exceptions) {
          if (!matches(rule.from, clocks[l]) || !matches(rule.to, clocks[c])) {
            continue;
          }
          const float period = rule.start ? clocks[l].period_ps : clocks[c].period_ps;
          switch (rule.kind) {
            case Clock_rule::setup_cycles : setup_shift = (rule.value - 1) * period; break;
            case Clock_rule::hold_cycles  : hold_shift = rule.value * period; break;
            case Clock_rule::minimum_delay: minimum = minimum ? std::max(*minimum, rule.value) : rule.value; break;
          }
        }
        const auto index = l * clocks.size() + c;
        setup_[index] += setup_shift;
        // The cycle preceding the shifted setup edge is the hold edge. An explicit
        // hold multiplier moves it back, by launch periods unless -end is given.
        hold_[index] = minimum.value_or(hold_[index] + setup_shift - hold_shift);
      }
    }
  }

  struct Points {
    std::vector<uint32_t> clocks, pins;
    bool given = false;
    [[nodiscard]] bool empty() const { return clocks.empty() && pins.empty(); }
  };

  Points starts(const std::vector<Sdc_object>& objects, std::vector<uint32_t>& through) {
    Points p;
    p.given = !objects.empty();
    for (const auto& object : objects) {
      if (object.kind == Kind::clock) {
        if (const auto c = clock_of(object.name); c != no_index) {
          p.clocks.push_back(c);
        }
        continue;
      }
      if (object.kind == Kind::cell) {
        const auto cell = names_ == nullptr ? no_index : names_->cell(object.name);
        if (cell == no_index) {
          missing(object, command_ + " -from");
          continue;
        }
        for (uint32_t local = 0; local < types_.type(netlist_.type_of(cell)).pin_count; ++local) {
          if (launches(netlist_.pin(cell, local))) {
            p.pins.push_back(netlist_.pin(cell, local));
          }
        }
        continue;
      }
      const auto pin = pin_of(object);
      if (pin == no_index) {
        missing(object, command_ + " -from");
      } else if (object.kind == Kind::port) {
        // A clock port keeps its arrival: it is the clock, not a data start. An output port starts nothing.
        if (ports_.at(object.name)->input && !clock_sources_.contains(pin)) {
          p.pins.push_back(pin);
        }
      } else if (launches(pin)) {
        p.pins.push_back(pin);
      } else {
        // Not a start point: every path through the pin, which is what the tools do with it too.
        through.push_back(pin);
      }
    }
    return p;
  }

  Points ends(const std::vector<Sdc_object>& objects) {
    Points p;
    p.given = !objects.empty();
    for (const auto& object : objects) {
      if (object.kind == Kind::clock) {
        if (const auto c = clock_of(object.name); c != no_index) {
          p.clocks.push_back(c);
        }
        continue;
      }
      if (object.kind == Kind::cell) {
        const auto cell = names_ == nullptr ? no_index : names_->cell(object.name);
        if (cell == no_index) {
          missing(object, command_ + " -to");
          continue;
        }
        for (uint32_t local = 0; local < types_.type(netlist_.type_of(cell)).pin_count; ++local) {
          if (checked(netlist_.pin(cell, local))) {
            p.pins.push_back(netlist_.pin(cell, local));
          }
        }
        continue;
      }
      const auto pin = pin_of(object);
      if (pin == no_index) {
        missing(object, command_ + " -to");
      } else if (object.kind == Kind::port ? !ports_.at(object.name)->input : checked(pin)) {
        p.pins.push_back(pin);
      } else if (object.kind == Kind::pin) {
        note(std::format("{} -to: pin '{}' is not an endpoint", command_, object.name));
      }
    }
    return p;
  }

  // The start points (input port pins, flip-flop clock pins) with a path to one of `targets`. False when the
  // cone is too large to walk.
  bool starts_behind(const std::vector<uint32_t>& targets, std::unordered_set<uint32_t>& found) const {
    std::vector<uint32_t> work(targets.begin(), targets.end());
    std::unordered_set<uint32_t> seen(targets.begin(), targets.end());
    while (!work.empty()) {
      if (seen.size() > cone_limit) {
        return false;
      }
      const auto pin = work.back();
      work.pop_back();
      const auto visit = [&](uint32_t next) {
        if (seen.insert(next).second) {
          work.push_back(next);
        }
      };
      const auto net = netlist_.net_of(pin);
      if (net != no_index && !netlist_.is_driver(pin)) {
        visit(netlist_.driver_of(net));
        continue;
      }
      const auto cell = netlist_.cell_of(pin);
      const auto type = netlist_.type_of(cell);
      if (type == Cell_types::input_port_type) {
        found.insert(pin);
        continue;
      }
      if (netlist_.untimed(pin)) {
        continue;  // nothing is launched from a cell that is not timed
      }
      for (const auto& arc : types_.arcs_into(type, netlist_.local_of(pin))) {
        if (arc.kind == Arc_kind::launch) {
          found.insert(netlist_.pin(cell, arc.from));
        } else if (arc.kind == Arc_kind::combinational) {
          visit(netlist_.pin(cell, arc.from));
        }
      }
    }
    return true;
  }

  // The endpoints (checked data pins, output port pins) reached from `sources`. False when the cone is too large.
  bool ends_ahead(const std::vector<uint32_t>& sources, std::unordered_set<uint32_t>& found) const {
    std::vector<uint32_t> work(sources.begin(), sources.end());
    std::unordered_set<uint32_t> seen(sources.begin(), sources.end());
    while (!work.empty()) {
      if (seen.size() > cone_limit) {
        return false;
      }
      const auto pin = work.back();
      work.pop_back();
      const auto visit = [&](uint32_t next) {
        if (seen.insert(next).second) {
          work.push_back(next);
        }
      };
      const auto net = netlist_.net_of(pin);
      if (net != no_index && netlist_.is_driver(pin)) {
        for (const auto sink : netlist_.sinks_of(net)) {
          visit(sink);
        }
        continue;
      }
      const auto cell = netlist_.cell_of(pin);
      const auto type = netlist_.type_of(cell);
      const auto local = netlist_.local_of(pin);
      if (netlist_.untimed(pin)) {
        continue;
      }
      if (checked(pin)) {
        found.insert(pin);
      }
      for (const auto& arc : types_.arcs(type)) {
        if (arc.from == local && (arc.kind == Arc_kind::combinational || arc.kind == Arc_kind::launch)) {
          visit(netlist_.pin(cell, arc.to));
        }
      }
    }
    return true;
  }

  void exceptions() {
    const size_t n = sdc_.clocks.size();
    for (const auto& e : sdc_.false_paths) {
      std::vector<uint32_t> through;
      for (const auto& object : e.through) {
        if (object.kind == Kind::cell) {
          const auto cell = names_ == nullptr ? no_index : names_->cell(object.name);
          if (cell == no_index) {
            missing(object, "set_false_path -through");
            continue;
          }
          for (uint32_t local = 0; local < types_.type(netlist_.type_of(cell)).pin_count; ++local) {
            if (types_.pin(netlist_.type_of(cell), local).direction == Direction::output) {
              through.push_back(netlist_.pin(cell, local));
            }
          }
        } else if (const auto pin = pin_of(object); pin != no_index) {
          through.push_back(pin);
        } else {
          missing(object, "set_false_path -through");
        }
      }
      const bool through_given = !e.through.empty();
      size_t from_through = through.size();
      const auto from = starts(e.from, through);
      from_through = through.size() - from_through;  // -from pins that are not start points
      const auto to = ends(e.to);
      // A list that names nothing in this netlist is an exception the netlist does not need; it must not turn
      // into an exception with fewer conditions.
      if ((from.given && from.empty() && from_through == 0) || (to.given && to.empty()) || (through_given && through.size() == from_through)) {
        continue;
      }
      if (!e.setup || !e.hold) {
        if (!from.pins.empty() || !to.pins.empty() || !through.empty()) {
          note("set_false_path -setup or -hold on ports or pins (only between clocks)");
          continue;
        }
      }
      const auto block = [&](size_t launch, size_t capture) {
        if (e.setup) {
          setup_[launch * n + capture] = inf;
        }
        if (e.hold) {
          hold_[launch * n + capture] = inf;
        }
      };
      if (!through.empty()) {
        if ((from.given && !from.empty()) || to.given) {
          note("set_false_path -through together with -from or -to (not modelled: the paths stay timed)");
          continue;
        }
        out_.cut_pins.insert(out_.cut_pins.end(), through.begin(), through.end());
        continue;
      }
      if (!to.given) {
        for (const auto l : from.clocks) {
          for (size_t c = 0; c < n; ++c) {
            block(l, c);
          }
        }
        out_.cut_pins.insert(out_.cut_pins.end(), from.pins.begin(), from.pins.end());
        continue;
      }
      if (!from.given) {
        for (const auto c : to.clocks) {
          for (size_t l = 0; l < n; ++l) {
            block(l, c);
          }
          merge(any_to_, c, inf);
        }
        out_.excluded_endpoints.insert(out_.excluded_endpoints.end(), to.pins.begin(), to.pins.end());
        continue;
      }
      for (const auto l : from.clocks) {
        for (const auto c : to.clocks) {
          block(l, c);
        }
        for (const auto pin : to.pins) {
          merge(clock_relations_[l], pin, inf);
        }
      }
      if (from.pins.empty()) {
        continue;
      }
      // From some start points to some end points. When nothing else reaches those end points, or those start
      // points reach nothing else, the exception is a plain exclusion or a plain cut; otherwise the start points
      // launch in a group of their own.
      if (to.clocks.empty()) {
        std::unordered_set<uint32_t> behind, ahead;
        if (starts_behind(to.pins, behind) && std::ranges::all_of(behind, [&](uint32_t s) { return std::ranges::find(from.pins, s) != from.pins.end(); })) {
          out_.excluded_endpoints.insert(out_.excluded_endpoints.end(), to.pins.begin(), to.pins.end());
          continue;
        }
        if (ends_ahead(from.pins, ahead) && std::ranges::all_of(ahead, [&](uint32_t t) { return std::ranges::find(to.pins, t) != to.pins.end(); })) {
          out_.cut_pins.insert(out_.cut_pins.end(), from.pins.begin(), from.pins.end());
          continue;
        }
      }
      for (const auto pin : from.pins) {
        for (const auto end : to.pins) {
          merge(start_relations_[pin], end, inf);
        }
        for (const auto c : to.clocks) {
          merge(start_clocks_[pin], c, inf);
        }
        start_relations_[pin];
      }
    }
  }

  // Whether the relations can leave the latency of the clocks out of the paths between these points. A relation can take
  // the explicit latency of a clock back, but not the arrival at a pin of a propagated clock or the latency of one pin.
  bool can_ignore_latency(const Points& from, const Points& to) {
    const auto physical = static_cast<uint32_t>(physical_clocks_ ? physical_clocks_ : out_.clocks.size());
    std::set<uint32_t> involved, uneven;
    for (const auto* points : {&from, &to}) {
      for (uint32_t c = 0; c < physical && !points->given; ++c) {
        involved.insert(c);
      }
      for (const auto c : points->clocks) {
        involved.insert(c % physical);
      }
    }
    for (const auto pin : from.pins) {
      if (launches(pin)) {
        involved.insert(clock_of_pin(pin));
      }
    }
    for (const auto pin : to.pins) {
      if (const auto clock = capture_clock(pin); clock != no_index) {
        involved.insert(clock);
        const auto& c = out_.clocks[clock];
        if (c.source_latency[0] + c.network_latency[0] != c.source_latency[1] + c.network_latency[1]) {
          return false;  // the relation of an endpoint does not know which edge captures there
        }
      }
    }
    for (const auto& [name, out] : outs_) {
      // The relation of a capture clock takes the latency of the clock out, so the output delay must hold that one.
      const auto clock = !out.delay ? no_index : out.clock.empty() ? 0 : clock_of(out.clock);
      if (clock != no_index && out.latency != latency(clock, true) && (!to.given || std::ranges::contains(to.clocks, clock))) {
        return false;
      }
    }
    for (const auto& [pin, delays] : out_.sink_latencies) {
      uneven.insert(clock_of_pin(pin));
    }
    return std::ranges::none_of(involved, [&](uint32_t c) { return network(c) && (clock_tree_ || out_.clocks[c].propagated || uneven.contains(c)); });
  }

  // set_max_delay: the paths it names may take that long from their launch edge. Between clocks it is the
  // relation of the two; from or to points it is a relation of those endpoints, for every group or for the
  // group of the start points. An output port without an output delay is an endpoint of such a path too.
  void path_delays() {
    const size_t n = sdc_.clocks.size();
    command_ = "set_max_delay";
    const bool latencies = clock_tree_ || !out_.sink_latencies.empty() || std::ranges::any_of(out_.clocks, [](const Clock& c) {
                             const auto given = [](float v) { return v != 0; };
                             return c.propagated || std::ranges::any_of(c.source_latency, given) || std::ranges::any_of(c.network_latency, given);
                           });
    bool ignoring = false;  // the current command leaves the latencies out
    const auto between = [&](uint32_t launch, uint32_t capture, float v) {
      if (setup_[launch * n + capture] != inf) {
        merge(between_[launch], capture, v, ignoring);
      }
    };
    const auto relate = [&](Relations& into, uint32_t pin, float v) {
      merge(into, pin, ignoring ? v - capture_latency(pin) : v, ignoring);
      if (netlist_.type_of(netlist_.cell_of(pin)) == Cell_types::output_port_type) {
        delay_ports_.insert(pin);
      }
    };
    // The output ports no clock checks: reached by a delay that names no end point. A pin of a memory has its clock.
    std::optional<std::vector<uint32_t>> open_outputs;
    const auto unclocked = [&]() -> const std::vector<uint32_t>& {
      if (!open_outputs) {
        open_outputs.emplace();
        for (const auto& port : netlist_.ports()) {
          if (const auto it = outs_.find(port.name); !port.input && !port.internal && (it == outs_.end() || !it->second.delay)) {
            open_outputs->push_back(netlist_.pin(port.cell, 0u));
          }
        }
      }
      return *open_outputs;
    };
    for (const auto& d : sdc_.max_delays) {
      std::vector<uint32_t> through;
      const auto from = starts(d.from, through);
      const auto to = ends(d.to);
      const float v = d.delay_ps;
      if (!through.empty()) {
        note("set_max_delay -from a pin that is not a start point (not modelled: the paths keep their clock relation)");
        continue;
      }
      if ((from.given && from.empty()) || (to.given && to.empty())) {
        continue;  // names nothing in this netlist
      }
      if (!from.given && !to.given) {
        note("set_max_delay without -from or -to (not modelled)");
        continue;
      }
      ignoring = d.ignore_latency && latencies && can_ignore_latency(from, to);
      if (d.ignore_latency && latencies && !ignoring) {
        // Every path keeps its deadline. That is no reason to stop a step for.
        note("set_max_delay -ignore_clock_latency on a propagated clock or with a latency of single pins or edges: the latency counts", out_.approximated);
      }
      ignores_ |= ignoring;
      if (!to.given) {
        for (const auto l : from.clocks) {
          for (uint32_t c = 0; c < n; ++c) {
            between(l, c, v);
          }
          for (const auto out : unclocked()) {
            relate(clock_relations_[l], out, v);
          }
        }
        for (const auto pin : from.pins) {
          merge(start_all_, pin, v, ignoring);
          for (const auto out : unclocked()) {
            relate(start_relations_[pin], out, v);
          }
        }
      } else if (!from.given) {
        for (const auto c : to.clocks) {
          for (uint32_t l = 0; l < n; ++l) {
            between(l, c, v);
          }
          merge(any_to_, c, v, ignoring);
        }
        for (const auto pin : to.pins) {
          relate(end_all_, pin, v);
        }
      } else {
        for (const auto l : from.clocks) {
          for (const auto c : to.clocks) {
            between(l, c, v);
          }
          for (const auto pin : to.pins) {
            relate(clock_relations_[l], pin, v);
          }
        }
        // From some start points to some end points: when nothing else reaches those end points the delay is
        // theirs for every group; otherwise the start points launch in a group of their own.
        std::unordered_set<uint32_t> behind;
        if (!from.pins.empty() && to.clocks.empty() && starts_behind(to.pins, behind)
            && std::ranges::all_of(behind, [&](uint32_t s) { return std::ranges::find(from.pins, s) != from.pins.end(); })) {
          for (const auto pin : to.pins) {
            relate(end_all_, pin, v);
          }
          continue;
        }
        for (const auto pin : from.pins) {
          for (const auto end : to.pins) {
            relate(start_relations_[pin], end, v);
          }
          for (const auto c : to.clocks) {
            merge(start_clocks_[pin], c, v, ignoring);
          }
          start_relations_[pin];
        }
      }
    }
    command_ = "set_false_path";
  }

  void groups() {
    const size_t n = sdc_.clocks.size();
    std::map<Launch, uint32_t> ids;
    std::vector<Launch> launches;
    bool overflow = false;
    const auto id_of = [&](Launch launch, uint32_t fallback) {
      if (const auto it = ids.find(launch); it != ids.end()) {
        return it->second;
      }
      if (launches.size() >= 32) {
        overflow = true;
        return fallback;
      }
      const auto id = static_cast<uint32_t>(launches.size());
      ids.emplace(launch, id);
      launches.push_back(std::move(launch));
      return id;
    };
    // The starts of a clock, whose arrivals have `late` ps of its latency.
    const auto of_clock = [&](uint32_t l, float late) {
      Launch launch;
      launch.origin.ignoring = ignores_ ? late : 0.f;
      if (physical_clocks_) {
        launch.nominal.assign(nominal_.begin() + l * n, nominal_.begin() + (l + 1) * n);
      }
      launch.setup.assign(setup_.begin() + static_cast<long>(l * n), setup_.begin() + static_cast<long>((l + 1) * n));
      launch.fixed_setup.assign(n, 0);
      if (const auto it = between_.find(l); it != between_.end()) {
        for (const auto& [c, relation] : it->second) {
          launch.replace(c, relation, latency(c, true));
        }
      }
      launch.hold.assign(hold_.begin() + static_cast<long>(l * n), hold_.begin() + static_cast<long>((l + 1) * n));
      if (const auto it = clock_relations_.find(l); it != clock_relations_.end()) {
        for (const auto& [end, relation] : it->second) {
          launch.relations.emplace_back(end, launch.limit(relation));
        }
      }
      return launch;
    };
    // A clock with a network launches the flip-flops it reaches. A virtual clock, or one made on an output port
    // (a forwarded clock), launches only the input ports whose delay names it: its group is made then.
    for (uint32_t l = 0; l < n; ++l) {
      if (network(l) || physical_clocks_) {
        out_.clocks[l].group = id_of(of_clock(l, latency(l, false)), 0);
      }
    }
    // A port without an input delay launches against every capture clock as that clock itself would, and so does the read
    // data of a memory. The deadlines of such a port count no latency.
    const auto any = [&](float late, bool port) {
      Launch launch;
      launch.origin = {port && !sdc_.max_delays.empty() ? late : 0.f, ignores_ ? late : 0.f};
      for (uint32_t c = 0; c < n; ++c) {
        const auto period = static_cast<float>(sdc_.clocks[c].period_ps);
        const float edge = physical_clocks_ ? nominal_[(c % physical_clocks_) * n + c] : period;
        if (physical_clocks_) {
          launch.nominal.push_back(edge);
        }
        launch.setup.push_back(edge);
        launch.fixed_setup.push_back(0);
        if (const auto given = any_to_.find(c); given != any_to_.end()) {
          launch.replace(c, given->second, latency(c, true));
        }
        launch.hold.push_back(launch.setup.back() == inf ? inf : edge - period);
      }
      return launch;
    };

    // Each analysis and data transition keeps its last matching input delay.
    struct Input {
      std::array<float, 2> late{-inf, -inf}, early{inf, inf};
      std::optional<float> slew;
      std::string clock;
      float latency = 0;  // in the late arrivals
      const Sdc::Drive* drive = nullptr;
      bool delayed = false, two_clocks = false;
    };
    std::map<std::string, Input> inputs;
    for (const auto& d : sdc_.delays) {
      if (!d.input) {
        continue;
      }
      const auto port = ports_.find(d.port.name);
      if (port == ports_.end()) {
        missing(d.port, "set_input_delay");
        continue;
      }
      if (!port->second->input) {
        continue;  // [all_inputs] of another direction: nothing to launch
      }
      auto& in = inputs[d.port.name];
      if (in.delayed && in.clock != d.clock) {
        in.two_clocks = true;
      }
      in.clock = d.clock;
      in.delayed = true;
      in.latency = d.max ? port_latency(d, false) : in.latency;
      for (unsigned t = 0; t < 2; ++t) {
        if (d.transitions[t] && d.max) {
          in.late[t] = d.delay_ps + port_latency(d, false);
        }
        if (d.transitions[t] && d.min) {
          in.early[t] = d.delay_ps + port_latency(d, true);
        }
      }
    }
    for (const auto& t : sdc_.transitions) {
      if (const auto port = ports_.find(t.port.name); port != ports_.end() && port->second->input) {
        inputs[t.port.name].slew = t.slew_ps;
      }
    }
    for (const auto& drive : sdc_.drives) {
      if (const auto port = ports_.find(drive.port.name); port != ports_.end() && port->second->input) {
        inputs[drive.port.name].drive = &drive;
      }
    }
    // A start without an input delay launches with the explicit latency of a clock, as the check of an end without
    // an output delay has it (complete_constraints): of its memory for read data, of the first clock for a port.
    const auto launch_latency = [&](const Port& port, bool early) {
      return port.internal ? out_.clocks[clock_at(port.clock)].latency(early ? 0 : 2, clock_tree_) : latency(0, early);
    };
    if (n != 0) {
      for (const auto& port : netlist_.ports()) {
        if (port.input && (launch_latency(port, false) != 0 || launch_latency(port, true) != 0)) {
          inputs[port.name];
        }
      }
    }
    const auto apply_start = [&](uint32_t pin, Launch launch) {
      if (const auto it = start_all_.find(pin); it != start_all_.end()) {
        for (uint32_t c = 0; c < n; ++c) {
          if (launch.setup[c] != inf) {
            launch.replace(c, it->second, latency(c, true));
          }
        }
      }
      if (const auto it = start_clocks_.find(pin); it != start_clocks_.end()) {
        for (const auto& [c, relation] : it->second) {
          if (launch.setup[c] != inf) {
            launch.replace(c, relation, latency(c, true));
          }
          if (launch.limit(relation) == inf) {
            launch.hold[c] = inf;
          }
        }
      }
      if (const auto it = start_relations_.find(pin); it != start_relations_.end() && !it->second.empty()) {
        std::map<uint32_t, float> merged(launch.relations.begin(), launch.relations.end());
        for (const auto& [end, relation] : it->second) {
          const auto v = launch.limit(relation);
          auto& slot = merged.emplace(end, v).first->second;
          slot = tighter(slot, v);
        }
        launch.relations.assign(merged.begin(), merged.end());
      }
      return launch;
    };
    std::set<uint32_t> starts;
    for (const auto& entry : start_relations_) {
      starts.insert(entry.first);
    }
    for (const auto& entry : start_all_) {
      starts.insert(entry.first);
    }
    for (auto pin : starts) {
      if (netlist_.type_of(netlist_.cell_of(pin)) == Cell_types::input_port_type) {
        inputs[netlist_.ports()[port_index(pin)].name];
        continue;
      }
      auto& groups = out_.register_groups[pin];
      for (uint32_t clock = 0; clock < n; ++clock) {
        groups.push_back(id_of(apply_start(pin, of_clock(clock, latency(clock, false))), out_.clocks[clock].group));
      }
    }
    for (const auto& [name, in] : inputs) {
      const auto& port = *ports_.at(name);
      const auto pin = netlist_.pin(port.cell, 0u);
      const bool clock_source = clock_sources_.contains(pin);
      if (clock_source && !in.slew && !in.drive) {
        continue;
      }
      if (in.two_clocks) {
        note(std::format("set_input_delay: port '{}' has delays against more than one clock (the last one is used)", name));
      }
      Input_delay entry;
      entry.port = name;
      entry.clock = in.clock;
      if (in.delayed && !clock_source) {
        const float late = std::ranges::max(in.late), early = std::ranges::min(in.early);
        entry.late = late != -inf;
        entry.early = early != inf;
        entry.delay_ps = entry.late ? late : early;
        entry.early_delay_ps = entry.early ? early : 0.f;
        entry.early_set = entry.early && entry.late && early != late;
        if (in.late[0] != in.late[1] || in.early[0] != in.early[1]) {
          entry.edge_delays_ps = {in.early[0], in.early[1], in.late[0], in.late[1]};
        }
      } else if (!clock_source && n != 0) {
        entry.delay_ps = launch_latency(port, false);
        entry.early_delay_ps = launch_latency(port, true);
        entry.early_set = entry.early_delay_ps != entry.delay_ps;
      }
      entry.slew_ps = in.slew.value_or(out_.default_input_slew_ps);
      if (in.drive != nullptr) {
        const auto type = types_.find(in.drive->cell);
        uint32_t local = no_index;
        if (type != no_index) {
          for (uint32_t i = 0; i < types_.type(type).pin_count && local == no_index; ++i) {
            const auto& pin_type = types_.pin(type, i);
            if (in.drive->pin.empty() ? pin_type.direction == Direction::output : pin_type.name == in.drive->pin) {
              local = i;
            }
          }
        }
        if (type == no_index) {
          note(std::format("set_driving_cell: cell '{}' is not in the library (the ports are driven ideally)", in.drive->cell));
        } else if (local == no_index) {
          note(std::format("set_driving_cell: cell '{}' has no pin '{}' (the ports are driven ideally)", in.drive->cell, in.drive->pin));
        } else {
          entry.drive_type = type;
          entry.drive_pin = local;
          entry.slew_ps = in.drive->input_slew_ps;
        }
      }
      if (clock_source) {
        // The clock edge uses this port's electrical drive. It has no input
        // data delay or data launch group, even for set_input_delay [all_inputs].
        entry.delay_ps = entry.early_delay_ps = 0;
        entry.early = entry.late = false;
        out_.inputs.push_back(std::move(entry));
        continue;
      }
      // The launch group: the port's clock, less what its own exceptions remove.
      const auto clock = in.clock.empty() ? (in.delayed && n != 0 ? 0u : no_index) : clock_of(in.clock);
      Launch launch = clock == no_index ? any(in.delayed ? 0.f : entry.delay_ps, !port.internal) : of_clock(clock, in.latency);
      entry.group = id_of(apply_start(pin, std::move(launch)), clock == no_index ? 0 : out_.clocks[clock].group);
      out_.inputs.push_back(std::move(entry));
    }
    // A clock without a network has the group its input ports made, if any.
    for (uint32_t l = 0; l < n; ++l) {
      if (const auto it = ids.find(of_clock(l, latency(l, false))); it != ids.end()) {
        out_.clocks[l].group = it->second;
      }
    }
    // Only a port that has no entry needs the default group.
    size_t plain_inputs = 0;
    for (const auto& port : netlist_.ports()) {
      plain_inputs += port.input && !clock_sources_.contains(netlist_.pin(port.cell, 0u)) && !inputs.contains(port.name);
    }
    if (plain_inputs != 0) {
      out_.default_input_group = id_of(any(0, true), 0);
    }
    if (overflow) {
      note("more than 32 launch groups: the false paths of some start points are not modelled");
    }
    out_.groups = static_cast<uint32_t>(std::max<size_t>(1, launches.size()));
    if (n == 0) {
      out_.default_input_group = 0;
      return;
    }
    if (physical_clocks_) {
      out_.nominal_edges_ps.assign(out_.groups * n, 0.f);
    }
    out_.setup_relation_ps.assign(out_.groups * n, 0.f);
    out_.hold_relation_ps.assign(out_.groups * n, 0.f);
    for (size_t g = 0; g < launches.size(); ++g) {
      if (physical_clocks_) {
        std::ranges::copy(launches[g].nominal, out_.nominal_edges_ps.begin() + g * n);
      }
      std::copy(launches[g].setup.begin(), launches[g].setup.end(), out_.setup_relation_ps.begin() + static_cast<long>(g * n));
      if (std::ranges::contains(launches[g].fixed_setup, 1)) {
        out_.fixed_setup.resize(out_.groups * n);
        std::ranges::copy(launches[g].fixed_setup, out_.fixed_setup.begin() + g * n);
      }
      std::copy(launches[g].hold.begin(), launches[g].hold.end(), out_.hold_relation_ps.begin() + static_cast<long>(g * n));
      for (const auto& [pin, v] : launches[g].relations) {
        out_.endpoint_relations.push_back({pin, static_cast<uint32_t>(g), v});
      }
    }
    // complete_constraints gives an output without a delay the latency of the first clock, which a deadline does not count.
    if (const float given = latency(0, true); given != 0) {
      for (const auto& port : netlist_.ports()) {
        const auto pin = netlist_.pin(port.cell, 0u);
        const auto out = outs_.find(port.name);
        if (port.input || port.internal || delay_ports_.contains(pin) || (out != outs_.end() && (out->second.delay || out->second.min_delay))) {
          continue;
        }
        for (size_t g = 0; g < launches.size(); ++g) {
          if (launches[g].open != inf) {
            out_.endpoint_relations.push_back({pin, static_cast<uint32_t>(g), launches[g].open - given});
          }
        }
      }
    }
    const bool alike = std::ranges::all_of(launches, [](const Launch& launch) { return launch.origin == Relation{0, 0}; });
    for (const auto& [pin, relation] : end_all_) {
      if (alike) {
        out_.endpoint_relations.push_back({pin, no_index, Launch{}.limit(relation)});
        continue;
      }
      for (size_t g = 0; g < launches.size(); ++g) {
        out_.endpoint_relations.push_back({pin, static_cast<uint32_t>(g), launches[g].limit(relation)});
      }
    }
  }

  [[nodiscard]] size_t port_index(uint32_t pin) const {
    const auto cell = netlist_.cell_of(pin);
    for (size_t i = 0; i < netlist_.ports().size(); ++i) {
      if (netlist_.ports()[i].cell == cell) {
        return i;
      }
    }
    return 0;
  }

  // The clock that reaches a driver, the first one where that is none.
  uint32_t clock_at(uint32_t driver) {
    const auto [at, fresh] = clock_at_.try_emplace(driver, 0);
    if (fresh && driver != no_index) {
      if (const auto found = clock_behind(out_.clocks, netlist_, driver); found != no_index) {
        at->second = physical_clocks_ ? static_cast<uint32_t>(found % physical_clocks_) : found;
      }
    }
    return at->second;
  }
  // The clock at a clock pin, and the one that captures at a data pin of a register (no_index: at a port).
  uint32_t clock_of_pin(uint32_t pin) {
    const auto net = netlist_.net_of(pin);
    return clock_at(net == no_index ? no_index : netlist_.driver_of(net));
  }
  uint32_t capture_clock(uint32_t pin) {
    const auto cell = netlist_.cell_of(pin);
    for (const auto& arc : types_.arcs_into(netlist_.type_of(cell), netlist_.local_of(pin))) {
      if (arc.kind == Arc_kind::setup) {
        return clock_of_pin(netlist_.pin(cell, static_cast<uint32_t>(arc.from)));
      }
    }
    return no_index;
  }
  // The clock latency in the requirement of an endpoint: of its register, or in the delay of an output port.
  float capture_latency(uint32_t pin) {
    const auto [at, fresh] = capture_latency_.try_emplace(pin, 0.f);
    if (fresh) {
      if (const auto clock = capture_clock(pin); clock != no_index) {
        at->second = latency(clock, true);
      } else if (netlist_.type_of(netlist_.cell_of(pin)) == Cell_types::output_port_type) {
        const auto out = outs_.find(netlist_.ports()[port_index(pin)].name);
        at->second = out == outs_.end() ? 0.f : out->second.latency;
      }
    }
    return at->second;
  }
  // Whether a clock has a network. A virtual clock has none, nor one made on an output port.
  [[nodiscard]] bool network(uint32_t clock) const {
    return std::ranges::any_of(out_.clocks[clock].source_pins,
                               [&](uint32_t pin) { return netlist_.type_of(netlist_.cell_of(pin)) != Cell_types::output_port_type; });
  }
  // The explicit latency of a clock edge: the rising one, or the falling one that a companion clock stands for.
  [[nodiscard]] float latency(uint32_t clock, bool early) const {
    const auto edge = (early ? 0 : 2) + (physical_clocks_ && clock >= physical_clocks_);
    return out_.clocks[clock].source_latency[edge] + out_.clocks[clock].network_latency[edge];
  }

  // Resolve after reading every command. Ports reference the specified edge,
  // including explicit latency, independently of clock tree propagation.
  float port_latency(const Sdc::Delay& delay, bool early) const {
    const auto id = delay.clock.empty() ? 0u : clock_of(delay.clock);
    if (id >= sdc_.clocks.size()) {
      return 0;
    }
    const auto& clock = out_.clocks[id];
    const auto edge = (early ? 0 : 2) + delay.falling_clock;
    return (delay.source_included ? 0 : clock.source_latency[edge]) + (delay.network_included ? 0 : clock.network_latency[edge]);
  }

  void outputs() {
    for (const auto& d : sdc_.delays) {
      if (d.input) {
        continue;
      }
      const auto port = ports_.find(d.port.name);
      if (port == ports_.end()) {
        missing(d.port, "set_output_delay");
        continue;
      }
      if (port->second->input) {
        continue;
      }
      auto& o = outs_[d.port.name];
      if (d.max) {
        o.latency = port_latency(d, true);
        o.delay = d.delay_ps - o.latency;
        o.clock = d.clock;
      }
      if (d.min) {
        o.min_delay = d.delay_ps - port_latency(d, false);
        o.min_clock = d.clock;
      }
    }
    for (const auto& l : sdc_.loads) {
      const auto port = ports_.find(l.port.name);
      if (port == ports_.end()) {
        missing(l.port, "set_load");
      } else if (port->second->input) {
        input_load_ = true;
      } else {
        outs_[l.port.name].load = l.load_ff;
      }
    }
    if (input_load_) {
      note("set_load on an input port (not modelled)");
    }
  }

  void emit_outputs() {
    // An output port a set_max_delay reaches is an endpoint without an output delay too.
    for (const auto pin : delay_ports_) {
      outs_[netlist_.ports()[port_index(pin)].name].path_delay = true;
    }
    for (const auto& [name, o] : outs_) {
      Output_delay entry{
          name, o.delay ? o.clock : o.min_clock, o.delay.value_or(0.f), o.load.value_or(0.f), o.delay.has_value() || o.path_delay, o.delay.has_value()};
      entry.min_delay_ps = o.min_delay;
      entry.min_clock = o.min_clock;
      out_.outputs.push_back(std::move(entry));
    }
  }

  static constexpr size_t cone_limit = 200'000;

  size_t physical_clocks_;
  const bool clock_tree_;  // see resolve
  std::vector<float> nominal_;
  const Sdc& sdc_;
  const Netlist& netlist_;
  const Cell_types& types_;
  const Design_names* names_;
  Constraints out_;
  std::set<std::string> noted_;
  std::unordered_map<std::string_view, const Port*> ports_;
  std::unordered_set<uint32_t> clock_sources_;
  std::unordered_map<uint32_t, uint32_t> clock_at_;      // driver -> clock
  std::unordered_map<uint32_t, float> capture_latency_;  // endpoint
  std::vector<float> setup_, hold_;                      // [launch clock][capture clock]
  std::map<uint32_t, Relations> between_;                // launch clock: capture clock: what a set_max_delay puts in place of setup_
  bool ignores_ = false;                                 // some set_max_delay ignores the latency of the clocks
  Relations any_to_;                                     // capture clock: the relation for every start
  // Endpoints with a relation of their own: for a launch clock, for an input port, for every start.
  std::map<uint32_t, Relations> clock_relations_, start_relations_;
  Relations end_all_;
  std::map<uint32_t, Relations> start_clocks_;  // input port: capture clock: relation
  Relations start_all_;                         // input port: its delay to every endpoint
  struct Output {
    std::optional<float> delay, min_delay, load;
    float latency = 0;  // in `delay`
    std::string clock, min_clock;
    bool path_delay = false;
  };
  std::map<std::string, Output> outs_;
  std::set<uint32_t> delay_ports_;  // output ports a set_max_delay reaches
  std::string command_ = "set_false_path";
  bool input_load_ = false;
};

// Give the existing relation solver both edge phases. The companion takes part in
// launch-group equivalence and SDC exceptions, but owns no physical clock pins.
Constraints resolve_phases(const Sdc& sdc, const Netlist& netlist, const Design_names* names, bool clock_tree) {
  if (sdc.clocks.empty() || (!netlist.has_falling_clock() && !std::ranges::any_of(sdc.delays, &Sdc::Delay::falling_clock))) {
    return Resolver(sdc, netlist, names, clock_tree).run();
  }
  Sdc expanded = sdc;
  std::set<std::string> used;
  std::map<std::string, std::string> falling;
  for (const auto& clock : sdc.clocks) {
    used.insert(clock.name);
  }
  for (const auto& clock : sdc.clocks) {
    auto companion = clock;
    companion.name += "/fall";
    while (!used.insert(companion.name).second) {
      companion.name += "/fall";
    }
    falling.emplace(clock.name, companion.name);
    companion.rise_ps = clock.fall_ps;
    companion.generated = false;
    expanded.clocks.push_back(std::move(companion));
  }
  const auto expand = [&](auto& objects) {
    const auto count = objects.size();
    for (size_t i = 0; i < count; ++i) {
      if (objects[i].kind == Kind::clock && falling.contains(objects[i].name)) {
        objects.push_back({Kind::clock, falling.at(objects[i].name)});
      }
    }
  };
  const auto expand_paths = [&](auto& paths) {
    for (auto& path : paths) {
      expand(path.from);
      expand(path.to);
    }
  };
  expand_paths(expanded.false_paths);
  expand_paths(expanded.max_delays);
  expand_paths(expanded.clock_exceptions);
  for (auto& sets : expanded.clock_groups) {
    for (auto& group : sets.groups) {
      const auto count = group.size();
      for (size_t i = 0; i < count; ++i) {
        if (falling.contains(group[i])) {
          group.push_back(falling.at(group[i]));
        }
      }
    }
  }
  for (auto& delay : expanded.delays) {
    if (delay.falling_clock) {
      const auto it = falling.find(delay.clock.empty() ? sdc.clocks.front().name : delay.clock);
      if (it != falling.end()) {
        delay.clock = it->second;
      }
    }
  }
  auto out = Resolver(expanded, netlist, names, clock_tree, sdc.clocks.size()).run();
  for (size_t c = sdc.clocks.size(); c < out.clocks.size(); ++c) {
    out.falling_clocks.push_back(static_cast<uint32_t>(c));
    out.clocks[c].source_pins.clear();
  }
  return out;
}

}  // namespace

uint32_t clock_behind(const std::vector<Clock>& clocks, const Netlist& netlist, uint32_t driver) {
  const auto& types = netlist.types();
  std::unordered_map<uint32_t, uint32_t> sources;
  for (uint32_t clock = 0; clock < clocks.size(); ++clock) {
    for (const auto pin : clocks[clock].source_pins) {
      sources[pin] = clock;  // the last clock made on a pin owns it
    }
  }
  uint32_t found = no_index;
  std::vector<uint32_t> work{driver};
  std::unordered_set<uint32_t> seen{driver};
  while (!work.empty()) {
    const auto pin = work.back();
    work.pop_back();
    if (const auto source = sources.find(pin); source != sources.end()) {
      found = std::min(found, source->second);
      continue;
    }
    const auto cell = netlist.cell_of(pin);
    const auto type = netlist.type_of(cell);
    for (const auto& arc : types.arcs_into(type, netlist.local_of(pin))) {
      const auto from = netlist.pin(cell, static_cast<uint32_t>(arc.from));
      const auto net = netlist.net_of(from);
      if (arc.kind == Arc_kind::combinational && net != no_index && (!types.type(type).clock_gate || netlist.pin_type(from).clock)
          && seen.insert(netlist.driver_of(net)).second) {
        work.push_back(netlist.driver_of(net));
      }
    }
  }
  return found;
}

void Netlist_design::ports(const std::function<void(std::string_view, bool)>& visit) const {
  for (const auto& port : netlist_.ports()) {
    if (!port.internal) {  // a pin of a memory is no port of the top
      visit(port.name, port.input);
    }
  }
}

void Netlist_design::pins(const std::function<void(std::string_view, std::string_view)>& visit) const {
  if (names_ == nullptr) {
    return;
  }
  const auto& types = netlist_.types();
  names_->cells([&](std::string_view name, uint32_t cell) {
    const auto type = netlist_.type_of(cell);
    for (uint32_t local = 0; local < types.type(type).pin_count; ++local) {
      visit(name, types.pin(type, local).name);
    }
  });
}

bool Netlist_design::has_pin(std::string_view instance, std::string_view pin) const {
  if (names_ == nullptr) {
    return false;
  }
  const auto cell = names_->cell(instance);
  return cell != no_index && netlist_.pin(cell, pin) != no_index;
}

void Netlist_design::nets(const std::function<void(std::string_view)>& visit) const {
  for (const auto& port : netlist_.ports()) {
    visit(port.name);
  }
  if (names_ != nullptr) {
    names_->nets([&](std::string_view name, uint32_t) { visit(name); });
  }
}

bool Netlist_design::has_net(std::string_view name) const {
  for (const auto& port : netlist_.ports()) {
    if (port.name == name) {
      return true;
    }
  }
  return names_ != nullptr && names_->net_driver(name) != no_index;
}

void Netlist_design::cells(const std::function<void(std::string_view)>& visit) const {
  if (names_ != nullptr) {
    names_->cells([&](std::string_view name, uint32_t) { visit(name); });
  }
}

bool Netlist_design::has_cell(std::string_view name) const { return names_ != nullptr && names_->cell(name) != no_index; }

Constraints resolve(const Sdc& sdc, const Netlist& netlist, const Design_names* names, bool clock_tree) {
  if (sdc.clocks.empty() && !sdc.max_delays.empty()) {
    // A block constrained by set_max_delay alone has no clock to report its endpoints under: a virtual one,
    // named after the command, with the longest of the delays as its period.
    Sdc with = sdc;
    Sdc::Clock clock;
    clock.name = "set_max_delay";
    for (const auto& d : sdc.max_delays) {
      clock.period_ps = std::max<double>(clock.period_ps, d.delay_ps);
    }
    clock.period_ps = clock.period_ps > 0 ? clock.period_ps : 1.0;
    clock.fall_ps = clock.period_ps / 2;
    with.clocks.push_back(std::move(clock));
    return resolve_phases(with, netlist, names, clock_tree);
  }
  return resolve_phases(sdc, netlist, names, clock_tree);
}

void separate_port_paths(Constraints& constraints, const Netlist& netlist) {
  complete_clock_phases(constraints, netlist);
  const size_t n = constraints.clocks.size();
  if (!n || constraints.port_groups) {
    return;
  }
  // Resolution merges starts with identical exception rows. Duplicate only
  // those rows shared by input ports and state, preserving every exception.
  std::set<uint32_t> state, inputs;
  std::unordered_set<uint32_t> sources;
  for (const auto& clock : constraints.clocks) {
    sources.insert(clock.source_pins.begin(), clock.source_pins.end());
    if (!clock.source_pins.empty() || !clock.port.empty() || !constraints.falling_clocks.empty()) {
      state.insert(clock.group);
    }
  }
  for (const auto& [pin, groups] : constraints.register_groups) {
    state.insert(groups.begin(), groups.end());
  }
  std::unordered_map<std::string_view, uint32_t> given;
  for (const auto& in : constraints.inputs) {
    given.emplace(in.port, in.group);
  }
  std::unordered_set<std::string_view> internal;
  std::vector<std::string_view> plain;
  for (const auto& port : netlist.ports()) {
    if (port.input && !sources.contains(netlist.pin(port.cell, 0))) {
      const auto it = given.find(port.name);
      const auto group = it == given.end() ? constraints.default_input_group : it->second;
      if (port.internal) {
        state.insert(group);
        internal.insert(port.name);
      } else {
        inputs.insert(group);
        if (it == given.end()) {
          plain.push_back(port.name);
        }
      }
    }
  }
  for (auto group : inputs) {
    if (state.contains(group)) {
      if (constraints.groups == 32) {
        constraints.unsupported.emplace_back("more than 32 launch groups separating input and register paths");
        return;
      }
      const auto copy = constraints.groups++;
      const auto duplicate = [=](auto& rows) {
        if (!rows.empty()) {
          rows.resize((copy + 1) * n);
          std::copy_n(rows.begin() + group * n, n, rows.begin() + copy * n);
        }
      };
      duplicate(constraints.setup_relation_ps);
      duplicate(constraints.fixed_setup);
      duplicate(constraints.hold_relation_ps);
      duplicate(constraints.nominal_edges_ps);
      const auto count = constraints.endpoint_relations.size();
      for (size_t i = 0; i < count; ++i) {
        auto relation = constraints.endpoint_relations[i];
        if (relation.group == group) {
          relation.group = copy;
          constraints.endpoint_relations.push_back(relation);
        }
      }
      if (constraints.default_input_group == group) {
        if (internal.empty()) {
          constraints.default_input_group = copy;
        } else {
          // An internal memory read keeps its state launch even when it shares
          // the default delay row with primary inputs.
          for (auto name : plain) {
            constraints.inputs.push_back({std::string(name), {}, 0, constraints.default_input_slew_ps, copy});
          }
        }
      }
      for (auto& input : constraints.inputs) {
        if (input.group == group && !internal.contains(input.port)) {
          input.group = copy;
        }
      }
      group = copy;
    }
    constraints.port_groups |= 1u << group;
  }
}

// The generated key is never the name of another clock, even for an escaped identifier.
std::string port_period_key(std::string_view name, const std::vector<Clock>& clocks) {
  auto key = std::format("{} [ports]", name);
  while (std::ranges::contains(clocks, key, &Clock::name)) {
    key += '+';
  }
  return key;
}

void set_setup_periods(Constraints& constraints, const Clock_periods& periods) {
  if (periods.empty()) {
    return;
  }
  const auto n = constraints.clocks.size();
  std::vector<float> factor(n, 1), ports(n);
  bool split = false;
  for (size_t c = 0; c < n; ++c) {
    const auto& clock = constraints.clocks[c];
    if (const auto it = periods.find(clock.name); it != periods.end() && clock.period_ps > 0) {
      factor[c] = it->second / clock.period_ps;
    }
    ports[c] = clock.period_ps * factor[c];
    if (auto at = periods.find(port_period_key(clock.name, constraints.clocks)); at != periods.end()) {
      split |= ports[c] != at->second;
      ports[c] = at->second;
    }
  }
  for (size_t c = 0; c < constraints.falling_clocks.size(); ++c) {
    factor[constraints.falling_clocks[c]] = factor[c];  // both edges of a clock move together
    ports[constraints.falling_clocks[c]] = ports[c];
  }
  if (split) {
    constraints.port_period_ps = std::move(ports);
  }
  for (size_t c = 0; c < n; ++c) {
    constraints.clocks[c].period_ps *= factor[c];
    if (auto& high = constraints.clocks[c].high_ps) {
      *high *= factor[c];
    }
  }
  for (size_t i = 0; i < constraints.setup_relation_ps.size(); ++i) {
    if (constraints.fixed_setup.empty() || !constraints.fixed_setup.at(i)) {
      constraints.setup_relation_ps[i] *= factor[i % n];
    }
  }
  for (size_t i = 0; i < constraints.nominal_edges_ps.size(); ++i) {
    constraints.nominal_edges_ps[i] *= factor[i % n];
  }
}

std::vector<float> shortest_periods(std::vector<float> first, const std::function<std::vector<float>(std::span<const float>)>& needed) {
  constexpr int kQuestions = 12;
  constexpr float kClose = 0.002F;  // of the period
  const auto n = first.size();
  // Per clock, the longest period that failed and the shortest that passed.
  std::vector<float> failed(n, 0), passed(n, std::numeric_limits<float>::infinity()), asked = std::move(first), last(n, 0);
  for (int question = 0; question < kQuestions; ++question) {
    last = needed(asked);
    bool settled = true;
    for (size_t c = 0; c < n; ++c) {
      if (!(last[c] > 0)) {
        continue;
      }
      const float now = asked[c], next = last[c];
      next > now ? failed[c] = std::max(failed[c], now) : passed[c] = std::min(passed[c], now);
      const bool bracketed = std::isfinite(passed[c]);
      if (std::abs(next - now) <= kClose * now || (bracketed && passed[c] - failed[c] <= kClose * passed[c])) {
        continue;
      }
      settled = false;
      const bool closer = next > failed[c] && next < passed[c];
      asked[c] = closer ? next : bracketed ? (failed[c] + passed[c]) / 2 : 2 * now;
    }
    if (settled) {
      break;
    }
  }
  for (size_t c = 0; c < n; ++c) {
    last[c] = last[c] > 0 && std::isfinite(passed[c]) ? std::min(passed[c], std::max(last[c], failed[c])) : last[c];
  }
  return last;
}

void complete_clock_phases(Constraints& constraints, const Netlist& netlist) {
  // Use the same phases as the file reader, including a programmatic
  // waveform when supplied. The default high time is half a period.
  if (constraints.falling_clocks.empty() && !constraints.clocks.empty() && netlist.has_falling_clock()) {
    if (constraints.groups == 1 && constraints.setup_relation_ps.empty() && constraints.hold_relation_ps.empty()) {
      Sdc source;
      for (const auto& clock : constraints.clocks) {
        Sdc::Clock c;
        c.name = clock.name;
        c.period_ps = clock.period_ps;
        c.fall_ps = clock.high_ps.value_or(clock.period_ps / 2);
        if (!clock.port.empty()) {
          c.sources.push_back({Sdc_object::Kind::port, clock.port});
        }
        source.clocks.push_back(std::move(c));
      }
      auto edges = resolve(source, netlist);
      for (size_t c = 0; c < source.clocks.size(); ++c) {
        constraints.clocks[c].group = edges.clocks[c].group;
        auto shadow = constraints.clocks[c];
        shadow.name = edges.clocks[edges.falling_clocks[c]].name;
        shadow.group = edges.clocks[edges.falling_clocks[c]].group;
        shadow.source_pins.clear();
        shadow.port.clear();
        shadow.master = no_index;
        constraints.clocks.push_back(std::move(shadow));
      }
      constraints.falling_clocks = std::move(edges.falling_clocks);
      constraints.nominal_edges_ps = std::move(edges.nominal_edges_ps);
      constraints.groups = edges.groups;
      constraints.default_input_group = edges.default_input_group;
      constraints.setup_relation_ps = std::move(edges.setup_relation_ps);
      constraints.hold_relation_ps = std::move(edges.hold_relation_ps);
      for (auto& input : constraints.inputs) {
        const auto clock = std::ranges::find(constraints.clocks, input.clock, &Clock::name);
        input.group = clock == constraints.clocks.end() ? constraints.clocks.front().group : clock->group;
      }
    } else {
      constraints.unsupported.emplace_back("falling clock phases missing from pre-resolved constraints");
    }
  }
}

}  // namespace livehd::timing::fast
