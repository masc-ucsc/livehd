// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "design_repeaters.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "bus_bits.hpp"
#include "design_fanout.hpp"
#include "graph/node_util.hpp"
#include "pass/synth/cell_netlist.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/engine.hpp"

namespace livehd::tmap {
namespace {

namespace fast = timing::fast;
namespace gu = graph_util;

constexpr uint32_t kNone = fast::no_index;
constexpr float kInf = std::numeric_limits<float>::infinity();

// The fastest wire takes a lot of area for its last picoseconds. One that is this close to it will do, a fraction of the delay
// of the wire.
constexpr float kNearlyFastest = .02F;
// The numbers of repeaters to look at, over that of the least delay for their strength. Sizing changes their strength later
// on, but not their number.
constexpr float kLeastRepeaters = .75F, kMostRepeaters = 1.25F;

// The rising and the falling edge of a signal in one place: when it comes and how long it takes, ps.
struct Edges {
  std::array<float, 2> at{}, slew{};
  [[nodiscard]] float latest() const { return std::max(at[0], at[1]); }
  [[nodiscard]] float slowest() const { return std::max(slew[0], slew[1]); }
};

// What is at the end of a wire: the load of its last buffer and the time constant from there to the pin.
struct End {
  float load_ff = 0, tau_ps = 0;
  float max_slew = kInf;
};

// A wire cut by `count` buffers of one strength: `lead` um in front of the first, `part` um between two, `tail` um behind the last.
struct Cut {
  uint32_t strength = 0, count = 0;
  float lead = 0, part = 0, tail = 0;
  // The wire that belongs to buffer `i`.
  [[nodiscard]] float front(uint32_t i) const { return i == 0 ? lead : part; }
  [[nodiscard]] float behind(uint32_t i) const { return i + 1 == count ? tail : 0; }
};

// The buffers of the library on wires of this technology.
class Repeaters {
public:
  struct Strength {
    uint32_t gate, type, in, out;
    float cap, area;
    float max_load, max_slew;
    float spacing = 0;  // um between two in a long wire, where it is as fast as this strength makes it
    float drive = 0;    // ps of delay per fF of load in such a wire
  };

  Repeaters(const fast::Cell_types& types, const Match_library& cells, const physical::Unplaced_wire& wire)
      : types_(types), wire_(wire), response_(types.slew_measure(0)), start_(cells.reference_slew_ps()) {
    if (!cells.buffer()) {
      return;
    }
    for (const auto gate : cells.sizes(*cells.buffer())) {
      const auto& ports = cells.cells().type(gate);
      const auto type = types.find(cells.gate(gate).name);
      const auto in = type == kNone ? kNone : types.find_pin(type, ports.inputs.front()), out = type == kNone ? kNone : types.find_pin(type, ports.output);
      if (in == kNone || out == kNone || cells.gate(gate).arcs[0].delay.empty()) {
        continue;
      }
      Strength s{gate,
                 type,
                 in,
                 out,
                 std::max(types.pin_cap(type, in, 0, 0), types.pin_cap(type, in, 0, 1)),
                 static_cast<float>(ports.area),
                 types.max_capacitance(type, out, 0),
                 types.max_transition(type, in, 0)};
      // The delay per um has one minimum. Walk down to it in steps of a tenth.
      const auto pace = [&](float um) { return stage(s, um) / um; };
      float um = std::max(1e-3F, s.cap / static_cast<float>(wire.cap_ff_um)), best = pace(um);
      for (const float step : {1.1F, 1 / 1.1F}) {
        for (float next = pace(um * step); next < best; next = pace(um * step)) {
          best = next;
          um *= step;
        }
      }
      s.spacing = um;
      const auto load = end(um, s.cap).load_ff;
      const Edges e{
          {},
          {start_, start_}
      };
      s.drive = (through(s, e, 1.5F * load).latest() - through(s, e, load).latest()) / (.5F * load);
      if (std::isfinite(best) && std::isfinite(s.drive)) {
        shortest_ = std::min(shortest_, um);
        strengths_.push_back(s);
      }
    }
  }

  [[nodiscard]] const std::vector<Strength>& strengths() const { return strengths_; }
  // No repeater pays in a wire of less than this, um.
  [[nodiscard]] float shortest() const { return shortest_; }

