// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "logic_depth.hpp"

#include <algorithm>
#include <format>
#include <numeric>
#include <tuple>

#include "core/critical_path.hpp"

namespace livehd::timing::fast {
namespace {
uint32_t driver(const Netlist& net, uint32_t pin) {
  const auto n = net.net_of(pin);
  return n == no_index ? no_index : net.driver_of(n);
}
}  // namespace

std::vector<uint32_t> Logic_depth::trace(const Netlist& net, const Depth_path& path) const {
  std::vector<uint32_t> pins{path.capture};
  for (auto out = driver(net, path.capture); out != no_index;) {
    pins.push_back(out);
    const auto in = paths[out][static_cast<unsigned>(path.from)].input;
    if (in == no_index) {
      break;
    }
    pins.push_back(in);
    out = driver(net, in);
  }
  std::ranges::reverse(pins);
  return pins;
}

Logic_depth logic_depth(const Netlist& net) {
  Logic_depth result;
  const auto& types = net.types();
  result.paths.resize(net.pins());
  std::vector<uint32_t> order;
  result.downstream.resize(net.pins());
  std::vector<uint8_t> state(net.pins());
  std::vector<std::pair<uint32_t, Boundary>> ends;
  const auto launch = [&](uint32_t pin, Boundary source) {
    result.paths[pin][static_cast<unsigned>(source)].reached = true;
    state[pin] = 2;
  };
  for (const auto& port : net.ports()) {
    const auto kind = port.internal ? Boundary::macro : Boundary::port;
    const auto pin = net.first_pin(port.cell);
    if (port.input) {
      launch(pin, kind);
    } else {
      ends.emplace_back(pin, kind);
    }
  }
  for (uint32_t c = 0; c < net.cells(); ++c) {
    const auto id = net.type_of(c);
    const auto& type = types.type(id);
    if (!type.sequential && !type.memory && !type.latch && !type.clock_gate) {
      continue;
    }
    const auto kind = type.memory ? Boundary::macro : Boundary::reg;
    for (uint32_t p = 0; p < type.pin_count; ++p) {
      const auto pin = net.pin(c, p);
      const auto& desc = types.pin(id, p);
      if (desc.direction == Direction::output) {
        state[pin] = 2;
        if (!type.clock_gate && !type.latch) {
          launch(pin, kind);
        }
      } else if (desc.direction == Direction::input && !desc.clock && !type.clock_gate && !type.latch) {
        if (type.memory
            || (type.clock_shape.inputs.size() >= 2 ? type.clock_shape.inputs[1] == p
                                                    : std::ranges::any_of(types.arcs_into(id, p), [](const auto& a) { return a.kind == Arc_kind::setup; }))) {
          ends.emplace_back(pin, kind);
        }
      }
    }
  }
  // A structural order cannot rely on STA order. An untimed gate may have
  // a function but no arcs. Walk the support iteratively to tolerate long chains.
  std::vector<std::pair<uint32_t, bool>> stack;
  for (const auto& [capture, kind] : ends) {
    const auto root = driver(net, capture);
    if (root == no_index) {
      continue;
    }
    stack.emplace_back(root, false);
    while (!stack.empty()) {
      const auto [out, finish] = stack.back();
      stack.pop_back();
      if (state[out] == 2) {
        continue;
      }
      if (!finish && state[out]) {
        ++result.loops;
        continue;
      }
      if (!finish) {
        state[out] = 1;
        stack.emplace_back(out, true);
      }
      const auto c = net.cell_of(out);
      const auto& desc = net.pin_type(out);
      auto edge = [&](uint32_t local) {
        const auto in = net.pin(c, local);
        const auto prev = driver(net, in);
        if (prev == no_index) {
          return;
        }
        if (!finish) {
          if (state[prev] != 2) {
            stack.emplace_back(prev, false);
          }
          return;
        }
        if (state[prev] != 2) {
          return;
        }
        for (unsigned j = 0; j < 3; ++j) {
          const auto& from = result.paths[prev][j];
          if (!from.reached) {
            continue;
          }
          auto& to = result.paths[out][j];
          const auto gates = from.gates + !desc.identity;
          if (!to.reached || gates > to.gates || (gates == to.gates && in < to.input)) {
            to.gates = gates;
            to.reached = true;
            to.input = in;
          }
          to.stages = std::max(to.stages, from.stages + 1);
        }
      };
      if (desc.support) {
        for (auto local : *desc.support) {
          edge(local);
        }
      } else {
        bool known = false;
        for (const auto& arc : types.arcs_into(net.type_of(c), net.local_of(out))) {
          if (arc.kind == Arc_kind::combinational) {
            edge(arc.from);
            known = true;
          }
        }
        if (!known && finish) {
          ++result.missing_support;
        }
      }
      if (finish) {
        state[out] = 2;
        order.push_back(out);
      }
    }
    for (unsigned j = 0; j < 3; ++j) {
      const auto& p = result.paths[root][j];
      if (p.reached) {
        result.endpoints.push_back({static_cast<Boundary>(j), kind, capture, p.gates, p.stages});
      }
    }
  }
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const auto out = *it, c = net.cell_of(out);
    const auto& desc = net.pin_type(out);
    const auto propagate = [&](uint32_t local) {
      const auto prev = driver(net, net.pin(c, local));
      if (prev != no_index) {
        result.downstream[prev] = std::max(result.downstream[prev], result.downstream[out] + !desc.identity);
      }
    };
    if (desc.support) {
      for (auto local : *desc.support) {
        propagate(local);
      }
    } else {
      for (const auto& arc : types.arcs_into(net.type_of(c), net.local_of(out))) {
        if (arc.kind == Arc_kind::combinational) {
          propagate(arc.from);
        }
      }
    }
  }
  return result;
}
void Depth_score::summarize(uint32_t limit) {
  excess = over = checks = deepest = 0;
  wns = tns = 0;
  for (const auto& [name, end] : endpoints) {
    if (end.setup) {
      if (!checks++ || *end.setup < wns) {
        wns = *end.setup;
      }
      tns += std::min(0.f, *end.setup);
    }
    uint32_t n = 0;
    for (const auto value : end.depth) {
      n = std::max(n, value.value_or(0));
    }
    deepest = std::max(deepest, n);
    if (limit && n > limit) {
      ++over;
      excess += n - limit;
    }
  }
}

