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

// The setup relation given for some endpoints: +inf for a false path, a delay for set_max_delay. A false path
// wins over a delay, and of two delays the smaller.
using Relations = std::map<uint32_t, float>;
void merge(Relations& into, uint32_t key, float value) {
  const auto [it, fresh] = into.emplace(key, value);
  if (!fresh) {
    it->second = value == inf || it->second == inf ? inf : std::min(it->second, value);
  }
}

// What a start point launches into: its relation to every capture clock, and the endpoints that have a relation
// of their own for it.
struct Launch {
  std::vector<float> setup, hold, nominal;
  std::vector<uint8_t> fixed_setup;
  std::vector<std::pair<uint32_t, float>> relations;
  auto operator<=>(const Launch&) const = default;
};

class Resolver {
public:
  Resolver(const Sdc& sdc, const Netlist& netlist, const Design_names* names, size_t physical_clocks = 0)
      : physical_clocks_(physical_clocks), sdc_(sdc), netlist_(netlist), types_(netlist.types()), names_(names) {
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
  void note(std::string text) {
    if (noted_.insert(text).second) {
      out_.unsupported.push_back(std::move(text));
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

  void clocks() {
    for (const auto& clock : sdc_.clocks) {
      Clock c{clock.name, "", static_cast<float>(clock.period_ps), clock.uncertainty_ps.value_or(0.f), clock.slew_ps.value_or(0.f), {}, 0};
      c.propagated = clock.propagated;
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

  // set_max_delay: the paths it names may take that long from their launch edge. Between clocks it is the
  // relation of the two; from or to points it is a relation of those endpoints, for every group or for the
  // group of the start points. An output port without an output delay is an endpoint of such a path too.
  void path_delays() {
    const size_t n = sdc_.clocks.size();
    command_ = "set_max_delay";
    delayed_.assign(n * n, 0);
    const auto between = [&](size_t launch, size_t capture, float v) {
      auto& relation = setup_[launch * n + capture];
      if (relation != inf) {
        relation = delayed_[launch * n + capture] ? std::min(relation, v) : v;
        delayed_[launch * n + capture] = 1;
      }
    };
    const auto relate = [&](Relations& into, uint32_t pin, float v) {
      merge(into, pin, v);
      if (netlist_.type_of(netlist_.cell_of(pin)) == Cell_types::output_port_type) {
        delay_ports_.insert(pin);
      }
    };
    // The output ports no clock checks: reached by a delay that names no end point.
    std::optional<std::vector<uint32_t>> open_outputs;
    const auto unclocked = [&]() -> const std::vector<uint32_t>& {
      if (!open_outputs) {
        open_outputs.emplace();
        for (const auto& port : netlist_.ports()) {
          if (const auto it = outs_.find(port.name); !port.input && (it == outs_.end() || !it->second.delay)) {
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
      if (!to.given) {
        for (const auto l : from.clocks) {
          for (size_t c = 0; c < n; ++c) {
            between(l, c, v);
          }
          for (const auto out : unclocked()) {
            relate(clock_relations_[l], out, v);
          }
        }
        for (const auto pin : from.pins) {
          merge(start_all_, pin, v);
          for (const auto out : unclocked()) {
            relate(start_relations_[pin], out, v);
          }
        }
      } else if (!from.given) {
        for (const auto c : to.clocks) {
          for (size_t l = 0; l < n; ++l) {
            between(l, c, v);
          }
          merge(any_to_, c, v);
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
            merge(start_clocks_[pin], c, v);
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
    const auto of_clock = [&](size_t l) {
      Launch launch;
      if (physical_clocks_) {
        launch.nominal.assign(nominal_.begin() + l * n, nominal_.begin() + (l + 1) * n);
      }
      launch.setup.assign(setup_.begin() + static_cast<long>(l * n), setup_.begin() + static_cast<long>((l + 1) * n));
      launch.fixed_setup.assign(delayed_.begin() + l * n, delayed_.begin() + (l + 1) * n);
      launch.hold.assign(hold_.begin() + static_cast<long>(l * n), hold_.begin() + static_cast<long>((l + 1) * n));
      if (const auto it = clock_relations_.find(static_cast<uint32_t>(l)); it != clock_relations_.end()) {
        launch.relations.assign(it->second.begin(), it->second.end());
      }
      return launch;
    };
    // A clock with a network launches the flip-flops it reaches. A virtual clock, or one made on an output port
    // (a forwarded clock), launches only the input ports whose delay names it: its group is made then.
    for (size_t l = 0; l < n; ++l) {
      const bool network = std::ranges::any_of(out_.clocks[l].source_pins,
                                               [&](uint32_t pin) { return netlist_.type_of(netlist_.cell_of(pin)) != Cell_types::output_port_type; });
      if (network || physical_clocks_) {
        out_.clocks[l].group = id_of(of_clock(l), 0);
      }
    }
    // A port without an input delay launches against every capture clock as that clock itself would.
    Launch any;
    for (size_t c = 0; c < n; ++c) {
      const auto given = any_to_.find(static_cast<uint32_t>(c));
      const auto period = static_cast<float>(sdc_.clocks[c].period_ps);
      const float edge = physical_clocks_ ? nominal_[(c % physical_clocks_) * n + c] : period;
      if (physical_clocks_) {
        any.nominal.push_back(edge);
      }
      any.setup.push_back(given == any_to_.end() ? edge : given->second);
      any.fixed_setup.push_back(given != any_to_.end() && given->second != inf);
      any.hold.push_back(given != any_to_.end() && given->second == inf ? inf : edge - period);
    }

    // Each analysis and data transition keeps its last matching input delay.
    struct Input {
      std::array<float, 2> late{-inf, -inf}, early{inf, inf};
      std::optional<float> slew;
      std::string clock;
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
      for (unsigned t = 0; t < 2; ++t) {
        if (d.transitions[t] && d.max) {
          in.late[t] = d.delay_ps;
        }
        if (d.transitions[t] && d.min) {
          in.early[t] = d.delay_ps;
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
    const auto apply_start = [&](uint32_t pin, Launch launch) {
      if (const auto it = start_all_.find(pin); it != start_all_.end()) {
        for (size_t c = 0; c < n; ++c) {
          if (launch.setup[c] != inf) {
            launch.setup[c] = it->second;
            launch.fixed_setup[c] = 1;
          }
        }
      }
      if (const auto it = start_clocks_.find(pin); it != start_clocks_.end()) {
        for (const auto& [c, v] : it->second) {
          if (v == inf) {
            launch.setup[c] = launch.hold[c] = inf;
            launch.fixed_setup[c] = 0;
          } else if (launch.setup[c] != inf) {
            launch.setup[c] = v;
            launch.fixed_setup[c] = 1;
          }
        }
      }
      if (const auto it = start_relations_.find(pin); it != start_relations_.end() && !it->second.empty()) {
        Relations merged(launch.relations.begin(), launch.relations.end());
        for (const auto& [end, v] : it->second) {
          merge(merged, end, v);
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
        groups.push_back(id_of(apply_start(pin, of_clock(clock)), out_.clocks[clock].group));
      }
    }
    for (const auto& [name, in] : inputs) {
      const auto pin = netlist_.pin(ports_.at(name)->cell, 0u);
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
      Launch launch = clock == no_index ? any : of_clock(clock);
      entry.group = id_of(apply_start(pin, std::move(launch)), clock == no_index ? 0 : out_.clocks[clock].group);
      out_.inputs.push_back(std::move(entry));
    }
    // A clock without a network has the group its input ports made, if any.
    for (size_t l = 0; l < n; ++l) {
      if (const auto it = ids.find(of_clock(l)); it != ids.end()) {
        out_.clocks[l].group = it->second;
      }
    }
    // Only a port that has no entry needs the default group.
    size_t plain_inputs = 0;
    for (const auto& port : netlist_.ports()) {
      plain_inputs += port.input && !clock_sources_.contains(netlist_.pin(port.cell, 0u)) && !inputs.contains(port.name);
    }
    if (plain_inputs != 0) {
      out_.default_input_group = id_of(any, 0);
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
    for (const auto& [pin, v] : end_all_) {
      out_.endpoint_relations.push_back({pin, no_index, v});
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
        o.delay = d.delay_ps;
        o.clock = d.clock;
      }
      if (d.min) {
        o.min_delay = d.delay_ps;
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
  std::vector<float> nominal_;
  const Sdc& sdc_;
  const Netlist& netlist_;
  const Cell_types& types_;
  const Design_names* names_;
  Constraints out_;
  std::set<std::string> noted_;
  std::unordered_map<std::string_view, const Port*> ports_;
  std::unordered_set<uint32_t> clock_sources_;
  std::vector<float> setup_, hold_;  // [launch clock][capture clock]
  std::vector<uint8_t> delayed_;     // a relation of setup_ a set_max_delay gave
  Relations any_to_;                 // capture clock: the relation for every start
  // Endpoints with a relation of their own: for a launch clock, for an input port, for every start.
  std::map<uint32_t, Relations> clock_relations_, start_relations_;
  Relations end_all_;
  std::map<uint32_t, Relations> start_clocks_;  // input port: capture clock: relation
  Relations start_all_;                         // input port: its delay to every endpoint
  struct Output {
    std::optional<float> delay, min_delay, load;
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
Constraints resolve_phases(const Sdc& sdc, const Netlist& netlist, const Design_names* names) {
  if (sdc.clocks.empty() || (!netlist.has_falling_clock() && !std::ranges::any_of(sdc.delays, &Sdc::Delay::falling_clock))) {
    return Resolver(sdc, netlist, names).run();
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
  auto out = Resolver(expanded, netlist, names, sdc.clocks.size()).run();
  for (size_t c = sdc.clocks.size(); c < out.clocks.size(); ++c) {
    out.falling_clocks.push_back(static_cast<uint32_t>(c));
    out.clocks[c].source_pins.clear();
  }
  return out;
}

}  // namespace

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

Constraints resolve(const Sdc& sdc, const Netlist& netlist, const Design_names* names) {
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
    return resolve_phases(with, netlist, names);
  }
  return resolve_phases(sdc, netlist, names);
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