  // Cuts a wire of `way` um for the least delay. Behind a driver that is weaker than the buffers the first of them comes
  // sooner, and in front of a pin that is a larger load than they are the last one comes later: a driver of `drive` ps/fF and a
  // load of `pin_ff` move them by as much as the wire has to be shorter to make up for the difference. `next_to`: the first one
  // is this close to the driver, um. `foot`: the last is where the readers are.
  [[nodiscard]] Cut cut(uint32_t strength, uint32_t count, float way, float drive, float pin_ff, std::optional<float> next_to, bool foot) const {
    const auto& s = strengths_[strength];
    const auto sooner = (drive - s.drive) / static_cast<float>(wire_.res_ohm_um / 1000), later = (pin_ff - s.cap) / static_cast<float>(wire_.cap_ff_um);
    Cut c{strength, count, 0, 0, 0};
    bool head = next_to.has_value();
    // lead = part - sooner, tail = part - later, and all of them together are the way. One that would be negative is left out.
    for (int round = 0; round < 3; ++round) {
      const auto parts = static_cast<float>(count - 1) + (head ? 0.F : 1.F) + (foot ? 0.F : 1.F);
      if (parts == 0) {  // a single buffer at one of the ends
        c.lead = next_to.value_or(0);
        (sooner > later || next_to ? c.tail : c.lead) = way;
        return c;
      }
      c.part = (way + (head ? 0 : sooner) + (foot ? 0 : later)) / parts;
      if (!head && c.part < sooner) {
        head = true;
      } else if (!foot && c.part < later) {
        foot = true;
      } else {
        break;
      }
    }
    c.lead = head ? next_to.value_or(0) : c.part - sooner;
    c.tail = foot ? 0 : c.part - later;
    return c;
  }

  [[nodiscard]] End end(float um, float pin_ff, float max_slew = kInf) const {
    const auto metal = um * static_cast<float>(wire_.cap_ff_um);
    return {metal + pin_ff, static_cast<float>(wire_.way_resistance(um, 1) / 1000) * (metal / 2 + pin_ff), max_slew};
  }
  [[nodiscard]] Edges along(Edges e, float tau_ps) const {
    for (unsigned t = 0; t < 2; ++t) {
      const auto [delay, slew] = response_(e.slew[t], tau_ps);
      e.at[t] += delay;
      e.slew[t] = slew;
    }
    return e;
  }
  [[nodiscard]] Edges through(const Strength& s, const Edges& in, float load_ff) const {
    Edges out{
        {-kInf, -kInf},
        {}
    };
    for (const auto& arc : types_.arcs_into(s.type, s.out)) {
      if (arc.kind != fast::Arc_kind::combinational) {
        continue;
      }
      for (unsigned t = 0; t < 2; ++t) {
        const auto from = arc.sense == fast::Sense::negative ? 1 - t : t;
        const auto delay = types_.table(arc, 0, 0, t), slew = types_.table(arc, 0, 1, t);
        if (delay != kNone && slew != kNone) {
          const fast::Query q{in.slew[from], load_ff};
          out.at[t] = std::max(out.at[t], in.at[from] + types_.lookup(delay, q));
          out.slew[t] = std::max(out.slew[t], types_.lookup(slew, q));
        }
      }
    }
    return out;
  }
  // From the driver to the end of such a wire. `legal` turns false where a buffer or the end is beyond a limit of the library.
  [[nodiscard]] Edges run(Edges e, const Cut& cut, const End& end, bool& legal) const {
    const auto& s = strengths_[cut.strength];
    e = along(e, this->end(cut.lead, s.cap).tau_ps);
    const auto next = this->end(cut.part, s.cap);
    legal = legal && e.slowest() <= s.max_slew && std::max(end.load_ff, cut.count > 1 ? next.load_ff : 0) <= s.max_load;
    for (uint32_t i = 1; i < cut.count; ++i) {
      const auto before = e;
      e = along(through(s, e, next.load_ff), next.tau_ps);
      legal = legal && e.slowest() <= s.max_slew;
      if (i == 3) {  // the rest are all alike
        for (unsigned t = 0; t < 2; ++t) {
          e.at[t] += static_cast<float>(cut.count - 1 - i) * (e.at[t] - before.at[t]);
        }
        break;
      }
    }
    e = along(through(s, e, end.load_ff), end.tau_ps);
    legal = legal && e.slowest() <= end.max_slew;
    return e;
  }

private:
  // One of many alike: a buffer and the wire to the next one.
  [[nodiscard]] float stage(const Strength& s, float um) const {
    const auto next = end(um, s.cap);
    Edges e{
        {},
        {start_, start_}
    };
    float before = 0;
    for (int i = 0; i < 4; ++i) {
      before = e.latest();
      e = along(through(s, e, next.load_ff), next.tau_ps);
    }
    return e.latest() - before;
  }

