// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "timer.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>

#include "node_util.hpp"
namespace livehd::ssyn {
double single_period(const fast::Constraints& c) {
  // Companions follow the declared clocks, one each.
  const auto declared = c.falling_clocks.empty() ? c.clocks.size() : c.falling_clocks.size();
  return declared == 1 ? c.clocks.front().period_ps : 0;
}
Timer::Timer(hhds::Graph& top, const fast::Report_inputs& inputs, const tmap::Match_library& lib, const Options& opt)
    : in(inputs), cells(lib), options(opt), timing(top, in, &fanout) {
  const auto& types = timing.bound().netlist->types();
  gate.assign(types.types(), none);
  for (unsigned g = 0; g < cells.size(); ++g) {
    auto type = types.find(cells.gate(g).name);
    if (type != none) {
      gate[type] = g;
    }
  }
  period = single_period(timing.engine().constraints());
  initial = capture();
  cell_area = initial.area - initial.buffer_area;
}
void Timer::undo() {
  if (start_ != none) {
    timing.engine().rollback(start_);
    start_ = none;
    kept_ = 0;
  }
  cell_area = initial.area - initial.buffer_area;
}
void Timer::each_endpoint(const std::function<void(uint32_t, const std::string&)>& visit) const {
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  std::map<uint32_t, std::string_view> ports;
  for (const auto& p : nl.ports()) {
    ports.emplace(p.cell, p.name);
  }
  const auto pins = const_cast<fast::Synth_timing&>(timing).engine().endpoint_pins();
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
  for (const auto pin : pins) {
    const auto c = nl.cell_of(pin);
    if (!b.cell_node[c].is_valid()) {
      visit(pin, std::format("port:{}", ports.at(c)));
      continue;
    }
    const auto at = renamed.find(c);
    visit(pin, std::format("{}:{}", at == renamed.end() ? std::string(b.name(c)) : at->second, nl.pin_type(pin).name));
  }
}

Score Timer::capture() {
  const auto& b = timing.bound();
  const auto& nl = *b.netlist;
  auto& e = timing.engine();
  const auto& rep = e.report();
  if (!rep.hold_computed) {
    throw std::runtime_error("SSyn timing requires hold analysis");
  }
  Score s{};
  s.worst = e.wns();
  s.total = e.tns();
  for (unsigned c = 0; c < nl.cells(); ++c) {
    const auto& type = nl.types().type(nl.type_of(c));
    if (!type.memory && b.cell_node[c].is_valid()) {
      s.area += type.area;
    }
  }
  if (in.virtual_data_limits) {
    s.trees = e.virtual_tree_nets();
    s.buffer_count = e.virtual_buffer_count();
    s.buffer_area = e.virtual_buffer_area();
    s.area += s.buffer_area;
  }
  s.cuts = nl.loop_pins().size();
  s.unresolved = b.unresolved_sinks + b.multiple_driver_sinks + b.undriven_sinks;
  s.unsupported = timing.unsupported().size() + rep.unsupported.size() + nl.untimed_cells();
  // A trial may introduce a master that was absent from the verified seed.
  s.unsupported += !nl.model_conflict().empty();
  s.unclocked = rep.unclocked_endpoints + rep.unclocked_flops;
  s.violations = rep.slew_violations + rep.capacitance_violations + rep.fanout_violations;
  s.electrical = rep.electrical_excess;
  each_endpoint([&](uint32_t pin, const std::string& name) {
    auto [at, fresh] = s.endpoints.try_emplace(name, Endpoint{e.endpoint_setup_slack(pin), e.hold_slack(pin), {}, {}});
    if (!fresh) {
      throw std::runtime_error("ambiguous SSyn timing endpoint " + name);
    }
    for (size_t group = 0; group < e.groups(); ++group) {
      for (unsigned t = 0; t < 2; ++t) {
        at->second.arrivals.push_back(e.arrival(pin, 0, t, group));
        at->second.required.push_back(e.required(pin, 0, t, group));
      }
    }
  });
  const auto limits = tmap::fanout_limits(b, options.fanout);
  const auto roles = tmap::fanout_roles(b, fanout, cells, gate);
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
    if (primary && (clock || (!in.virtual_data_limits && (!in.virtual_input_buffer.empty())))) {
      continue;
    }
    const auto cap = clock ? options.clock : reset && options.reset ? options.reset : limits[n];
    auto count = nl.sinks_of(n).size();
    if (auto memory = fanout.memory_clocks.find(d); memory != fanout.memory_clocks.end()) {
      count += memory->second.size();
    }
    if (cap >= 2 && count > cap) {
      ++s.over;
      s.excess += count - cap;
    }
  }
  return s;
}

namespace {
double objective(const Score& s, double period, double failing) {
  const auto d = period - s.worst + (failing > 0 ? -s.total / failing : 0);
  return s.area * d * d;
}
}  // namespace
bool ranks_before(const Score& a, const Score& b, double period, double failing) {
  if (period <= 0 || period <= a.worst || period <= b.worst) {
    if (a.worst != b.worst) {
      return a.worst > b.worst;
    }
    return failing > 0 && a.total != b.total ? a.total > b.total : a.area < b.area;
  }
  return objective(a, period, failing) < objective(b, period, failing);
}
bool better(const Score& a, const Score& b, double period, double failing) {
  if (!std::isfinite(a.worst) || !std::isfinite(a.total) || !std::isfinite(a.area)) {
    return false;
  }
  if (period <= 0 || period <= a.worst || period <= b.worst) {
    return ranks_before(a, b, period, failing);
  }
  return objective(a, period, failing) < objective(b, period, failing) * (1 - 1e-9);
}
bool admissible(const Score& s, const Score& ref) {
  // A large design can start with violations far from any window. Accept no
  // new one, but do not let an old one veto every edit.
  constexpr double eps = 1e-6;
  if (s.over > ref.over || s.excess > ref.excess || s.violations > ref.violations || s.electrical > ref.electrical + eps || s.cuts > ref.cuts
      || s.unresolved > ref.unresolved || s.unsupported > ref.unsupported || s.unclocked > ref.unclocked || s.endpoints.size() != ref.endpoints.size()) {
    return false;
  }
  for (const auto& [name, e] : ref.endpoints) {
    auto it = s.endpoints.find(name);
    if (it == s.endpoints.end()) {
      return false;
    }
    const auto& n = it->second;
    if (n.arrivals.size() != e.arrivals.size()) {
      return false;
    }
    for (size_t i = 0; i < e.arrivals.size(); ++i) {
      if (std::isfinite(e.arrivals[i]) && std::isfinite(e.required[i]) && (!std::isfinite(n.arrivals[i]) || !std::isfinite(n.required[i]))) {
        return false;
      }
    }
    if (std::isfinite(e.hold) && (!std::isfinite(n.hold) || n.hold + 0.0001f < std::min(0.f, e.hold))) {
      return false;
    }
    if (std::isfinite(e.setup) && (!std::isfinite(n.setup) || (e.setup >= 0 && n.setup < 0))) {
      return false;
    }
  }
  return true;
}
}  // namespace livehd::ssyn