bool prefer_depth(const Depth_score& base, const Depth_score& trial, uint32_t limit, double guard, double growth, std::string& reason, bool relax) {
  const auto reject = [&](std::string msg) {
    reason = std::move(msg);
    return false;
  };
  if (base.ambiguous || trial.ambiguous || base.endpoints.size() != trial.endpoints.size() || base.macros != trial.macros || trial.unresolved > base.unresolved
      || trial.loops > base.loops) {
    return reject(std::format("inconsistent coverage: ambiguous {}->{} endpoints {}->{} macros {}->{} unresolved {}->{} loops {}->{}", base.ambiguous,
                              trial.ambiguous, base.endpoints.size(), trial.endpoints.size(), base.macros, trial.macros, base.unresolved, trial.unresolved,
                              base.loops, trial.loops));
  }
  if (trial.fanout) {
    return reject("fanout violation");
  }
  constexpr double eps = 1e-4;
  constexpr double small_loss = .002;  // of the delay of the path to the endpoint
  double losses = 0;
  std::string losing;
  for (const auto& [name, old] : base.endpoints) {
    const auto it = trial.endpoints.find(name);
    if (it == trial.endpoints.end()) {
      return reject("missing endpoint " + name);
    }
    const auto& now = it->second;
    if (now.clock != old.clock || now.setup.has_value() != old.setup.has_value() || now.hold.has_value() != old.hold.has_value()) {
      return reject("changed timing checks at " + name);
    }
    if (old.setup && *now.setup + eps < std::min<double>(*old.setup, guard * old.budget)) {
      const double loss = *old.setup - *now.setup;
      if (!relax || *old.setup >= 0 || *old.setup <= base.wns + eps || loss > small_loss * critical_path_delay(old.budget, *old.setup) + eps) {
        return reject(std::format("setup at {} {:.3f} -> {:.3f} ps", name, *old.setup, *now.setup));
      }
      losses += loss;
      losing += std::format(" {}:{:.3f}ps", name, loss);
    }
    if (old.hold && *now.hold + eps < std::min(0.f, *old.hold)) {
      return reject("hold at " + name);
    }
    for (unsigned i = 0; i < old.depth.size(); ++i) {
      if (old.depth[i].has_value() != now.depth[i].has_value()) {
        return reject("changed path coverage at " + name);
      }
      if (limit && old.depth[i] && *now.depth[i] > std::max(limit, *old.depth[i])) {
        return reject("more depth excess at " + name);
      }
    }
  }
  if (losses > 0) {
    const auto tail = [](const Depth_score& s) {
      std::vector<float> slacks;
      for (const auto& [name, pin] : s.endpoints) {
        if (pin.setup) {
          slacks.push_back(*pin.setup);
        }
      }
      const auto last = slacks.begin() + std::min<size_t>(10, slacks.size());
      std::partial_sort(slacks.begin(), last, slacks.end());
      return std::accumulate(slacks.begin(), last, 0.);
    };
    if (trial.wns <= base.wns + eps || trial.tns - base.tns + eps < 5 * losses || tail(trial) <= tail(base) + eps) {
      return reject("insufficient gain for losses" + losing);
    }
  }
  if (trial.area > base.area * (1 + growth) + eps) {
    return reject("area budget");
  }
  if (rank_depth(trial) >= rank_depth(base)) {
    return reject("no improvement");
  }
  reason = "improved whole design" + losing;
  return true;
}

}  // namespace livehd::timing::fast