  const fast::Cell_types& types_;
  const physical::Unplaced_wire& wire_;
  fast::Wire_response response_;
  float start_;
  std::vector<Strength> strengths_;
  float shortest_ = kInf;
};

// A driver with another load than it has now. The arc that sets each edge now goes on to do so.
class Driver {
public:
  Driver(const fast::Engine& engine, const fast::Netlist& netlist, uint32_t pin)
      : engine_(engine)
      , types_(netlist.types())
      , cell_(netlist.cell_of(pin))
      , port_(netlist.type_of(cell_) == fast::Cell_types::input_port_type)
      , load_(engine.net_load_ff(netlist.net_of(pin), 0))
      , max_load_(port_ ? kInf : types_.max_capacitance(netlist.type_of(cell_), netlist.local_of(pin), 0)) {
    for (unsigned t = 0; t < 2; ++t) {
      now_.at[t] = engine.arrival(pin, 0, t);
      now_.slew[t] = engine.slew(pin, 0, t);
    }
    if (port_) {
      return;
    }
    std::array<float, 2> slowest{-kInf, -kInf};
    for (const auto& arc : types_.arcs_into(netlist.type_of(cell_), netlist.local_of(pin))) {
      if (arc.kind != fast::Arc_kind::combinational && arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      const auto from = netlist.pin(cell_, arc.from);
      const auto slew = std::max(engine.slew(from, 0, 0), engine.slew(from, 0, 1));
      for (unsigned t = 0; t < 2; ++t) {
        const auto delay = types_.table(arc, 0, 0, t), out = types_.table(arc, 0, 1, t);
        if (delay == kNone || out == kNone) {
          continue;
        }
        if (const auto value = types_.lookup(delay, {slew, load_}); value > slowest[t]) {
          slowest[t] = value;
          arcs_[t] = {delay, out, slew, value};
        }
      }
    }
  }
  [[nodiscard]] float max_load() const { return max_load_; }
  // ps of delay per fF, around this load.
  [[nodiscard]] float drive(float load_ff) const { return (with(1.5F * load_ff).latest() - with(load_ff).latest()) / (.5F * load_ff); }
  [[nodiscard]] Edges with(float load_ff) const {
    auto e = now_;
    if (port_) {
      const auto relief = engine_.input_relief_ps(cell_, load_ - load_ff);
      e.at[0] -= relief;
      e.at[1] -= relief;
      return e;
    }
    for (unsigned t = 0; t < 2; ++t) {
      if (const auto& arc = arcs_[t]; arc.delay != kNone) {
        e.at[t] += types_.lookup(arc.delay, {arc.slew, load_ff}) - arc.now;
        e.slew[t] = types_.lookup(arc.out, {arc.slew, load_ff});
      }
    }
    return e;
  }

private:
  struct Limiting {
    uint32_t delay = kNone, out = kNone;
    float slew = 0, now = 0;
  };
  const fast::Engine& engine_;
  const fast::Cell_types& types_;
  uint32_t cell_;
  bool port_;
  float load_, max_load_;
  Edges now_;
  std::array<Limiting, 2> arcs_{};
};

// The pin of a definition with wires of its own, and what each of its bits gets.
struct Bus {
  struct Part {
    Cut cut;
    // Where the wire of a reader starts when the wire to the other readers starts there too. Else at the driver it has.
    hhds::Pin_class from;
    int from_width = 1, from_bit = 0;
  };
  hhds::Pin_class pin;
  std::string name;
  int width = 1;
  bool source = false;  // the wire starts at the pin
  std::map<int, Part> bits;
};
using Key = std::tuple<hhds::Gid, uint64_t, bool>;
using Buses = std::map<Key, Bus>;

// A long wire, and the ways to cut it that are worth a look: each is faster than the one before, and larger.
struct Wire {
  struct Choice {
    Cut cut;
    float at = 0, area = 0;  // the latest edge at the readers
  };
  uint32_t pin = kNone;  // the far end: a reader, or the driver when all of its readers are at the other end
  float now = 0;         // the latest edge at the readers
  std::vector<Choice> choices;
};

// A net with such wires.
struct Net {
  uint32_t driver = kNone;
  bool broken = false;         // it is beyond a limit of the library
  std::vector<uint32_t> near;  // the readers next to the driver, or at the end of its wire
  std::vector<Wire> wires;
  [[nodiscard]] bool behind() const { return !wires.empty() && wires.front().pin == driver; }
};

// Finds the long wires of a design and what each of them gets.
class Planner {
public:
  Planner(hhds::Graph& top, const fast::Report_inputs& inputs, const Match_library& cells)
      : top_(top)
      , wire_(inputs.wire)
      , cells_(cells)
      , session_(top, inputs, &binding_)
      , engine_(session_.engine())
      , bound_(session_.bound())
      , netlist_(*bound_.netlist)
      , types_(netlist_.types())
      , repeaters_(types_, cells, wire_)
      , star_(netlist_, wire_, bound_.cell_context)
      , ports_(netlist_.cells(), nullptr) {
    for (const auto& port : netlist_.ports()) {
      ports_[port.cell] = &port;
    }
  }

