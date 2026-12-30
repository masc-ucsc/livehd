// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "size_plan.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <iomanip>
#include <set>
#include <sstream>

#include "core/file_utils.hpp"
#include "core/hash_util.hpp"
#include "pass/timing/window.hpp"
#include "tmap_salt.hpp"

namespace livehd::tmap {
namespace {
using hash_util::combine64;
using hash_util::fnv1a64;
using namespace timing::fast;

// Keep logic identity independent of the order of *other* colors in the
// binding. Changes in the timing environment invalidate all sizing decisions.
uint64_t timing_key(const Report_inputs& in, const Design_size_options& options) {
  const auto& t = *in.critical_targets;
  const auto& w = in.wire;
  auto key = fnv1a64(in.liberty_text, kTmapSrcSalt);
  key = combine64(key, fnv1a64(in.sdc_text));
  for (const auto& [clock, period] : in.setup_periods) {
    key = fnv1a64(std::format(" {}={}", clock, period), key);
  }
  key = combine64(key, fnv1a64(in.hold_liberty_text));
  key = combine64(key, in.physical_clock_tree);
  if (const auto model = in.model.key(); !model.empty()) {
    key = fnv1a64(model, key);
  }
  key = combine64(key, t.size_explicit_cells);
  key = combine64(key, options.size_output_buffers);
  key = combine64(key, options.meet_limits);
  key = combine64(key, options.local_logic | (options.arrival_credit << 1));
  key = combine64(key, static_cast<uint64_t>(options.candidate));
  key = combine64(key, options.frozen_sweeps | (options.frozen_handoff << 8));
  key = fnv1a64(std::format(" {}", in.limit_margin), key);
  key = combine64(key, options.work.per_pin);
  key = combine64(key, options.work.minimum);
  key = combine64(key, in.virtual_data_limits ? 1 + in.virtual_crossings + 2 * in.virtual_outputs : 0);
  key = fnv1a64(
      std::format("{} {} {} {} {}", in.io_load_ff, in.time_unit_ps, in.virtual_input_buffer, in.virtual_input_fanout, static_cast<unsigned>(in.virtual_order)),
      key);
  key = fnv1a64(std::format(" {} {} {} {} {}", options.delay_sweeps, options.area_sweeps, options.max_fanout, options.reset_max, options.cross_boundary), key);
  key = fnv1a64(std::format(" {} {} {} {}", t.window_percent, t.max_cell_percent, t.include_violations, t.record_arcs), key);
  key = fnv1a64(
      std::format(" {} {} {} {} {} {} {}", w.cap_ff_um, w.res_ohm_um, w.utilization, w.color, w.slope_um, w.reference_area_um2, w.reference_liberty_area),
      key);
  key = fnv1a64(std::format(" {} {} {} {} {} {}", w.way_ohm, w.turn_ohm, w.access_um, w.turn_length, w.sharing.pins, w.sharing.metal), key);
  for (const auto& name : in.virtual_input_strengths) {
    key = combine64(key, fnv1a64(name));
  }
  for (const auto& [fanout, length] : w.fanout_um) {
    key = fnv1a64(std::format(" {} {}", fanout, length), key);
  }
  for (const auto& macro : w.macros) {
    key = combine64(key, fnv1a64(macro));
  }
  for (const auto& [master, area] : w.master_area_um2) {
    key = fnv1a64(std::format(" {} {}", master, area), key);
  }
  return key;
}
}  // namespace

bool fails_more(const Clock_report& after, const Clock_report& before) {
  const auto loss = Least_change(before.achievable_period_ps).loss_ps;
  return std::min(0.f, after.wns_ps) + loss < std::min(0.f, before.wns_ps) || after.tns_ps + std::max(loss, -before.tns_ps / 1000) < before.tns_ps;
}

std::optional<Engine::Setup_window> endpoint_window(const Engine& engine, double window_percent, bool& by_endpoint) {
  if (auto window = engine.setup_window(window_percent)) {
    return window;
  }
  if (!(window_percent > 0 && window_percent <= 100)) {
    return std::nullopt;
  }
  const auto& clocks = engine.constraints().clocks;
  std::map<std::pair<size_t, float>, float> worst;  // by capture clock and budget
  struct Check {
    uint32_t pin;
    float slack;
    decltype(worst)::iterator relation;
  };
  std::vector<Check> checks;
  for (const auto pin : engine.endpoint_pins()) {
    const auto slack = engine.endpoint_setup_slack(pin), budget = engine.setup_budget_ps(pin);
    if (!std::isfinite(slack) || !(budget > 0)) {
      continue;
    }
    const auto clock = std::ranges::find(clocks, engine.endpoint_clock(pin), [](const auto& c) -> const auto& { return c.name; }) - clocks.begin();
    const auto at = worst.try_emplace({clock, budget}, slack).first;
    at->second = std::min(at->second, slack);
    checks.push_back({pin, slack, at});
  }
  Engine::Setup_window window;
  for (const auto& [pin, slack, relation] : checks) {
    const auto& [key, least] = *relation;
    const auto budget = key.second;
    const auto limit = timing::window_limit(budget, least, window_percent) + 1e-6 * (double(budget) - std::min(0.f, least));
    window.slack_limit = std::max(window.slack_limit, static_cast<float>(limit));
    if (slack <= limit) {
      window.pins.push_back(pin);
    }
  }
  by_endpoint |= !checks.empty();
  return checks.empty() ? std::nullopt : std::optional{std::move(window)};
}

Size_plan::Size_plan(const Bound_graph& bound, const Groups& groups, const Wire_model& wire, const Report_inputs& in, const Design_size_options& options,
                     bool replay) {
  if (options.settled && !options.settled->empty()) {
    const auto cells = bound.cells_of(*options.settled, "");
    search.resize(groups.size());
    for (uint32_t g = 0; g < groups.size(); ++g) {
      search[g] = !cells[groups[g].front()];
      settled += !search[g];
    }
    return;  // the record is of a search over all modules
  }
  if (options.realized || options.size_passing_path || !options.realized_cells.empty()
      || (options.history.empty() && !options.saved_plan && options.seed_plan.empty()) || options.admit || options.setup_guard >= 0
      || options.recovery_margin_percent > 0 || groups.empty()) {
    return;
  }
  path = options.history;
  saved_plan = options.saved_plan;
  policy = timing_key(in, options);
  const auto& netlist = *bound.netlist;
  const auto& types = netlist.types();
  owner.assign(netlist.cells(), no_index);
  std::map<hhds::Gid, std::vector<uint32_t>> definitions;
  std::vector<uint64_t> identity(netlist.cells());
  // Hierarchical report names add/remove a synthetic wrapper whenever
  // *another* definition gains/loses a namesake. Use definition-local
  // identities here so that an unrelated edit cannot flush every color.
  for (uint32_t c = 0; c < netlist.cells(); ++c) {
    const auto& node = bound.cell_node[c];
    const auto name = node.is_invalid() ? fnv1a64(bound.name(c)) : combine64(fnv1a64(node.get_graph()->get_name()), fnv1a64(node.get_name()));
    // Identical names and masters can have different pin-swap, bypass and footprint permissions.
    identity[c] = combine64(combine64(name, fnv1a64(types.type(netlist.type_of(c)).name)), bound.target_editable(c));
    if (const auto span = netlist.wire_span(c); span.repeater) {
      identity[c] = fnv1a64(std::format(" {} {}", span.front_um, span.behind_um), identity[c]);
    }
  }
  for (uint32_t g = 0; g < groups.size(); ++g) {
    auto& members = definitions[bound.cell_node[groups[g].front()].get_definition_index().gid];
    for (auto c : groups[g]) {
      owner[c] = g;
      identity[c] = combine64(identity[c], members.size());
    }
    members.push_back(g);
  }
  keys.resize(groups.size());
  // Keep the crossing signature separate. A new master in A must not
  // invalidate *all* of B just because one pin of B reads it.
  crossing.resize(groups.size());
  const auto local = [&](uint32_t a, uint32_t b) { return bound.cell_context.empty() || bound.cell_context[a] == bound.cell_context[b]; };
  const auto endpoint = [&](uint32_t pin) {
    const auto c = netlist.cell_of(pin);
    auto key = combine64(identity[c], netlist.local_of(pin));
    // The callback can assign a different tree limit after a change in
    // net roles, even if the global cap and Liberty are unchanged.
    const auto net = netlist.net_of(pin);
    if (net < wire.net_virtual.size() && wire.net_virtual[net].buffer_type != no_index) {
      key = combine64(key, wire.net_virtual[net].fanout);
      if (wire.net_virtual[net].boundary) {
        key = combine64(key, wire.net_virtual[net].boundary);
        key = combine64(key, pin < wire.virtual_local.size() && wire.virtual_local[pin]);
      }
    }
    return key;
  };
  for (auto& [gid, members] : definitions) {
    const auto& first = bound.cell_node[groups[members.front()].front()];
    auto hash = fnv1a64(first.get_graph()->get_name());
    for (auto g : members) {
      hash = combine64(hash, groups[g].size());
      for (auto c : groups[g]) {
        const auto& type = types.type(netlist.type_of(c));
        hash = combine64(hash, identity[c]);
        for (uint32_t i = 0; i < type.pin_count; ++i) {
          const auto pin = netlist.pin(c, i), net = netlist.net_of(pin);
          const auto driver = net == no_index ? no_index : netlist.driver_of(net);
          if (driver == no_index) {
            hash = combine64(hash, no_index);
          } else if (driver == pin) {
            uint64_t outside = 0;  // in any order: an edit elsewhere can number the other colors differently
            for (auto sink : netlist.sinks_of(net)) {
              if (local(c, netlist.cell_of(sink))) {
                hash = combine64(hash, endpoint(sink));
              } else {
                outside += endpoint(sink);
              }
            }
            if (outside) {
              crossing[g] = combine64(crossing[g], outside);
            }
          } else {
            auto& signature = local(c, netlist.cell_of(driver)) ? hash : crossing[g];
            signature = combine64(signature, combine64(i, endpoint(driver)));
          }
        }
      }
    }
    for (uint32_t i = 0; i < members.size(); ++i) {
      keys[members[i]] = {hash, i};
    }
    if (!modules.try_emplace(hash, std::move(members)).second) {
      path.clear();
      saved_plan = nullptr;
      return;
    }
  }

  if (!replay) {
    return;
  }
  // A private warm plan takes priority over the competing mapping. Both must
  // have been sized under the same constraints, timing policy and build.
  const auto private_plan = path.empty() ? std::nullopt : file_utils::read_file(path);
  const auto valid = [&](std::string_view text) {
    const auto end = text.find('\n');
    return end != std::string_view::npos && text.substr(0, end) == std::to_string(fnv1a64(text.substr(end + 1), policy));
  };
  std::string_view data = options.seed_plan;
  from_path = private_plan && valid(*private_plan);
  if (from_path) {
    data = *private_plan;
  } else if (!valid(data)) {
    return;
  }
  std::istringstream stream(std::string(data.substr(data.find('\n') + 1)));
  std::set<uint64_t> hits;
  std::vector<uint64_t> previous(groups.size());
  std::vector<Rewire> moves;
  std::vector<std::pair<uint32_t, std::string>> drives;
  char op;
  while (stream >> op) {
    uint64_t module;
    uint32_t index;
    if (!(stream >> module >> index)) {
      return;
    }
    const auto found = modules.find(module);
    if (op == 'M') {
      if (found != modules.end() && index == found->second.size()) {
        hits.insert(module);
      }
      continue;
    }
    const bool hit = hits.contains(module);
    if (hit && index >= found->second.size()) {
      return;
    }
    if (op == 'C') {
      uint64_t signature;
      if (!(stream >> signature)) {
        return;
      }
      if (hit) {
        previous[found->second[index]] = signature;
      }
    } else if (op == 'R') {
      unsigned a, b, levels;
      if (!(stream >> a >> b >> levels) || a > 255 || b > 255 || levels > 255) {
        return;
      }
      if (hit) {
        moves.push_back({found->second[index], uint8_t(a), uint8_t(b), uint8_t(levels)});
      }
    } else if (op == 'S') {
      std::string type;
      if (!(stream >> std::quoted(type))) {
        return;
      }
      if (hit) {
        drives.emplace_back(found->second[index], std::move(type));
      }
    } else {
      return;
    }
  }
  if (hits.empty() || !stream.eof()) {
    return;
  }
  if (saved_plan) {
    *saved_plan = data;
  }
  connections = std::move(moves);
  sizes = std::move(drives);
  search.resize(groups.size());
  for (uint32_t g = 0; g < groups.size(); ++g) {
    search[g] = !hits.contains(keys[g].first);
    reused += !search[g];
  }
  if (!options.cross_boundary) {
    return;
  }
  // One edge only. Never feed a newly opened boundary back into this walk.
  const auto dirty = search;
  for (uint32_t g = 0; g < groups.size(); ++g) {
    if (!dirty[g] && previous[g] != crossing[g]) {
      ++boundary;
      search[g] = true;
    }
  }
  for (uint32_t n = 0; n < netlist.nets(); ++n) {
    const auto driver = netlist.driver_of(n);
    if (driver == no_index) {
      continue;
    }
    const auto a = owner[netlist.cell_of(driver)];
    if (a == no_index) {
      continue;
    }
    for (auto sink : netlist.sinks_of(n)) {
      const auto b = owner[netlist.cell_of(sink)];
      if (b != no_index && dirty[a] != dirty[b]) {
        const auto clean = dirty[a] ? b : a;
        boundary += !search[clean];
        search[clean] = true;
      }
    }
  }
}

void Size_plan::reopen(const Netlist& netlist, const std::vector<uint32_t>& cells) {
  const auto open = [&](uint32_t cell) {
    if (const auto g = owner[cell]; g != no_index && !search[g]) {
      search[g] = true;
      ++boundary;
    }
  };
  for (const auto c : cells) {
    open(c);
    for (uint32_t i = 0; i < netlist.types().type(netlist.type_of(c)).pin_count; ++i) {
      const auto pin = netlist.pin(c, i), net = netlist.net_of(pin), driver = net == no_index ? no_index : netlist.driver_of(net);
      if (driver == pin) {
        std::ranges::for_each(netlist.sinks_of(net), [&](uint32_t sink) { open(netlist.cell_of(sink)); });
      } else if (driver != no_index) {
        open(netlist.cell_of(driver));
      }
    }
  }
}

void Size_plan::discard() const {
  if (saved_plan) {
    saved_plan->clear();
  }
  if (from_path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
}

void Size_plan::save(const std::vector<Rewire>& edits, const Groups& groups, const std::vector<uint32_t>& original, const Netlist& netlist) const {
  if ((path.empty() && !saved_plan) || (reused == groups.size() && !boundary)) {
    return;
  }
  std::ostringstream out;
  for (const auto& [key, members] : modules) {
    out << "M " << key << ' ' << members.size() << '\n';
  }
  for (const auto& e : edits) {
    const auto [key, ordinal] = keys[e.group];
    out << "R " << key << ' ' << ordinal << ' ' << unsigned(e.i) << ' ' << unsigned(e.j) << ' ' << unsigned(e.levels) << '\n';
  }
  for (uint32_t g = 0; g < groups.size(); ++g) {
    if (crossing[g]) {
      out << "C " << keys[g].first << ' ' << keys[g].second << ' ' << crossing[g] << '\n';
    }
    const auto type = netlist.type_of(groups[g].front());
    if (type != original[g]) {
      const auto [key, ordinal] = keys[g];
      out << "S " << key << ' ' << ordinal << ' ' << std::quoted(netlist.types().type(type).name) << '\n';
    }
  }
  const auto body = std::move(out).str();
  auto text = std::to_string(fnv1a64(body, policy)) + "\n" + body;
  std::error_code ec;
  if (!path.empty()) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (!ec) {
      (void)file_utils::write_file_atomic(path, text);
    }
  }
  if (saved_plan) {
    *saved_plan = std::move(text);
  }
}

}  // namespace livehd::tmap