  Buses plan(const Repeater_options& options) {
    if (repeaters_.strengths().empty()) {
      return {};
    }
    float period = 0;
    for (const auto& clock : engine_.constraints().clocks) {
      if (std::isfinite(clock.period_ps)) {
        period = std::max(period, clock.period_ps);
      }
    }
    // A search that works towards a clock short of the requested one goes on from there. The logic of the slowest paths gets
    // faster, and a wire on a path that is a little faster now has to keep up. A path that meets the requested clock is good enough.
    const float most = session_.aimed() ? options.window * period : 0;
    const auto nets = long_nets(most);
    if (nets.empty()) {
      return {};
    }
    // The gains of the long wires of a path add up. So the slack of each comes from the design with all of them as fast as they get.
    const float reach = cut_all(nets);
    return choose(nets, std::min(most, reach + options.window * (period - std::min(0.F, reach))));
  }

private:
  [[nodiscard]] bool far(uint32_t pin) const {
    const auto* port = ports_[netlist_.cell_of(pin)];
    return star_.far(netlist_, pin) && !(port && port->internal);
  }
  [[nodiscard]] bool repeater(uint32_t pin) const { return netlist_.wire_span(netlist_.cell_of(pin)).repeater; }
  [[nodiscard]] float latest(uint32_t pin) const { return std::max(engine_.arrival(pin, 0, 0), engine_.arrival(pin, 0, 1)); }
  [[nodiscard]] float max_slew(uint32_t pin) const { return types_.max_transition(netlist_.type_of(netlist_.cell_of(pin)), netlist_.local_of(pin), 0); }
  [[nodiscard]] float pin_ff(uint32_t pin) const {
    const auto cell = netlist_.cell_of(pin), type = netlist_.type_of(cell), local = netlist_.local_of(pin);
    return type == fast::Cell_types::output_port_type ? engine_.output_load_ff(cell)
                                                      : std::max(types_.pin_cap(type, local, 0, 0), types_.pin_cap(type, local, 0, 1));
  }
  [[nodiscard]] float pins_ff(std::span<const uint32_t> pins) const {
    float sum = 0;
    for (const auto pin : pins) {
      sum += pin_ff(pin);
    }
    return sum;
  }
  [[nodiscard]] bool broken(uint32_t net) const {
    const auto driver = netlist_.driver_of(net);
    return engine_.net_load_ff(net, 0) > types_.max_capacitance(netlist_.type_of(netlist_.cell_of(driver)), netlist_.local_of(driver), 0)
           || std::ranges::any_of(netlist_.sinks_of(net), [&](uint32_t s) { return std::max(engine_.slew(s, 0, 0), engine_.slew(s, 0, 1)) > max_slew(s); });
  }

  // The data nets with a long wire on a path that has less than `most` to spare, or beyond a limit. The most urgent first.
  std::vector<Net> long_nets(float most) {
    std::vector<uint32_t> gate_of(types_.types(), kNone);
    for (uint32_t gate = 0; gate < cells_.size(); ++gate) {
      if (const auto type = types_.find(cells_.gate(gate).name); type != kNone) {
        gate_of[type] = gate;
      }
    }
    const auto roles = fanout_roles(bound_, binding_, cells_, gate_of);
    std::vector<std::pair<float, Net>> found;
    for (uint32_t net = 0; net < netlist_.nets(); ++net) {
      const auto driver = netlist_.driver_of(net);
      const auto sinks = netlist_.sinks_of(net);
      if (driver == kNone || sinks.empty() || (roles[net] & (attrs::signal_clock | attrs::signal_reset)) || engine_.clock_network(driver) || repeater(driver)
          || (far(driver) ? std::ranges::any_of(sinks, [&](uint32_t s) { return repeater(s); })
                          : std::ranges::none_of(sinks, [&](uint32_t s) { return far(s); }))) {
        continue;
      }
      const auto slack = engine_.slack(driver);
      const bool limit = broken(net);
      if (!std::isfinite(slack) || (slack >= most && !limit)) {
        continue;
      }
      const auto metal = star_.metal(netlist_, driver, sinks);
      const auto way = static_cast<float>(star_.way(netlist_, metal, sinks.front()));
      if (way < repeaters_.shortest()) {
        continue;
      }
      if (auto wires = cut(net, way); !wires.wires.empty()) {
        wires.broken = limit;
        found.emplace_back(slack, std::move(wires));
      }
    }
    std::ranges::stable_sort(found, {}, [](const auto& n) { return n.first; });
    std::vector<Net> nets;
    for (auto& [slack, net] : found) {
      nets.push_back(std::move(net));
    }
    return nets;
  }

  // The wires of a net whose readers are `way` um from the driver.
  Net cut(uint32_t net, float way) {
    const auto driver = netlist_.driver_of(net);
    Net result;
    result.driver = driver;
    std::vector<uint32_t> away;
    for (const auto sink : netlist_.sinks_of(net)) {
      (far(sink) ? away : result.near).push_back(sink);
    }
    const auto& near = result.near;
    // When the driver is what is far away, its near readers wait for one wire together.
    const bool behind = far(driver) && !near.empty();
    const auto count = away.size() + (behind ? 1 : 0);
    // A driver with nothing else to do has a part of its wire in front of the first buffer. Else each wire starts with a
    // buffer next to the driver, which has these and its near readers for a load.
    std::optional<float> next_to;
    float around = 0;
    if (count > 1 || !(behind || near.empty())) {
      next_to = static_cast<float>(physical::near_wire_length(1, star_.regions() ? star_.regions()->cell : wire_.reference_area_um2, wire_.utilization));
      if (!behind && !near.empty()) {
        around = static_cast<float>(star_.metal(netlist_, driver, near).total() * wire_.cap_ff_um) + pins_ff(near);
      }
    }
    const Driver from(engine_, netlist_, driver);
    const auto start = [&](const Cut& c, const Repeaters::Strength& s, bool& legal) {
      const auto load = around + static_cast<float>(count) * repeaters_.end(c.lead, s.cap).load_ff;
      legal = load <= from.max_load();
      return from.with(load);
    };
    const auto add = [&](uint32_t pin, float now, bool foot, float load, const auto& finish) {
      Wire w{pin, now, choices(way, next_to, foot, load, from, start, finish)};
      if (!w.choices.empty()) {
        result.wires.push_back(std::move(w));
      }
    };
    if (behind) {
      const auto tree = star_.metal(netlist_, near.front(), near);
      const auto metal = static_cast<float>(tree.total() * wire_.cap_ff_um), pins = pins_ff(near);
      const auto& sharing = wire_.sharing;
      const auto tau = static_cast<float>(wire_.way_resistance(tree.total() / sharing.ways(near.size()), near.size()) / 1000
                                          * (sharing.metal_behind(metal, near.size()) + sharing.pins_behind(pins / static_cast<float>(near.size()), pins)));
      float now = -kInf, limit = kInf;
      for (const auto sink : near) {
        now = std::max(now, latest(sink));
        limit = std::min(limit, max_slew(sink));
      }
      add(driver, now, near.size() > 1, metal + pins, [&](float tail) {
        const auto own = repeaters_.end(tail, metal + pins);
        return End{own.load_ff, own.tau_ps + tau, limit};
      });
      if (result.wires.empty()) {
        return result;
      }
    }
    for (const auto sink : away) {
      const auto load = pin_ff(sink), limit = max_slew(sink);
      add(sink, latest(sink), false, load, [&](float tail) { return repeaters_.end(tail, load, limit); });
    }
    return result;
  }

  // The ways to cut a wire of `way` um, from the small to the fast. `next_to`, `foot`: see Repeaters::cut.
  std::vector<Wire::Choice> choices(float way, std::optional<float> next_to, bool foot, float load, const Driver& from, const auto& start,
                                    const auto& finish) const {
    std::vector<Wire::Choice> legal, any, best;
    for (uint32_t i = 0; i < repeaters_.strengths().size(); ++i) {
      const auto& s = repeaters_.strengths()[i];
      const auto ideal = std::max(1.F, way / s.spacing);
      const auto last = static_cast<uint32_t>(std::ceil(ideal * kMostRepeaters)) + 1;
      const auto drive = next_to ? s.drive : from.drive(repeaters_.end(s.spacing, s.cap).load_ff);
      for (auto count = std::max(1U, static_cast<uint32_t>(ideal * kLeastRepeaters)); count <= last; ++count) {
        const auto cut = repeaters_.cut(i, count, way, drive, load, next_to, foot);
        bool ok = true;
        const Edges begin = start(cut, s, ok);
        if (const auto at = repeaters_.run(begin, cut, finish(cut.tail), ok).latest(); std::isfinite(at)) {
          (ok ? legal : any).push_back({cut, at, static_cast<float>(count) * s.area});
        }
      }
    }
    auto& all = legal.empty() ? any : legal;
    std::ranges::stable_sort(all, {}, [](const Wire::Choice& c) { return std::pair{c.area, c.at}; });
    for (const auto& c : all) {
      if (best.empty() || c.at < best.back().at) {
        best.push_back(c);
      }
    }
    return best;
  }

  // Gives every wire its fastest repeaters in the timing netlist. Returns the worst slack.
  float cut_all(std::span<const Net> nets) {
    const auto connect = [&](uint32_t driver, std::span<const uint32_t> sinks) {
      std::vector<float> cap(types_.corners()), none(sinks.size() * types_.corners()), resistance(sinks.size());
      star_.net(netlist_, driver, sinks, cap, resistance);
      engine_.set_net(driver, sinks, cap, none, none, resistance);
    };
    {
      const fast::Engine::Edit_group edits(engine_);
      std::vector<uint32_t> heads, chain;
      for (const auto& net : nets) {
        heads = net.behind() ? std::vector<uint32_t>{} : net.near;
        const auto first = netlist_.cells();
        for (const auto& w : net.wires) {
          const auto& cut = w.choices.back().cut;
          const auto& s = repeaters_.strengths()[cut.strength];
          heads.push_back(kNone);
          for (uint32_t i = 0; i < cut.count; ++i) {
            const auto cell = engine_.add_cell(s.type);
            netlist_.set_wire_span(cell, {cut.front(i), cut.behind(i), true});
            star_.inherit_color(cell, netlist_.cell_of(w.pin));
            heads.back() = i ? heads.back() : netlist_.pin(cell, s.in);
          }
        }
        connect(net.driver, heads);
        auto cell = first;
        for (const auto& w : net.wires) {
          const auto& cut = w.choices.back().cut;
          const auto& s = repeaters_.strengths()[cut.strength];
          for (uint32_t i = 1; i < cut.count; ++i, ++cell) {
            connect(netlist_.pin(cell, s.out), std::array{netlist_.pin(cell + 1, s.in)});
          }
          connect(netlist_.pin(cell++, s.out), w.pin == net.driver ? std::span<const uint32_t>(net.near) : std::span(&w.pin, 1));
        }
      }
    }
    const auto worst = static_cast<float>(engine_.wns());
    engine_.settle();
    return worst;
  }

  // The smallest repeaters for each wire that leave its paths `target` to spare, after cut_all().
  Buses choose(std::span<const Net> nets, float target) {
    Buses buses;
    for (const auto& net : nets) {
      // Two long wires on one path share its spare time.
      const auto good = [&](const Wire& w) { return w.choices.back().at + std::max(0.F, engine_.slack(w.pin) - target) / 2; };
      if (!net.broken && std::ranges::all_of(net.wires, [&](const Wire& w) { return w.now <= good(w); })) {
        continue;  // they will do as they are
      }
      const auto from = net.behind() ? place_of(net.driver) : std::nullopt;
      for (const auto& w : net.wires) {
        const auto fastest = w.choices.back().at;
        const auto at = std::max(good(w), fastest + kNearlyFastest * std::max(0.F, w.now - fastest));
        const auto& choice = *std::ranges::find_if(w.choices, [&](const auto& c) { return c.at <= at; });
        auto place = place_of(w.pin);
        if (!place) {
          continue;
        }
        Bus::Part part{choice.cut, {}};
        part.cut.strength = repeaters_.strengths()[choice.cut.strength].gate;
        if (from && w.pin != net.driver && from->bus.pin.get_graph() == place->bus.pin.get_graph()) {
          part.from = from->bus.pin;
          part.from_width = from->bus.width;
          part.from_bit = from->bit;
        }
        buses.try_emplace(place->key, std::move(place->bus)).first->second.bits.try_emplace(place->bit, part);
      }
    }
    return buses;
  }

  // The bus of a port of the design or of a macro's pin.
  struct Place {
    Key key;
    Bus bus;
    int bit = 0;
  };
  [[nodiscard]] std::optional<Place> place_of(uint32_t pin) const {
    const auto cell = netlist_.cell_of(pin);
    const bool source = netlist_.pin_type(pin).direction == fast::Direction::output;
    const auto& node = bound_.cell_node[cell];
    const auto* port = ports_[cell];
    if (port ? port->internal : node.is_invalid()) {
      return {};
    }
    const std::string& full = port ? port->name : netlist_.pin_type(pin).name;
    const auto io = port ? top_.get_io() : node.get_subnode_io();
    if (!io) {
      return {};
    }
    const auto open = full.rfind('[');
    // A port of the design that drives is one of its inputs.
    const bool input = port ? source : !source;
    const auto& decls = input ? io->get_input_pin_decls() : io->get_output_pin_decls();
    for (const auto& decl : decls) {
      const bool scalar = decl.name == full;
      if (!scalar && (open == std::string::npos || full.back() != ']' || std::string_view(full).substr(0, open) != decl.name)) {
        continue;
      }
      Place place;
      place.bit = scalar ? 0 : std::stoi(full.substr(open + 1));
      auto& bus = place.bus;
      bus.width = std::max<int>(1, static_cast<int>(decl.bits));
      bus.source = source;
      bus.name = port ? decl.name : std::format("{}_{}", gu::has_name(node) ? std::string(gu::node_name_of(node)) : std::string(node.get_name()), decl.name);
      if (place.bit >= bus.width) {
        return {};
      }
      bus.pin = port ? (source ? top_.get_input_pin(decl.name) : top_.get_output_pin(decl.name))
                     : (source ? node.get_driver_pin(decl.name) : node.get_sink_pin(decl.name));
      if (bus.pin.is_invalid() || (!source && bus.pin.get_driver_pins().size() != 1)) {
        return {};
      }
      const auto at = bus.pin.get_definition_index();
      place.key = {at.gid, at.value, source};
      return place;
    }
    return {};
  }

  hhds::Graph& top_;
  const physical::Unplaced_wire& wire_;
  const Match_library& cells_;
  fast::Fanout_binding binding_;
  fast::Synth_timing session_;
  fast::Engine& engine_;
  const fast::Bound_graph& bound_;
  fast::Netlist& netlist_;
  const fast::Cell_types& types_;
  Repeaters repeaters_;
  fast::Star_estimate star_;
  std::vector<const fast::Port*> ports_;  // of the cells that are one
};

// The cells and their nets.
class Builder {
public:
  Builder(hhds::GraphLibrary& library, const Match_library& cells) : library_(library), cells_(cells) {}

  void build(const Bus& bus) {
    auto& graph = *bus.pin.get_graph();
    const auto from = bus.source ? bus.pin : bus.pin.get_driver_pin();
    std::vector<hhds::Pin_class> uses;
    if (bus.source) {
      for (const auto& edge : from.out_edges()) {
        uses.push_back(edge.sink);
      }
    }
    const auto color = gu::node_color_of(from.get_master_node());
    auto value = with_bits(graph, from, bus.width, bus.bits, [&](int bit, const auto& take, const Bus::Part& part) {
      auto last = part.from.is_invalid() ? take() : bus_lane(graph, part.from, part.from_width, part.from_bit, part.from_bit + 1);
      return repeat(graph, last, part.cut, std::format("{}_{}", bus.name, bit), color);
    });
    if (!bus.source) {
      bus.pin.del_sink(from);
      value.connect_sink(bus.pin);
      return;
    }
    if (!gu::is_unsign(from)) {
      auto extend = gu::create_typed_node(graph, Ntype_op::Sext);
      value.connect_sink(gu::setup_sink_by_name(extend, "a"));
      gu::create_const(graph, *Dlop::create_integer(bus.width - 1)).connect_sink(gu::setup_sink_by_name(extend, "b"));
      value = extend.create_driver_pin(0);
      gu::set_sbits(value, bus.width);
    }
    for (const auto& sink : uses) {
      sink.del_sink(from);
      value.connect_sink(sink);
    }
  }
  [[nodiscard]] const Repeater_stats& stats() const { return stats_; }

private:
  // The wire that starts at `last`. Returns its end.
  hhds::Pin_class repeat(hhds::Graph& graph, hhds::Pin_class last, const Cut& cut, const std::string& name, int32_t color) {
    const auto& type = cells_.cells().type(cut.strength);
    const auto decl = synth::declare_cell(library_, type);
    for (uint32_t i = 0; i < cut.count; ++i) {
      auto node = gu::create_typed_node(graph, Ntype_op::Sub);
      node.set_subnode(decl.io);
      if (color != 0) {
        gu::set_color(node, color);
      }
      node.attr(hhds::attrs::name).set(std::format("xr_{}_{}", name, i));
      node.attr(attrs::wire_span).set({cut.front(i), cut.behind(i)});
      last.connect_sink(node.create_sink_pin(decl.input_names.front()));
      last = node.create_driver_pin(decl.output_name);
      gu::set_ubits(last, 1);
    }
    ++stats_.wires;
    stats_.buffers += cut.count;
    stats_.longest = std::max(stats_.longest, cut.count);
    stats_.area += cut.count * type.area;
    return last;
  }

  hhds::GraphLibrary& library_;
  const Match_library& cells_;
  Repeater_stats stats_;
};

}  // namespace

Repeater_stats add_repeaters(hhds::GraphLibrary& library, std::string_view top, const fast::Report_inputs& inputs, const Match_library& cells,
                             const Repeater_options& options) {
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("repeaters: no module {}", top));
  }
  const auto& wire = inputs.wire;
  if (!wire.active() || wire.places || inputs.placed || !(wire.res_ohm_um > 0) || !(wire.cap_ff_um > 0) || !cells.timed() || !cells.buffer()) {
    return {};
  }
  const auto buses = Planner(*io->get_graph(), inputs, cells).plan(options);  // the session is gone before the graphs change
  Builder builder(library, cells);
  // A wire of a reader that starts at a pin with a wire of its own needs that pin as it was, so the drivers go first.
  for (const bool source : {true, false}) {
    for (const auto& [key, bus] : buses) {
      if (bus.source == source) {
        builder.build(bus);
      }
    }
  }
  return builder.stats();
}

}  // namespace livehd::tmap
