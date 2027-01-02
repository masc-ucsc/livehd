// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#include "design_sizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "cell_netlist.hpp"
#include "design_fanout.hpp"
#include "frozen_sizer.hpp"
#include "pass/timing/arrival_schedule.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/critical_targets.hpp"
#include "pass/timing/window.hpp"
#include "size_plan.hpp"
#include "truth.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;

constexpr uint32_t kNone = fast::no_index;
constexpr float kSame = 0.001f;  // um2 or fF: the same number after another order of float sums
constexpr size_t kCorner = 0; // the setup corner of the session
constexpr size_t kPathsPerSet = 4;   // the first round of local sizing changes one cell on each of as many late paths and times them together
constexpr size_t kPathLimit = 32;    // it ends after as many paths and trials in a row without a gain
constexpr float kMostGain = .6f;     // of the best estimate: the smallest strength with that much is tried
constexpr double kExcessBand = .01;  // what sizing may add to the excess on the pins that are over a limit already
constexpr unsigned kTries =
    2; // drive strengths the timer judges for one cell in one sweep
constexpr float kSweepGain = 0.005f; // of the total negative slack: a delay
                                     // sweep that gains less is the last

// Two input pins of a cell that read the same way: the function is the same
// after they trade nets.
struct Alike {
  uint32_t a = 0, b = 0; // pins of the timer's cell type
  uint8_t i = 0, j = 0;  // pins of the mapper's cell
};

struct Size {
  uint32_t type = 0; // of the timer
  uint32_t gate = 0; // of the mapper's library
  float area = 0;
};

// The existing declaration follows declare_cell's port rule for `type`: a new
// subnode keeps every edge on its pin.
bool same_ports(const hhds::GraphIO &io, const synth::Cell_type &type) {
  const auto &in = io.get_input_pin_decls();
  if (in.size() != type.inputs.size()) {
    return false;
  }
  for (size_t k = 0; k < in.size(); ++k) {
    if (in[k].name != type.inputs[k] ||
        in[k].port_id != static_cast<hhds::Port_id>(k + 1)) {
      return false;
    }
  }
  const auto &out = io.get_output_pin_decls();
  return out.size() == 1 && out.front().name == type.output && out.front().port_id == static_cast<hhds::Port_id>(in.size() + 1);
}

// The values of net or pin `at`, one per corner, appended to `out`. A wire table
// may be empty (no wire model) or end before a net a move created: no wire.
void wire_slice(size_t corners, const std::vector<float> &values, uint32_t at, std::vector<float> &out) {
  if (values.size() >= (static_cast<size_t>(at) + 1) * corners) {
    out.insert(out.end(), values.begin() + static_cast<ptrdiff_t>(at * corners), values.begin() + static_cast<ptrdiff_t>((at + 1) * corners));
  } else {
    out.insert(out.end(), corners, 0.f);
  }
}

// The wire of a net for Engine::set_net.
struct Net_wire {
  std::vector<float> cap, delay, slew, resistance;
  std::vector<float> near, far, spread;  // of a wire that was solved, where the timer counts them

  void add_net(const fast::Wire_model& wire, size_t corners, uint32_t net) {
    wire_slice(corners, wire.net_cap_ff, net, cap);
    if (!wire.far_res_kohm.empty()) {
      wire_slice(corners, wire.near_cap_ff, net, near);
      wire_slice(corners, wire.far_res_kohm, net, far);
    }
  }
  // The wire that this pin has now, for the next sink.
  void add_sink(const fast::Wire_model& wire, size_t corners, uint32_t pin) {
    wire_slice(corners, wire.sink_delay_ps, pin, delay);
    wire_slice(corners, wire.sink_slew_ps, pin, slew);
    wire_slice(1, wire.sink_res_kohm, pin, resistance);
    if (!wire.sink_spread_ps.empty()) {
      wire_slice(corners, wire.sink_spread_ps, pin, spread);
    }
  }
  [[nodiscard]] fast::Engine::Solved_wire solved() const { return {near, far, spread}; }
  // Another wire than the one that was solved: its driver sees the whole load.
  void unsolved() {
    near.clear();
    far.clear();
    spread.clear();
  }
};

} // namespace

// When rebuilding the wire estimates invalidates a joint transaction,
// keep its identity bypasses available for validation. Indices
// of the timing netlist cease to be meaningful after rebinding.
struct Bypasses {
  using Key = std::pair<hhds::Gid, hhds::Nid>;
  std::vector<Key> branches;
  std::map<Key, std::string> drives;
  bool independent_only = false;
  bool dependent = false;
};

static std::optional<Design_size_stats> try_sizing(hhds::GraphLibrary& library, std::string_view top, const fast::Report_inputs& inputs,
                                                   const Match_library& cells, const Design_size_options& asked, bool replay, Bypasses& bypasses) {
  const bool isolate = !bypasses.branches.empty();
  auto options = asked;
  Design_size_stats stats;
  if (!inputs.critical_targets) {
    return stats;
  }
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("design sizing: no module {}", top));
  }
  const bool realization = options.realized || options.size_passing_path || !options.realized_cells.empty();
  const bool recovery = options.recovery_margin_percent > 0 && inputs.critical_targets->max_cell_percent > 0;
  // A zero design cap leaves data flat. Redundant stages can still go in
  // final recovery, subject to local, SDC and Liberty limits.
  const bool collapse = options.max_fanout >= 2 || (recovery && !options.max_fanout);
  // The final delay pass must not hoist critical inputs when a fanout cap
  // is supplied just for collapsing off-critical trees.
  const bool hoist_inputs = !recovery && options.max_fanout >= 2;
  fast::Fanout_binding binding;
  fast::Synth_timing session(*io->get_graph(), inputs, &binding);
  stats.evaluations = 1;
  const auto &bound = session.bound();
  auto &netlist = *bound.netlist;
  const auto &types = netlist.types();

  // One ledger per independent cover. Full evaluation replaces the engine,
  // so carry the spent work across sweeps. Never refund rejected edits.
  stats.work_limit = options.work.for_pins(netlist.pins());
  // Use the existing BSYN crossover from the small-design allowance to
  // per-pin work. An explicit work limit only controls admission, never
  // the choice of algorithm. Do not change the scope of a handoff pass.
  constexpr auto automatic = Timing_budget::bsyn();
  const bool bounded = options.candidate == Candidate_sizing::bounded
                       || (options.candidate == Candidate_sizing::automatic && automatic.for_pins(netlist.pins()) > automatic.minimum);
  const auto percent = inputs.critical_targets->window_percent;
  const auto setup_window = [&] { return endpoint_window(session.engine(), percent, stats.endpoint_window); };
  const auto initial_window = options.local_logic || bounded ? setup_window() : std::nullopt;
  if (bounded && initial_window && !realization && !recovery && !options.meet_limits && !options.arrival_credit && !options.local_logic
      && !options.size_output_buffers && !options.joint_timing && !options.area_priority) {
    options.local_logic = stats.bounded_candidate = true;
  }
  if (options.candidate != Candidate_sizing::full && !options.local_logic) {
    options.seed_plan = {};
    options.saved_plan = nullptr;
    options.candidate = Candidate_sizing::full;
  }
  uint64_t spent = 0;
  const auto work = [&] { return spent + session.engine().edit_work(); };
  std::optional<fast::Star_estimate> star;
  // Buffer trees that are only planned follow the loads and the drivers. A resize is timed with the tree that the next evaluation from
  // scratch gives its nets, or the sweeps sell slack that the design does not have.
  const auto follow_trees = [&] { session.engine().replan_edited_trees(inputs.placed != nullptr || inputs.virtual_data_limits); };
  follow_trees();
  const auto exhausted = [&](uint64_t limit) {
    if (limit == 0 || work() < limit) {
      return false;
    }
    stats.work_limited = true;
    return true;
  };
  const auto out_of_work = [&] { return exhausted(stats.work_limit); };

  // The drive strengths of every cell type: one function over the same pins in
  // the same order, smallest first.
  // set_subnode retains the numeric IDs of all connected pins. Check both
  // ends of a swap: a master already declared during placement can number
  // its pins differently, even when their Liberty names agree.
  std::vector<bool> matching_ports(cells.size(), true);
  for (uint32_t gate = 0; gate < cells.size(); ++gate) {
    const auto& cell = cells.cells().type(gate);
    if (const auto declared = library.find_io(cell.name)) {
      matching_ports[gate] = same_ports(*declared, cell);
    }
  }
  std::vector<uint32_t> ladder_of(types.types(), kNone);
  std::vector<std::vector<Size>> ladders;
  {
    std::vector<bool> seen(cells.size());
    for (uint32_t gate = 0; gate < cells.size(); ++gate) {
      if (seen[gate]) {
        continue;
      }
      std::map<std::tuple<std::vector<std::string>, std::string, std::string>, std::vector<Size>> by_pins;
      for (const auto id : cells.sizes(gate)) {
        seen[id] = true;
        if (!matching_ports[id]) {
          continue;
        }
        if (const auto type = types.find(cells.gate(id).name); type != kNone) {
          const auto &cell = cells.cells().type(id);
          by_pins[{cell.inputs, cell.output, options.row ? options.row(cell.name) : std::string{}}].push_back({type, id, types.type(type).area});
        }
      }
      seen[gate] = true;
      for (auto &[pins, list] : by_pins) {
        if (list.size() < 2) {
          continue;
        }
        std::stable_sort(
            list.begin(), list.end(),
            [](const Size &a, const Size &b) { return a.area < b.area; });
        for (const auto &size : list) {
          ladder_of[size.type] = static_cast<uint32_t>(ladders.size());
        }
        ladders.push_back(std::move(list));
      }
    }
  }
  const auto gate_of = gates_of(types, cells);

  // Register strengths share Liberty pin names, but an existing GraphIO
  // may number them differently. Replacing a subnode preserves port IDs.
  std::vector<const std::vector<liberty::Dff_cell>*> registers_of(types.types(), nullptr);
  std::vector<std::vector<liberty::Dff_cell>> by_row;
  if (options.row) {
    for (const auto& ladder : options.register_ladders) {
      std::map<std::string, std::vector<liberty::Dff_cell>> rows;
      for (const auto& cell : ladder) {
        rows[options.row(cell.name)].push_back(cell);
      }
      std::ranges::move(rows | std::views::values, std::back_inserter(by_row));
    }
  }
  for (const auto& ladder : options.row ? std::span<const std::vector<liberty::Dff_cell>>(by_row) : options.register_ladders) {
    for (const auto& cell : ladder) {
      const auto decl = library.find_io(cell.name);
      if (decl && !has_dff_ports(*decl, cell)) {
        continue;
      }
      if (const auto type = types.find(cell.name); type != kNone && types.type(type).sequential) {
        registers_of[type] = &ladder;
      }
    }
  }
  std::map<std::pair<hhds::Gid, hhds::Nid>, std::vector<uint32_t>> register_cells;
  std::map<std::pair<hhds::Gid, hhds::Nid>, uint32_t> register_start;  // the type of each register that changed

  // A comparison changes only masters. Building the structural edit
  // indexes here would walk the fanout of every net for every candidate.
  const auto net_limits = stats.bounded_candidate
                              ? std::vector<uint32_t>{}
                              : fanout_limits(bound, recovery && !options.max_fanout ? std::numeric_limits<uint32_t>::max() : options.max_fanout);
  const auto roles = stats.bounded_candidate ? std::vector<uint8_t>{} : fanout_roles(bound, binding, cells, gate_of);
  // A clock net answers to the clock caps (the stages under a gate, the leaves), which are not the data cap
  // and which the export check holds it to: no move here hands it a load.
  const auto clock_net = [&](uint32_t net) { return net < roles.size() && (roles[net] & attrs::signal_clock); };
  const auto fanout_limit = [&](uint32_t net) {
    const auto sdc = session.engine().constraints().max_fanout;
    if ((realization || recovery) && sdc >= 1 && sdc < net_limits.at(net) && !(roles[net] & attrs::signal_reset)) {
      return static_cast<uint32_t>(sdc);
    }
    return options.reset_max && net < roles.size() && (roles[net] & attrs::signal_reset) && !(roles[net] & attrs::signal_clock) ? options.reset_max
                                                                                                                                : net_limits.at(net);
  };
  // A finished cell changes neither its size nor its place.
  const auto settled = options.settled && !options.settled->empty() ? bound.cells_of(*options.settled, top) : std::vector<bool>{};
  const auto finished = [&](uint32_t c) -> bool { return !settled.empty() && settled[c]; };
  // Explicit gates participate in drive selection only. They are never tree
  // stages to bypass, pin-swap candidates or input-complemented twins.
  std::vector<bool> explicit_cell(netlist.cells());
  const auto sizable_target = [&](uint32_t c) { return bound.target_editable(c, inputs.critical_targets->size_explicit_cells); };
  // The occurrences of one definition cell are one decision.
  std::vector<std::vector<uint32_t>> groups;
  std::vector<uint32_t> original;
  std::vector<std::vector<Alike>>
      alike_of; // of a group: the pin pairs that may trade nets
  // By the definition node, the value a Critical_target carries: the snapshot
  // holds no index of this binding.
  // Keep visit order in groups and use the table for lookup only.
  absl::flat_hash_map<std::pair<hhds::Gid, hhds::Nid>, uint32_t> index;
  {
    for (uint32_t c = 0; c < netlist.cells(); ++c) {
      const auto &node = bound.cell_node[c];
      explicit_cell[c] = node.is_valid() && node.attr(attrs::user_cell).has();
      const auto type = netlist.type_of(c);
      if (registers_of[type] && node.is_valid() && !explicit_cell[c] && sizable_target(c) && !finished(c)) {
        const auto key = node.get_definition_index();
        register_cells[{key.gid, key.value}].push_back(c);
      }
      if (node.is_invalid() || gate_of[type] == kNone || !sizable_target(c)) {
        continue;
      }
      const auto key = node.get_definition_index();
      auto [found, fresh] = index.try_emplace(std::pair{key.gid, key.value}, kNone);
      if (fresh) {
        const auto &gate = cells.gate(gate_of[type]);
        const auto &ports = cells.cells().type(gate_of[type]);
        std::vector<Alike> alike;
        for (unsigned i = 0; !options.local_logic && !explicit_cell[c] && i < gate.pins; ++i) {
          for (unsigned j = i + 1; j < gate.pins; ++j) {
            const auto a = netlist.pin(c, ports.inputs[i]),
                       b = netlist.pin(c, ports.inputs[j]);
            if (gate.pins <= kMaxLeaves &&
                swap_vars(gate.truth, i, j) == gate.truth && a != kNone &&
                b != kNone) {
              alike.push_back({netlist.local_of(a), netlist.local_of(b),
                               static_cast<uint8_t>(i),
                               static_cast<uint8_t>(j)});
            }
          }
        }
        if (matching_ports[gate_of[type]] && (ladder_of[type] != kNone || !alike.empty() || (collapse && !explicit_cell[c]))) {
          found->second = static_cast<uint32_t>(groups.size());
          groups.emplace_back();
          original.push_back(type);
          alike_of.push_back(std::move(alike));
          stats.sizable += ladder_of[type] != kNone ? 1 : 0;
        }
      }
      if (found->second == kNone) {
        continue;
      }
      groups[found->second].push_back(c);
    }
  }
  // The mapper may choose freely among equal functions. A named instance
  // also keeps its Liberty footprint, even if another family has the same pins.
  const auto compatible = [&](uint32_t group, uint32_t type) {
    return !explicit_cell[groups[group].front()] || cells.gate(gate_of[original[group]]).footprint == cells.gate(gate_of[type]).footprint;
  };
  const auto sizes = [&](uint32_t group, uint32_t type) {
    return ladders[ladder_of[type]]
           | std::views::filter([&, group](const Size& size) { return !finished(groups[group].front()) && compatible(group, size.type); });
  };
  const auto area = [&] {
    double sum = 0;
    for (uint32_t c = 0; c < netlist.cells(); ++c) {
      if (!bound.cell_node[c].is_invalid()) {
        sum += types.type(netlist.type_of(c)).area;
      }
    }
    return sum;
  };
  stats.area_before = stats.area_after = area();
  stats.wns_before_ps = session.engine().wns();
  stats.tns_before_ps = session.engine().tns();
  std::optional<fast::Report> before_realization;
  std::vector<std::pair<uint32_t, float>> hold_floors;
  if (options.local_logic || recovery || (realization && options.max_fanout >= 2)) {
    before_realization = session.engine().report();
  }
  if (recovery || (inputs.placed && (options.local_logic || options.joint_timing))) {
    const auto& engine = session.engine();
    for (const auto pin : engine.endpoint_pins()) {
      if (const auto slack = engine.hold_slack(pin); std::isfinite(slack)) {
        hold_floors.emplace_back(pin, std::min(0.f, slack));
      }
    }
  }
  // The guard band around the critical path, in ps of the longest clock.
  float longest = 0;
  for (const auto& clock : session.engine().constraints().clocks) {
    if (std::isfinite(clock.period_ps)) {
      longest = std::max(longest, clock.period_ps);
    }
  }
  const auto window = longest * static_cast<float>(inputs.critical_targets->window_percent / 100);
  const auto [gain_ps, tie_ps, loss_ps] = Least_change(session.engine());
  if (options.size_passing_path && inputs.setup_periods.empty() && longest > 0 && stats.wns_before_ps >= window) {
    options.recover_area();  // more speed is worth nothing
  }

  // A protected sweep checks every journaled endpoint change since its
  // mark, including intermediate edits. Keep those checkpoints intact.
  // Otherwise time a pair of rewires or a definition-wide resize once.
  const auto batch_edit = [&](fast::Engine &engine, bool already_joint = false) {
    using Batch = std::optional<fast::Engine::Edit_group>;
    return already_joint || options.setup_guard < 0 ? Batch(std::in_place, engine) : Batch{};
  };
  const auto resize = [&](fast::Engine &engine, uint32_t group, uint32_t type) {
    const auto edits = batch_edit(engine);
    for (const auto c : groups[group]) {
      engine.resize_cell(c, type);
    }
  };
  // The electrical limits exceeded on the pins the cells of a group load or
  // drive. Stop at the first excess above the allowed count. Only a
  // baseline measurement needs the complete count. `excess` adds up by how much.
  constexpr unsigned all_limits = std::numeric_limits<unsigned>::max();
  const auto electrical_at = [&](fast::Engine& engine, std::span<const uint32_t> edited, unsigned limit, double* excess = nullptr) {
    unsigned count = 0;
    const auto add = [&](uint32_t pin) {
      const auto over = engine.trial_electrical(pin);
      count += over.count;
      if (excess) {
        *excess += over.excess;
      }
    };
    for (const auto c : edited) {
      const auto pins = types.type(netlist.type_of(c)).pin_count;
      for (uint32_t local = 0; local < pins; ++local) {
        const auto pin = netlist.pin(c, local);
        const auto net = netlist.net_of(pin);
        add(pin);
        if (count > limit) {
          return count;
        }
        if (net == kNone) {
          continue;
        }
        if (netlist.is_driver(pin)) {
          if ((realization || recovery) && gate_of[netlist.type_of(c)] != kNone) {
            const auto& fanout = cells.gate(gate_of[netlist.type_of(c)]).max_fanout;
            count += fanout && netlist.sinks_of(net).size() > *fanout;
          }
          for (const auto sink : netlist.sinks_of(net)) {
            add(sink);
            if (count > limit) {
              return count;
            }
          }
        } else if (const auto driver = netlist.driver_of(net);
                   driver != kNone) {
          add(driver);
        }
      }
    }
    return count;
  };
  const auto electrical = [&](fast::Engine& engine, uint32_t group, unsigned limit = 0) { return electrical_at(engine, groups[group], limit); };
  // What one more fF costs at a driver pin: the largest gain of its delay arcs
  // at the present slews and load.
  const auto load_slope = [&](const fast::Engine &engine, uint32_t driver) {
    const auto cell = netlist.cell_of(driver);
    const auto type = netlist.type_of(cell);
    const auto load = engine.net_load_ff(netlist.net_of(driver), kCorner);
    float slope = 0;
    for (const auto &arc : types.arcs_into(type, netlist.local_of(driver))) {
      if (arc.kind != fast::Arc_kind::combinational &&
          arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      const auto from = netlist.pin(cell, arc.from);
      for (unsigned out = 0; out < 2; ++out) {
        if (const auto table = types.table(arc, kCorner, 0, out);
            table != kNone) {
          const auto slew = std::max(engine.slew(from, kCorner, 0),
                                     engine.slew(from, kCorner, 1));
          const auto at = [&](float l) {
            return types.lookup(
                table, {std::isfinite(slew) ? slew : 0.f, l, 0.f, 0.f});
          };
          slope = std::max(slope, at(load + 1) - at(load));
        }
      }
    }
    return slope;
  };
  // The late arrival at the outputs of cell `c` if it were of `type`, and if
  // its pins `a` and `b` traded nets, from the timer's present arrivals, slews
  // and loads: its own arcs at the load of its net, and for each input what its
  // driver gains or loses with the pin capacitance. An estimate that ranks the
  // moves of a cell; the timer judges the one that is tried.
  const auto arrival_as = [&](const fast::Engine &engine, uint32_t c,
                              uint32_t type, uint32_t a = kNone,
                              uint32_t b = kNone) {
    const auto current = netlist.type_of(c);
    if (types.type(type).pin_count != types.type(current).pin_count) {
      return std::numeric_limits<float>::infinity();
    }
    float worst = -std::numeric_limits<float>::infinity();
    for (uint32_t local = 0; local < types.type(type).pin_count; ++local) {
      const auto out = netlist.pin(c, local);
      if (!netlist.is_driver(out)) {
        continue;
      }
      const auto load = engine.net_load_ff(netlist.net_of(out), kCorner);
      for (const auto &arc : types.arcs_into(type, local)) {
        if (arc.kind != fast::Arc_kind::combinational) {
          continue;
        }
        // The pin whose net this one reads: its own, or the other of a trade.
        const auto source = arc.from == a ? b : arc.from == b ? a : arc.from;
        const auto in = netlist.pin(c, source);
        float shift = 0;
        if (const auto net = netlist.net_of(in); net != kNone) {
          const auto more = types.pin_cap(type, arc.from, kCorner, 0) -
                            types.pin_cap(current, source, kCorner, 0);
          if (const auto driver = netlist.driver_of(net);
              driver != kNone && more != 0) {
            shift = load_slope(engine, driver) * more;
          }
        }
        for (unsigned to = 0; to < 2; ++to) {
          const auto table = types.table(arc, kCorner, 0, to);
          if (table == kNone) {
            continue;
          }
          for (unsigned from = 0; from < 2; ++from) {
            if ((arc.sense == fast::Sense::positive && from != to) ||
                (arc.sense == fast::Sense::negative && from == to)) {
              continue;
            }
            const auto at = engine.arrival(in, kCorner, from);
            if (std::isfinite(at)) {
              worst = std::max(
                  worst,
                  at + shift +
                      types.lookup(table, {engine.slew(in, kCorner, from), load,
                                           0.f, 0.f}));
            }
          }
        }
      }
    }
    return worst;
  };
  // The worst slack at the outputs of a cell; not finite for a cell without a
  // timed path.
  const auto slack_of = [&](const fast::Engine &engine, uint32_t c) {
    float slack = std::numeric_limits<float>::infinity();
    bool timed = false;
    for (uint32_t local = 0; local < types.type(netlist.type_of(c)).pin_count;
         ++local) {
      if (const auto pin = netlist.pin(c, local); netlist.is_driver(pin)) {
        const auto at = engine.slack(pin);
        timed = timed || std::isfinite(at);
        slack = std::min(slack, at);
      }
    }
    return timed ? slack : std::numeric_limits<float>::quiet_NaN();
  };
  // A type the netlist refuses for a cell of another (other arcs behind the
  // same pins) is not tried again.
  std::set<std::pair<uint32_t, uint32_t>> refused;
  const auto attempt = [&](fast::Engine &engine, size_t mark, uint32_t group, uint32_t from, uint32_t to) {
    if (refused.contains({from, to})) {
      return false;
    }
    try {
      resize(engine, group, to);
    } catch (const std::exception &) {
      engine.rollback(mark);
      refused.emplace(from, to);
      return false;
    }
    ++stats.trials;
    return true;
  };
  // The wire of a net whose loads change, as the next full evaluation estimates it. It is as long as the colors on it are
  // large, so what a buffer leaves behind in front of another color can be much longer than the two nets it joins.
  const auto estimate = [&](uint32_t driver, std::span<const uint32_t> sinks, Net_wire& wires) {
    if (!inputs.wire.active() || inputs.clock_plan || sinks.empty()) {
      return;  // the values it had
    }
    if (!star) {
      auto wire = inputs.wire;
      wire.regions = session.wire_regions();
      star.emplace(netlist, wire, bound.cell_context, bound.cell_place);
    }
    star->net(netlist, driver, sinks, wires.cap, wires.resistance);
    std::ranges::fill(wires.delay, 0.f);
    std::ranges::fill(wires.slew, 0.f);
    wires.unsolved();
  };
  // A net with other loads has the estimate of a star here, which can be several times slower than the wire that the placement gives it. A
  // tree planned for that delay would make the edit look free: the placement has no reason to build one. A net that has a tree is planned
  // again, because more loads need more stages.
  const auto set_net = [&](fast::Engine& engine, uint32_t driver, std::span<const uint32_t> sinks, const Net_wire& wires) {
    struct Fixed_trees {
      fast::Engine* engine;
      explicit Fixed_trees(fast::Engine* placed) : engine(placed) { follow(false); }
      ~Fixed_trees() { follow(true); }
      void follow(bool on) const {
        if (engine) {
          engine->replan_edited_trees(on);
        }
      }
    };
    const bool direct = !engine.timed_as_tree(netlist.net_of(driver));
    const Fixed_trees fixed(inputs.placed && direct ? &engine : nullptr);
    engine.set_net(driver, sinks, wires.cap, wires.delay, wires.slew, wires.resistance, wires.solved());
  };
  // Pins `a` and `b` of every occurrence trade nets. False when an occurrence
  // cannot: a pin without a driven net, or a net that would reach its new pin
  // before its driver in the timer's order. The caller rolls back.
  const auto trade = [&](fast::Engine &engine, uint32_t group, uint32_t a,
                         uint32_t b) {
    const auto edits = batch_edit(engine);
    struct Net {
      uint32_t driver = kNone;
      std::vector<uint32_t> sinks;
      Net_wire wires;
    };
    const size_t corners = types.corners();
    for (const auto c : groups[group]) {
      const std::array pins{netlist.pin(c, a), netlist.pin(c, b)};
      const std::array nets{netlist.net_of(pins[0]), netlist.net_of(pins[1])};
      if (nets[0] == kNone || nets[1] == kNone) {
        return false;
      }
      if (nets[0] == nets[1]) {
        continue;
      }
      std::array<Net, 2> next; // both read before either changes
      const auto &wire = engine.wire();
      for (size_t k = 0; k < 2; ++k) {
        auto &net = next[k];
        net.driver = netlist.driver_of(nets[k]);
        if (net.driver == kNone) {
          return false;
        }
        net.wires.add_net(wire, corners, nets[k]);
        for (const auto sink : netlist.sinks_of(nets[k])) {
          net.sinks.push_back(sink == pins[k] ? pins[1 - k] : sink);
          net.wires.add_sink(wire, corners, sink);
        }
      }
      for (auto& net : next) {
        estimate(net.driver, net.sinks, net.wires);
      }
      try {
        for (const auto &net : next) {
          set_net(engine, net.driver, net.sinks, net.wires);
        }
      } catch (const std::domain_error &) {
        return false;
      }
    }
    return true;
  };
  // A kept connection change of a group, in order, as mapper pins: two inputs
  // that traded nets, or one input that moved `levels` tree cells up (1: above
  // a buffer, 2: above an inverter pair). Kept in the order the timer took
  // them: a move reads the connections the moves before it left.
  std::vector<bool> dissolved(groups.size());
  size_t unchecked = 0;  // changes that local sizing and the repair of limits kept since the last evaluation
  // A netlist can keep the buffer trees that an earlier step planned for it (Synth_timing::tree_plan). They follow the edits here, and
  // can be put in order for the slacks that a sweep starts with.
  const auto evaluate = [&](bool order = false) {
    ++stats.evaluations;
    unchecked = 0;
    star.reset();
    spent = work();
    stats.tree_work.add(session.engine().tree_work());
    std::vector<uint8_t> retired;
    if (options.joint_timing && inputs.wire.color) {
      retired.resize(netlist.cells());
      for (uint32_t group = 0; group < groups.size(); ++group) {
        if (dissolved[group]) {
          for (auto c : groups[group]) {
            retired[c] = 1;
          }
        }
      }
    }
    session.keep_trees();  // the edits were timed with these. Planned from scratch, the trees of a whole design can lose more than a sweep gains
    session.evaluate({}, retired);
    if (order && !recovery) {
      session.improve_trees({}, retired);
    }
    follow_trees();
  };
  // A primary input has no driver arc to penalize pin capacitance. Preserve
  // the load budget of a folded branch through the subsequent delay sweeps.
  std::vector<bool> folded_input(groups.size());
  std::vector<bool> fixed_pins(groups.size()); // a trade was refused
  std::vector<Rewire> rewires;

  // The tree cell an input reads and the net in front of it: a buffer (one
  // level), or the second inverter of a pair whose first inverter is in the
  // same definition (two levels). Every cell passed on is in the definition of
  // `c`, so the move is the same in every occurrence; the net in front is
  // driven, and stays at or under the fanout cap.
  struct Above {
    uint32_t net = kNone; // the net the input moves to
    uint8_t levels = 0;
    uint32_t last = kNone; // last tree cell crossed
    uint32_t twin = kNone; // above a lone inverter: the cell's type with that
                           // input complemented
  };
  // The type of a cell with its input `i` (a mapper pin) complemented: same
  // pins in the same order, the nearest in area (XOR2 <-> XNOR2, NAND2 <->
  // NAND2B where the library has them). kNone: none, or the function ignores
  // the pin.
  std::map<std::pair<uint32_t, unsigned>, uint32_t> twins;
  const auto twin_of = [&](uint32_t type, unsigned i) {
    const auto [at, fresh] = twins.try_emplace({type, i}, kNone);
    if (!fresh || gate_of[type] == kNone) {
      return at->second;
    }
    const auto &me = cells.cells().type(gate_of[type]);
    if (me.inputs.size() > kMaxLeaves || i >= me.inputs.size() ||
        me.truth == 0) {
      return at->second;
    }
    const auto want = flip_var(me.truth, i);
    if (want == me.truth) {
      return at->second;
    }
    double gap = std::numeric_limits<double>::infinity();
    for (uint32_t gate = 0; gate < cells.size(); ++gate) {
      const auto &other = cells.cells().type(gate);
      if (!matching_ports[gate] || other.truth != want || other.inputs != me.inputs || other.output != me.output) {
        continue;
      }
      if (const auto t = types.find(cells.gate(gate).name);
          t != kNone && std::abs(other.area - me.area) < gap) {
        gap = std::abs(other.area - me.area);
        at->second = t;
      }
    }
    return at->second;
  };
  const auto definition_of = [&](uint32_t c) {
    return bound.cell_node[c].is_invalid()
               ? hhds::Gid{}
               : bound.cell_node[c].get_definition_index().gid;
  };
  const auto tree_kind =
      [&](uint32_t cell) -> int { // 1: buffer, -1: inverter, 0: neither
    const auto gate = gate_of[netlist.type_of(cell)];
    // A reader can bypass an upstream stage even when that stage has no sizing group.
    if (gate == kNone || !bound.movable(cell)) {
      return 0;
    }
    return cells.cells().is_identity(gate)   ? 1
           : cells.cells().is_inverter(gate) ? -1
                                             : 0;
  };
  const auto input_net = [&](uint32_t cell) { // of a single-input cell
    const auto gate = gate_of[netlist.type_of(cell)];
    const auto pin = netlist.pin(cell, cells.cells().type(gate).inputs.front());
    return pin == kNone ? kNone : netlist.net_of(pin);
  };
  // Timing flattens masks, concats and other wiring. Replay can only walk
  // direct graph edges. Track accepted pin changes until we publish them,
  // once per definition even when the timer has multiple occurrences.
  const auto input_key = [&](uint32_t c, unsigned i) {
    const auto key = bound.cell_node[c].get_definition_index();
    return std::tuple{key.gid, key.value, i};
  };
  std::map<decltype(input_key(0, 0)), hhds::Node_class> pending;
  const auto source_of = [&](uint32_t c, unsigned i) {
    if (auto it = pending.find(input_key(c, i)); it != pending.end()) {
      return it->second;
    }
    const auto &port = cells.cells().type(gate_of[netlist.type_of(c)]).inputs[i];
    const auto driver = bound.cell_node[c].get_sink_pin(port).get_driver_pin();
    return driver.is_invalid() ? hhds::Node_class{} : driver.get_master_node();
  };
  // Moving an individual pin or transferring polarity still requires a local graph edge.
  const auto primary_net = [&](uint32_t net) {
    const auto source = binding.sources.find(netlist.driver_of(net));
    return source != binding.sources.end() && source->second.primary;
  };
  const auto local_stage = [&](uint32_t c, bool allow_primary = false) {
    if (!realization && !recovery) {
      return true;
    }
    const auto net = input_net(c);
    if (net == kNone || netlist.driver_of(net) == kNone || (roles[net] & (attrs::signal_clock | attrs::signal_reset))) {
      return false;
    }
    const auto same = [&](uint32_t other) {
      return definition_of(other) == definition_of(c) && bound.cell_context[other] == bound.cell_context[c] && bound.cell_color[other] == bound.cell_color[c];
    };
    const auto out = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output);
    // A top input has no sending color. Its loads still have to stay within
    // the same receiver, including in every occurrence of a shared definition.
    if ((!same(netlist.cell_of(netlist.driver_of(net))) && !(allow_primary && primary_net(net))) || out == kNone || netlist.net_of(out) == kNone) {
      return false;
    }
    return std::ranges::all_of(netlist.sinks_of(netlist.net_of(out)), [&](auto sink) {
      const auto reader = netlist.cell_of(sink);
      return netlist.type_of(reader) == fast::Cell_types::output_port_type || same(reader);
    });
  };
  const auto above = [&](uint32_t c, uint32_t pin, unsigned i, bool primary = false) -> Above {
    const auto net = netlist.net_of(pin);
    if (options.max_fanout < 2 || net == kNone || explicit_cell[c]) {
      return {};
    }
    const auto driver = netlist.driver_of(net);
    if (driver == kNone) {
      return {};
    }
    const auto first = netlist.cell_of(driver);
    const auto home = definition_of(c);
    const auto kind = tree_kind(first);
    if (kind == 0 || !local_stage(first, primary) || definition_of(first) != home || bound.cell_context[first] != bound.cell_context[c]
        || source_of(c, i) != bound.cell_node[first]) {
      return {};
    }
    Above up{input_net(first), 1, first};
    if (primary && (kind < 0 || !primary_net(up.net))) {
      return {};
    }
    if (kind < 0) {
      if (up.net == kNone || netlist.driver_of(up.net) == kNone) {
        return {};
      }
      // The pair, else the lone inverter absorbed by the cell's
      // input-complemented twin.
      const auto second = netlist.cell_of(netlist.driver_of(up.net));
      if (tree_kind(second) < 0 && definition_of(second) == home &&
          bound.cell_context[second] == bound.cell_context[c] &&
          source_of(first, 0) == bound.cell_node[second]) {
        up = {input_net(second), 2, second};
      } else if (const auto twin = twin_of(netlist.type_of(c), i);
                 twin != kNone) {
        up.twin = twin;
      } else {
        return {};
      }
    }
    if (up.net == kNone || netlist.driver_of(up.net) == kNone || clock_net(up.net) || netlist.sinks_of(up.net).size() >= fanout_limit(up.net)) {
      return {};
    }
    return up;
  };
  // Every occurrence of the group moves its input `local` up: it leaves its net
  // and joins the one in front. False when an occurrence cannot; the caller
  // rolls back.
  const auto hoist = [&](fast::Engine& engine, uint32_t group, uint32_t local, unsigned i, const Above& want, bool primary = false) {
    const auto edits = batch_edit(engine, primary);
    const size_t corners = types.corners();
    const auto &wire = engine.wire();
    for (const auto c : groups[group]) {
      const auto pin = netlist.pin(c, local);
      const auto up = above(c, pin, i, primary);
      if (up.levels != want.levels || up.twin != want.twin) {
        return false;
      }
      if (up.twin != kNone) {
        try {
          engine.resize_cell(c, up.twin);
        } catch (const std::exception &) {
          return false;
        }
      }
      const auto from = netlist.net_of(pin);
      std::vector<uint32_t> sinks;
      Net_wire wires;
      // The net in front, with the input added.
      const auto feed = netlist.driver_of(up.net);
      wires.add_net(wire, corners, up.net);
      for (const auto sink : netlist.sinks_of(up.net)) {
        sinks.push_back(sink);
        wires.add_sink(wire, corners, sink);
      }
      sinks.push_back(pin);
      wires.add_sink(wire, corners, pin);
      // The tree cell's net, without it.
      const auto tree = netlist.driver_of(from);
      std::vector<uint32_t> rest;
      Net_wire rest_wires;
      rest_wires.add_net(wire, corners, from);
      for (const auto sink : netlist.sinks_of(from)) {
        if (sink != pin) {
          rest.push_back(sink);
          rest_wires.add_sink(wire, corners, sink);
        }
      }
      estimate(tree, rest, rest_wires);
      estimate(feed, sinks, wires);
      try {
        set_net(engine, tree, rest, rest_wires);
        set_net(engine, feed, sinks, wires);
      } catch (const std::domain_error &) {
        return false;
      }
    }
    return true;
  };
  // Every occurrence of a buffer group hands all its loads to the net in front
  // of it (the realization with real required times decides how many tree cells
  // a net needs). The buffer stays in the timer without a connection and is
  // deleted when the result is written. An identity bypass only rewires edges inside the buffer's
  // definition, even when the timer sees a driver or sinks across ports.
  const auto dissolve = [&](fast::Engine& engine, uint32_t group, bool joint = false, bool fold = false) {
    const size_t corners = types.corners();
    const auto& wire = engine.wire();
    const bool direct = joint && !fold && options.cross_boundary;
    for (const auto c : groups[group]) {
      if (tree_kind(c) != (fold ? -1 : 1) || (!direct && !local_stage(c, fold || recovery))) {
        return false;
      }
      const auto gate = gate_of[netlist.type_of(c)];
      const auto out_pin = netlist.pin(c, cells.cells().type(gate).output);
      const auto from = out_pin == kNone ? kNone : netlist.net_of(out_pin);
      const auto to = input_net(c);
      if (from == kNone || to == kNone || netlist.driver_of(to) == kNone || clock_net(to) || netlist.sinks_of(from).empty()
          || netlist.sinks_of(to).size() - 1 + netlist.sinks_of(from).size() > fanout_limit(to)) {
        return false;
      }
      if (direct) {
        const auto driver = netlist.driver_of(to);
        if (((roles[to] | roles[from]) & (attrs::signal_clock | attrs::signal_reset)) || netlist.untimed(driver)) {
          return false;
        }
        if (needs_tree_isolation(bound, binding, cells, gate_of, driver, from, options.register_ladders)) {
          return false;
        }
      }
      // A polarity fold and final recovery keep the upstream master.
      // Realization may instead upsize it as part of the same trial.
      if (fold || recovery) {
        const auto upstream = gate_of[netlist.type_of(netlist.cell_of(netlist.driver_of(to)))];
        if (upstream != kNone && cells.gate(upstream).max_fanout
            && netlist.sinks_of(to).size() - 1 + netlist.sinks_of(from).size() > *cells.gate(upstream).max_fanout) {
          return false;
        }
      }
      if (!direct) {
        for (const auto sink : netlist.sinks_of(from)) {
          const auto cell = netlist.cell_of(sink);
          if (joint && netlist.type_of(cell) == fast::Cell_types::output_port_type) {
            continue;
          }
          if (bound.cell_node[cell].is_invalid() || definition_of(cell) != definition_of(c) || bound.cell_context[cell] != bound.cell_context[c]) {
            return false;
          }
        }
      }
      std::vector<uint32_t> sinks;
      Net_wire wires, behind;
      wires.add_net(wire, corners, to);
      behind.add_net(wire, corners, from);
      std::ranges::transform(wires.cap, behind.cap, wires.cap.begin(), std::plus{});
      for (const auto net : {to, from}) {
        for (const auto sink : netlist.sinks_of(net)) {
          if (netlist.cell_of(sink) == c) {
            continue;  // the retired buffer input is neither a load nor a pin capacitance
          }
          sinks.push_back(sink);
          wires.add_sink(wire, corners, sink);
        }
      }
      wires.unsolved();
      estimate(netlist.driver_of(to), sinks, wires);
      try {
        engine.set_net(out_pin, {}, behind.cap, {}, {});
        set_net(engine, netlist.driver_of(to), sinks, wires);
      } catch (const std::domain_error &) {
        return false;
      }
    }
    return true;
  };
  // The electrical limits exceeded on the driver of a net and its sinks.
  const auto net_electrical = [&](fast::Engine &engine, uint32_t net) {
    unsigned count = 0;
    if (const auto driver = netlist.driver_of(net); driver != kNone) {
      count += engine.trial_electrical(driver).count;
    }
    for (const auto sink : netlist.sinks_of(net)) {
      count += engine.trial_electrical(sink).count;
    }
    return count;
  };
  const auto admitted = [&] {
    if (stats.stopped || out_of_work()) {
      return false;
    }
    if (options.admit && !options.admit()) {
      stats.stopped = true;
    }
    return !stats.stopped;
  };

  // Replay only checked operations on the disposable timer. No cached
  // graph or timing value is installed. An operation of a module beside an
  // edited one can fit no longer (a net has more loads now): the search visits
  // that cell and its neighbors again.
  Size_plan plan(bound, groups, session.engine().wire(), inputs, options,
                 replay);
  // A matching module can have no recorded edits. Its original strengths
  // are already in the initial timing. Reuse its scope without another STA.
  if (plan.reused && (!plan.connections.empty() || !plan.sizes.empty())) {
    auto &engine = session.engine();
    engine.stop_timing();  // evaluate() below starts another one on the assembled design
    const auto redo = [&](const Rewire &edit) {
      const auto group = edit.group;
      const auto cell = groups[group].front();
      if (dissolved[group]) {
        return false;
      }
      if (edit.levels == kDissolve) {
        if (!dissolve(engine, group)) {
          return false;
        }
        dissolved[group] = true;
      } else if (edit.levels == 0) {
        const auto &pairs = alike_of[group];
        const auto pick =
            std::find_if(pairs.begin(), pairs.end(), [&](const Alike &pair) {
              return pair.i == edit.i && pair.j == edit.j;
            });
        if (fixed_pins[group] || pick == pairs.end() ||
            !trade(engine, group, pick->a, pick->b)) {
          return false;
        }
        const auto a = source_of(cell, edit.i);
        pending.insert_or_assign(input_key(cell, edit.i),
                                 source_of(cell, edit.j));
        pending.insert_or_assign(input_key(cell, edit.j), a);
      } else {
        const auto &ports = cells.cells().type(gate_of[netlist.type_of(cell)]);
        if (edit.i >= ports.inputs.size()) {
          return false;
        }
        const auto pin = netlist.pin(cell, ports.inputs[edit.i]);
        if (pin == kNone) {
          return false;
        }
        const auto up = above(cell, pin, edit.i);
        if (up.levels != edit.levels ||
            !hoist(engine, group, netlist.local_of(pin), edit.i, up)) {
          return false;
        }
        pending.insert_or_assign(input_key(cell, edit.i),
                                 source_of(up.last, 0));
        if (up.twin != kNone) {
          fixed_pins[group] = true;
          ++stats.flipped;
        }
      }
      return true;
    };
    for (const auto &edit : plan.connections) {
      const auto mark = engine.mark();
      if (redo(edit)) {
        engine.accept_edits();
        rewires.push_back(edit);
      } else {
        engine.rollback(mark);
        plan.reopen(netlist, groups[edit.group]);
      }
    }
    for (const auto &[group, name] : plan.sizes) {
      const auto type = types.find(name);
      const auto from = netlist.type_of(groups[group].front());
      if (type == from) {
        continue;
      }
      if (type == kNone || ladder_of[from] == kNone || ladder_of[from] != ladder_of[type] || !compatible(group, type)) {
        plan.reopen(netlist, groups[group]);  // the size of a cell that a refused operation would have changed
        continue;
      }
      try {
        for (const auto c : groups[group]) {
          netlist.retype(c, type);
        }
      } catch (const std::invalid_argument &) {
        plan.discard();
        return std::nullopt;
      }
    }
    // Rebuild wire capacitances and select targets on the assembled design.
    evaluate();
  }
  stats.reused = plan.reused;
  stats.boundary = plan.boundary;
  stats.searched = groups.size() - stats.reused + stats.boundary - plan.settled;

  // What decides a refused cell: the slew, load and order of its inputs and its
  // own load. A later sweep asks again only once one of them moved; a shift of
  // the whole path in front of the cell changes none.
  const auto surroundings = [&](const fast::Engine &engine, uint32_t c) {
    std::vector<float> seen{static_cast<float>(netlist.type_of(c))};
    const auto pins = types.type(netlist.type_of(c)).pin_count;
    float latest = -std::numeric_limits<float>::infinity();
    for (const bool first : {true, false}) {
      for (uint32_t local = 0; local < pins; ++local) {
        const auto pin = netlist.pin(c, local);
        const auto net = netlist.net_of(pin);
        if (first) {
          for (unsigned t = 0; t < 2 && !netlist.is_driver(pin); ++t) {
            latest = std::max(latest, engine.arrival(pin, kCorner, t));
          }
          continue;
        }
        seen.push_back(net == kNone ? 0.f : engine.net_load_ff(net, kCorner));
        for (unsigned t = 0; t < 2 && !netlist.is_driver(pin); ++t) {
          seen.push_back(engine.slew(pin, kCorner, t));
          seen.push_back(engine.arrival(pin, kCorner, t) - latest);
        }
      }
    }
    return seen;
  };
  const auto alike = [](const std::vector<float> &a,
                        const std::vector<float> &b) {
    return std::ranges::equal(a, b, [](float x, float y) {
      return x == y || std::abs(x - y) <= 0.1f + 0.01f * std::abs(x);
    });
  };
  std::vector<std::vector<float>> refusal(options.local_logic ? 0 : groups.size());

  const auto group_of = [&](uint32_t c) {
    if (bound.cell_node[c].is_invalid()) {
      return kNone;
    }
    const auto key = bound.cell_node[c].get_definition_index();
    const auto it = index.find(std::pair{key.gid, key.value});
    return it == index.end() ? kNone : it->second;
  };
  const auto data_stage = [&](uint32_t c) {
    if (!tree_kind(c) || finished(c)) {
      return false;
    }
    const auto gate = gate_of[netlist.type_of(c)];
    const auto out = netlist.pin(c, cells.cells().type(gate).output);
    const auto data
        = [&](uint32_t net) { return net != kNone && !(roles[net] & (attrs::signal_clock | attrs::signal_reset)) && !session.engine().timed_as_tree(net); };
    return out != kNone && data(input_net(c)) && data(netlist.net_of(out));
  };

  // A heavily loaded output can be slow even when it has ample slack.
  // Compare a bypass against the timed, sized buffer at the same port.
  std::map<uint32_t, std::vector<uint32_t>> outputs;
  if (options.size_output_buffers && stats.searched && inputs.critical_targets->max_cell_percent > 0) {
    auto& engine = session.engine();
    for (const auto& port : netlist.ports()) {
      if (port.input || port.internal || !(engine.output_load_ff(port.cell) > 0)) {
        continue;
      }
      const auto pin = netlist.pin(port.cell, 0U);
      const auto net = netlist.net_of(pin);
      if (net == kNone || netlist.driver_of(net) == kNone || (roles[net] & (attrs::signal_clock | attrs::signal_reset))) {
        continue;
      }
      const auto cell = netlist.cell_of(netlist.driver_of(net));
      const auto type = netlist.type_of(cell);
      if (ladder_of[type] == kNone || !cells.cells().is_identity(gate_of[type])) {
        continue;
      }
      if (const auto group = group_of(cell); group != kNone && plan.active(group) && !dissolved[group]) {
        outputs[group].push_back(pin);
      }
    }
  }
  const auto output_slack = [](const fast::Engine& engine, std::span<const uint32_t> pins) {
    float worst = std::numeric_limits<float>::infinity();
    for (const auto pin : pins) {
      // A load alone does not create a setup check.
      const auto slack = engine.endpoint_setup_slack(pin);
      worst = std::min(worst, std::isfinite(slack) ? slack : -std::max(engine.arrival(pin, kCorner, 0), engine.arrival(pin, kCorner, 1)));
    }
    return worst;
  };
  // Rank the ladder with the upstream load shift and time the best candidates.
  const auto size_output = [&](fast::Engine& engine, uint32_t group, std::span<const uint32_t> pins) {
    const auto current = netlist.type_of(groups[group].front());
    const auto estimate_port = [&](uint32_t type) {
      float latest = -std::numeric_limits<float>::infinity();
      for (const auto pin : pins) {
        const auto c = netlist.cell_of(netlist.driver_of(netlist.net_of(pin)));
        latest = std::max(latest, arrival_as(engine, c, type));
      }
      return latest;
    };
    const auto initial = estimate_port(current);
    std::vector<std::pair<float, uint32_t>> choices;
    for (const auto& size : sizes(group, current)) {
      if (size.type != current) {
        if (const float at = estimate_port(size.type); at + gain_ps < initial) {
          choices.emplace_back(at, size.type);
        }
      }
    }
    if (choices.empty() || !admitted()) {
      return;
    }
    std::ranges::stable_sort(choices, {}, [](const auto& choice) { return choice.first; });
    const auto wns = engine.wns();
    float best = output_slack(engine, pins);
    uint32_t chosen = current;
    for (const auto& [delay, type] : choices | std::views::take(kTries)) {
      const auto mark = engine.mark();
      if (!attempt(engine, mark, group, current, type)) {
        continue;
      }
      if (engine.wns() >= wns - tie_ps && output_slack(engine, pins) > best + gain_ps && engine.preserves_setup(mark, std::max(0., options.setup_guard))
          && !electrical(engine, group)) {
        best = output_slack(engine, pins);
        chosen = type;
      }
      engine.rollback(mark);
    }
    if (chosen != current) {
      resize(engine, group, chosen);
      engine.accept_edits();
    }
  };

  // Price an actual branch and its driver together. A size alone sees only
  // the buffer input, while a bypass alone can overload the weak driver.
  // Work on definition groups so repeated instances agree on the edit.
  if (isolate) {
    // Do not start another selection, size sweep or polarity change.
    // Keep the binding path intact. Other branches can be in the
    // window and still improve timing. Check their individual guards
    // before falling back to independent changes outside that window.
    auto& engine = session.engine();
    const auto band = timing::window_limit(longest, engine.wns(), percent);
    const auto guards = engine.setup_guards(percent, true);
    const auto floor = bypasses.independent_only ? band : engine.wns() + tie_ps;
    options.delay_sweeps = options.area_sweeps = 0;
    engine.defer_required(true);
    for (const auto& key : bypasses.branches) {
      if (!admitted()) {
        break;
      }
      const auto it = index.find(key);
      if (it == index.end() || it->second == kNone || dissolved[it->second]) {
        continue;
      }
      const auto branch = it->second;
      std::vector<uint32_t> fronts;
      bool dependent = false;
      for (const auto c : groups[branch]) {
        if (tree_kind(c) != 1 || !data_stage(c)) {
          break;
        }
        const auto net = input_net(c), pin = netlist.driver_of(net);
        if (pin == kNone) {
          break;
        }
        const auto branch_slack = slack_of(engine, c), driver_slack = slack_of(engine, netlist.cell_of(pin));
        if (!(branch_slack > floor && driver_slack > floor)) {
          break;
        }
        dependent |= branch_slack <= band || driver_slack <= band;
        fronts.push_back(net);
      }
      if (fronts.size() != groups[branch].size()) {
        continue;
      }
      const auto mark = engine.mark();
      ++stats.trials;
      const auto legal = [&](auto net) {
        const auto gate = gate_of[netlist.type_of(netlist.cell_of(netlist.driver_of(net)))];
        return (gate == kNone || !cells.gate(gate).max_fanout || netlist.sinks_of(net).size() <= *cells.gate(gate).max_fanout) && !net_electrical(engine, net);
      };
      if (!dissolve(engine, branch, true)) {
        engine.rollback(mark);
        continue;
      }
      const auto acceptable = [&] {
        return std::ranges::all_of(fronts, legal) && engine.preserves_setup(mark, 0) && engine.preserves_guards(mark, guards)
               && engine.wns() >= stats.wns_before_ps - tie_ps && engine.tns() >= stats.tns_before_ps - tie_ps;
      };
      // A collapse may have been approved together with its driver's
      // new strength. Replay only that combination on the original cut.
      bool keep = acceptable();
      const auto parent = group_of(netlist.cell_of(netlist.driver_of(fronts.front())));
      if (!keep && parent != kNone && std::ranges::all_of(fronts, [&](auto net) { return group_of(netlist.cell_of(netlist.driver_of(net))) == parent; })) {
        const auto id = bound.cell_node[groups[parent].front()].get_definition_index();
        if (const auto pick = bypasses.drives.find({id.gid, id.value}); pick != bypasses.drives.end()) {
          const auto from = netlist.type_of(groups[parent].front()), to = types.find(pick->second);
          const auto saved = types.type(original[branch]).area * groups[branch].size();
          if (to != kNone && from != to && ladder_of[from] != kNone && ladder_of[from] == ladder_of[to] && compatible(parent, to)
              && (types.type(to).area - types.type(from).area) * groups[parent].size() <= saved + kSame && attempt(engine, mark, parent, from, to)) {
            keep = !electrical(engine, parent) && acceptable();
            dependent = true;
          }
        }
      }
      if (keep) {
        bypasses.dependent |= dependent;
        dissolved[branch] = true;
        rewires.push_back({branch, 0, 0, kDissolve});
        engine.accept_edits();
      } else {
        engine.rollback(mark);
      }
    }
    engine.defer_required(false);
  } else if (realization && options.max_fanout >= 2) {
    auto& engine = session.engine();
    // Keep a share of the existing ledger for timing and area. In particular
    // a large fanout forest must not displace all critical logic trials.
    const auto reserve = options.joint_timing && (options.delay_sweeps || options.area_sweeps) ? stats.work_limit / 2 : 0;
    const auto trees_done = [&] { return out_of_work() || (reserve && work() >= stats.work_limit - reserve); };
    // A branch is judged by loads, slews and endpoint slacks. None of them
    // reads a requirement inside the logic: that wave waits for the sweeps.
    engine.defer_required(true);
    const auto parent_of = [&](uint32_t c) {
      const auto net = input_net(c);
      return net == kNone || netlist.driver_of(net) == kNone ? kNone : netlist.cell_of(netlist.driver_of(net));
    };
    std::set<uint32_t> touched;
    std::vector<uint32_t> branches;
    std::vector<bool> listed(groups.size());
    for (const auto& key : options.realized_cells) {
      if (const auto it = index.find(key); it != index.end() && it->second != kNone) {
        branches.push_back(it->second);
        listed[it->second] = true;
      }
    }
    const bool distribution = (options.size_passing_path || options.area_priority) && inputs.critical_targets->max_cell_percent > 0;
    if (distribution) {
      std::vector<uint32_t> stages;
      for (uint32_t g = 0; g < groups.size(); ++g) {
        if (std::ranges::all_of(groups[g], data_stage)) {
          stages.push_back(g);
        }
      }
      // The planner sees a budget per port. The binding now knows how many
      // slots remain on each input bit across all receivers. Prefer wider forks.
      const auto readers = [&](uint32_t g) {
        const auto c = groups[g].front();
        const auto out = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output);
        return netlist.sinks_of(netlist.net_of(out)).size();
      };
      std::stable_sort(stages.begin(), stages.end(), [&](auto a, auto b) { return readers(a) > readers(b); });
      for (const auto g : stages) {
        if (trees_done()) {
          break;
        }
        const auto c = groups[g].front();
        const auto pin = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).inputs.front());
        const auto up = above(c, pin, 0, true);
        if (!up.levels || !readers(g) || (readers(g) == 1 && netlist.sinks_of(input_net(c)).size() > 1)) {
          continue;
        }
        // Keep the stage for its other loads. A one-load stage can disappear
        // through this move only when that is true in every occurrence.
        const auto mark = engine.mark();
        const auto wns = engine.wns(), tns = engine.tns();
        ++stats.trials;
        const bool moved = hoist(engine, g, netlist.local_of(pin), 0, up, true);
        if (!moved || electrical(engine, g) || !engine.preserves_setup(mark, wns >= 0 ? 1 : 0) || engine.wns() < wns - tie_ps || engine.tns() < tns - tie_ps) {
          engine.rollback(mark);
          continue;
        }
        pending.insert_or_assign(input_key(c, 0), source_of(up.last, 0));
        rewires.push_back({g, 0, 0, 1});
        engine.accept_edits();
      }

      // An inverter feeding only distribution cells can hand the inversion to
      // each child. Price the composed phase at its actual load. Either every
      // edge changes polarity together, or none of them does.
      const auto opposite_drive = [&](uint32_t fork, uint32_t child, size_t count, bool share) {
        const auto old = netlist.type_of(child);
        const auto twin = twin_of(old, 0);
        if (twin == kNone || !cells.timed()) {
          return kNone;
        }
        const auto& ports = cells.cells().type(gate_of[old]);
        const auto& source = cells.cells().type(gate_of[netlist.type_of(fork)]);
        const auto input = netlist.pin(fork, source.inputs.front());
        const auto output = netlist.net_of(netlist.pin(child, ports.output));
        const auto slew = std::max(engine.slew(input, kCorner, 0), engine.slew(input, kCorner, 1));
        const auto load = engine.net_load_ff(output, kCorner);
        const auto budget = types.type(old).area + source.area / count;
        // Share the input load of the retired driver among its branches.
        // A child may always keep its existing pin capacitance.
        const float source_cap = cells.gate(gate_of[netlist.type_of(fork)]).cap[0];
        const auto limit = std::max(cells.gate(gate_of[old]).cap[0], share ? source_cap / count : source_cap);
        std::vector<std::pair<uint32_t, float>> choices;
        float fastest = std::numeric_limits<float>::infinity();
        for (const auto gate : cells.sizes(gate_of[twin])) {
          const auto& candidate = cells.cells().type(gate);
          const auto& timed = cells.gate(gate);
          if (!matching_ports[gate] || candidate.inputs != ports.inputs || candidate.output != ports.output || candidate.area > budget + kSame
              || timed.arcs[0].delay.empty() || (timed.max_fanout && netlist.sinks_of(output).size() > *timed.max_fanout)) {
            continue;
          }
          const auto delay = timed.loaded_delay(0, slew, load);
          if (const auto type = types.find(candidate.name);
              type != kNone && types.type(type).pin_count == 2 && timed.cap[0] <= limit + kSame && std::isfinite(delay) && delay >= 0) {
            choices.emplace_back(type, delay);
            fastest = std::min(fastest, delay);
          }
        }
        for (const auto& [type, delay] : choices) {
          if (delay <= 1.2f * fastest) {
            return type;
          }
        }
        return kNone;
      };
      for (const auto g : stages) {
        if (trees_done()) {
          break;
        }
        const auto c = groups[g].front();
        if (tree_kind(c) != -1 || !local_stage(c, true) || !readers(g)) {
          continue;
        }
        const auto out = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output);
        std::vector<uint32_t> children;
        for (const auto pin : netlist.sinks_of(netlist.net_of(out))) {
          const auto child = netlist.cell_of(pin);
          const auto id = group_of(child);
          const auto local_child = [&](uint32_t member) {
            if (!data_stage(member) || !local_stage(member)) {
              return false;
            }
            const auto parent = parent_of(member);
            return parent != kNone && group_of(parent) == g;
          };
          if (id == kNone || groups[id].size() != groups[g].size() || !std::ranges::all_of(groups[id], local_child)
              || source_of(child, 0) != bound.cell_node[c]) {
            break;
          }
          children.push_back(id);
        }
        // Leave a plain pair of inverters to the existing two-level
        // bypass and sizing sweeps, which can retain the stronger inverter.
        if (children.size() != readers(g) || (children.size() == 1 && tree_kind(groups[children.front()].front()) < 0)) {
          continue;
        }
        // The timer flattens aliases. Only transfer an inversion if every
        // graph edge that publication will redirect is accounted for.
        if (children.size() != bound.cell_node[c].out_edges().size()) {
          continue;
        }
        const auto transfer = [&](bool share) {
          std::vector<uint32_t> replacements;
          for (const auto id : children) {
            replacements.push_back(opposite_drive(c, groups[id].front(), children.size(), share));
          }
          if (std::ranges::find(replacements, kNone) != replacements.end()) {
            return false;
          }
          const auto mark = engine.mark();
          const auto wns = engine.wns(), tns = engine.tns();
          ++stats.trials;
          engine.group_edits(true);
          bool ok = dissolve(engine, g, true, true);
          try {
            for (size_t i = 0; ok && i < children.size(); ++i) {
              for (const auto member : groups[children[i]]) {
                engine.resize_cell(member, replacements[i], true);
              }
            }
          } catch (const std::invalid_argument&) {
            ok = false;
          }
          engine.group_edits(false);
          if (!ok || !engine.preserves_setup(mark, wns >= 0 ? 1 : 0) || engine.wns() < wns - tie_ps || engine.tns() < tns - tie_ps
              || std::ranges::any_of(children, [&](auto id) { return electrical(engine, id); })) {
            engine.rollback(mark);
            return false;
          }
          return true;
        };
        // Retry a rejected split with the full pin budget per child. The
        // timer must still accept every load and both transition directions.
        const bool split = children.size() > 1 && primary_net(input_net(c));
        if (!transfer(split) && !(split && transfer(false))) {
          continue;
        }
        dissolved[g] = true;
        rewires.push_back({g, 0, 0, kDissolve});
        for (const auto id : children) {
          pending.insert_or_assign(input_key(groups[id].front(), 0), source_of(c, 0));
          ++stats.flipped;
          folded_input[id] = primary_net(input_net(groups[id].front()));
          touched.insert(id);
        }
        engine.accept_edits();
      }
      // A pre-existing buffer behind either phase can also be paid for
      // by resizing the driver, just like a newly realized branch.
      for (const auto g : stages) {
        if (out_of_work()) {
          break;
        }
        const auto c = groups[g].front();
        const auto parent = parent_of(c);
        if (!listed[g] && !dissolved[g] && tree_kind(c) > 0 && parent != kNone && data_stage(parent)) {
          branches.push_back(g);
          listed[g] = true;
        }
      }
    }
    // A generated or reused definition may already contain the entry stage.
    // Reconsider it with the actual sending cell and every receiver bound.
    if (options.cross_boundary) {
      for (uint32_t g = 0; g < groups.size(); ++g) {
        if (!listed[g] && !dissolved[g] && tree_kind(groups[g].front()) == 1 && std::ranges::all_of(groups[g], data_stage)
            && std::ranges::any_of(groups[g], [&](auto c) { return !local_stage(c, true); })) {
          branches.push_back(g);
        }
      }
    }
    // Any other buffer is a candidate too. The mapper or an earlier edit put it there for loads that have changed since.
    {
      std::vector<bool> candidate(groups.size());
      for (const auto g : branches) {
        candidate[g] = true;
      }
      for (uint32_t g = 0; g < groups.size(); ++g) {
        if (!candidate[g] && !dissolved[g] && tree_kind(groups[g].front()) == 1 && std::ranges::all_of(groups[g], data_stage)) {
          branches.push_back(g);
        }
      }
    }
    // A stronger driver loads its own inputs more, so an endpoint on the side can lose a little. The worst slack and the
    // total decide, no endpoint may start to fail, and on a passing design none may drop below the worst one. Area
    // recovery may spend the slack beyond the guard band, as its sweeps do.
    const bool passing = options.size_passing_path && engine.wns() >= 0 && std::isfinite(engine.wns()) && longest > 0;
    const auto limit = passing ? engine.wns() + window : options.area_priority ? window : 0.f;
    const float band = passing ? limit : timing::window_limit(longest, engine.wns(), percent);
    const auto total = [&] { return limit > 0 ? engine.tns_below(limit) : engine.tns(); };
    const auto no_worse = [&](size_t mark, float wns, float tns) {
      const auto floor = options.area_priority ? std::min(wns, limit) : wns;
      return engine.preserves_setup(mark, passing ? wns / longest : 0, std::min(0.f, wns)) && engine.wns() >= floor - tie_ps && total() >= tns - tie_ps;
    };
    stats.distribution_work = work();
    if (options.joint_timing && !trees_done()) {
      // Share one propagation across independent off-path buffers. Overlap
      // in the downstream cones is fine: the endpoint check sees their sum.
      // The single-branch loop below still prices joint driver changes on
      // critical paths and on branches that failed the cheap bypass.
      engine.settle();
      const auto urgent = [&](uint32_t group) {
        return outputs.contains(group) || std::ranges::any_of(groups[group], [&](auto cell) { return slack_of(engine, cell) <= band; });
      };
      const auto ordinary = std::stable_partition(branches.begin(), branches.end(), urgent);
      struct Bypass {
        uint32_t group, parent;
      };
      constexpr size_t batch_size = 256;
      std::vector<Bypass> batch;
      std::unordered_set<uint32_t> occupied;
      const auto flush = [&] {
        occupied.clear();
        while (batch.size() > 1 && !trees_done()) {
          engine.accept_edits();
          const auto wns = engine.wns(), tns = total();
          const auto mark = engine.mark();
          engine.group_edits(true);
          const auto skipped = std::erase_if(batch, [&](const Bypass& entry) { return !dissolve(engine, entry.group, true); });
          engine.group_edits(false);
          if (skipped) {
            // A rejected occurrence can already have detached an output.
            engine.rollback(mark);
            continue;
          }
          ++stats.trials;
          ++stats.bypass_batches;
          if (std::erase_if(batch, [&](const Bypass& entry) { return electrical(engine, entry.parent) != 0; })) {
            engine.rollback(mark);
            continue;
          }
          if (!no_worse(mark, wns, tns)) {
            engine.rollback(mark);
            break;
          }
          for (const auto& entry : batch) {
            dissolved[entry.group] = true;
            rewires.push_back({entry.group, 0, 0, kDissolve});
            touched.insert(entry.parent);
          }
          stats.batched_bypasses += batch.size();
          engine.accept_edits();
          break;
        }
        batch.clear();
      };
      for (const auto branch : std::ranges::subrange(ordinary, branches.end())) {
        if (trees_done()) {
          break;
        }
        if (dissolved[branch] || groups[branch].size() != 1) {
          continue;
        }
        const auto c = groups[branch].front();
        if (tree_kind(c) != 1 || !data_stage(c) || !std::isfinite(slack_of(engine, c))) {
          continue;
        }
        const auto source = parent_of(c);
        const auto parent = source == kNone ? kNone : group_of(source);
        if (parent == kNone || dissolved[parent]) {
          continue;
        }
        const auto front = input_net(c);
        const auto back = netlist.net_of(netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output));
        if (occupied.contains(front) || occupied.contains(back) || netlist.sinks_of(front).size() - 1 + netlist.sinks_of(back).size() > fanout_limit(front)) {
          continue;
        }
        occupied.insert(front);
        occupied.insert(back);
        batch.push_back({branch, parent});
        if (batch.size() == batch_size) {
          flush();
        }
      }
      flush();
    }
    for (const auto branch : branches) {
      if (trees_done()) {
        break;
      }
      if (dissolved[branch]) {
        continue;
      }
      if (std::ranges::any_of(groups[branch], [&](auto c) {
            const auto net = input_net(c);
            return net == kNone || (roles[net] & (attrs::signal_clock | attrs::signal_reset));
          })) {
        continue;
      }
      touched.insert(branch);
      uint32_t parent = kNone;
      bool common_driver = true;
      for (const auto c : groups[branch]) {
        const auto p = parent_of(c);
        const auto g = p == kNone ? kNone : group_of(p);
        if (g != kNone) {
          touched.insert(g);
        }
        if (g == kNone || (parent != kNone && parent != g)) {
          common_driver = false;
        }
        parent = g;
      }
      if (tree_kind(groups[branch].front()) != 1 || (common_driver && dissolved[parent])) {
        continue;
      }
      std::span<const uint32_t> pins;
      if (const auto it = outputs.find(branch); it != outputs.end()) {
        pins = it->second;
        engine.accept_edits();
        size_output(engine, branch, pins);
      }
      const auto wns = engine.wns(), tns = total(), slack = output_slack(engine, pins);
      // Off-path ports can trade slack for area. On a shared net the load
      // also slows internal readers. Let both spend excess slack during an
      // area sweep, keeping a full path delay in reserve beyond setup.
      // With less margin preserve WNS. Untimed ports compete on arrival.
      const bool spare = !pins.empty() && options.area_priority && wns >= window && slack > wns + tie_ps;
      const auto floor = spare && options.area_sweeps ? std::clamp(longest - wns, window, wns) : wns;
      const auto safe_bypass = [&](size_t mark) {
        const auto next = output_slack(engine, pins);
        const bool preserves_port = next >= slack - tie_ps;
        const bool spends_spare = spare && next >= floor - tie_ps && engine.wns() >= floor - tie_ps;
        return (preserves_port || spends_spare) && no_worse(mark, wns, tns);
      };
      // Different instantiations can have different drivers, including
      // registers without a sizing ladder. Try the existing strengths together.
      if (!common_driver) {
        if (!options.cross_boundary) {
          continue;
        }
        std::vector<uint32_t> fronts;
        for (const auto c : groups[branch]) {
          fronts.push_back(input_net(c));
        }
        if (std::ranges::any_of(fronts, primary_net)) {
          continue;
        }
        engine.accept_edits();
        const auto mark = engine.mark();
        ++stats.trials;
        const auto legal = [&](auto net) {
          const auto gate = gate_of[netlist.type_of(netlist.cell_of(netlist.driver_of(net)))];
          return (gate == kNone || !cells.gate(gate).max_fanout || netlist.sinks_of(net).size() <= *cells.gate(gate).max_fanout)
                 && !net_electrical(engine, net);
        };
        if (!dissolve(engine, branch, true)) {
          engine.rollback(mark);
          continue;
        }
        const auto good = [&] { return std::ranges::all_of(fronts, legal) && safe_bypass(mark); };
        if (!good()) {
          // The registers in front, all of one family and strength, grow together.
          const auto trial = engine.mark();
          std::set<std::pair<hhds::Gid, hhds::Nid>> drivers;
          const auto first = netlist.type_of(netlist.cell_of(netlist.driver_of(fronts.front())));
          const auto* ladder = registers_of[first];
          size_t cells_in_front = 0;
          for (const auto net : fronts) {
            const auto cell = netlist.cell_of(netlist.driver_of(net));
            if (!ladder || netlist.type_of(cell) != first || bound.cell_node[cell].is_invalid()) {
              ladder = nullptr;
              break;
            }
            const auto key = bound.cell_node[cell].get_definition_index();
            if (const auto at = register_cells.find({key.gid, key.value}); at == register_cells.end()) {
              ladder = nullptr;
              break;
            } else if (drivers.insert(at->first).second) {
              cells_in_front += at->second.size();
            }
          }
          const auto saved = types.type(original[branch]).area * groups[branch].size();
          bool found = false;
          for (size_t rung = 0; ladder && !found && rung < ladder->size(); ++rung) {
            const auto type = types.find((*ladder)[rung].name);
            if (type == kNone || registers_of[type] != ladder || type == first || types.type(type).area < types.type(first).area
                || (types.type(type).area - types.type(first).area) * cells_in_front > saved + kSame || refused.contains({first, type})) {
              continue;
            }
            ++stats.trials;
            try {
              for (const auto& key : drivers) {
                for (const auto cell : register_cells.at(key)) {
                  engine.resize_cell(cell, type);
                }
              }
              found = good();
            } catch (const std::invalid_argument&) {
              refused.emplace(first, type);
            }
            if (!found) {
              engine.rollback(trial);
            }
          }
          if (!found) {
            engine.rollback(mark);
            continue;
          }
          for (const auto& key : drivers) {
            register_start.try_emplace(key, first);
          }
        }
        dissolved[branch] = true;
        rewires.push_back({branch, 0, 0, kDissolve});
        continue;
      }
      engine.accept_edits();
      const auto old = netlist.type_of(groups[parent].front());
      const bool joint
          = options.joint_timing && ladder_of[old] != kNone && std::ranges::any_of(groups[branch], [&](auto cell) { return slack_of(engine, cell) <= band; });
      const auto original_total = joint ? engine.tns_below(band) : tns;
      const auto mark = engine.mark();
      if (!dissolve(engine, branch, true)) {
        engine.rollback(mark);
        continue;
      }
      const auto trial = engine.mark();
      const auto allowed = [&](uint32_t type) { return attempt(engine, trial, parent, old, type) && electrical(engine, parent) == 0 && safe_bypass(mark); };
      uint32_t best = allowed(old) ? old : kNone;
      if (joint) {
        // The saved stage can also buy speed. Compare a collapse into a
        // stronger driver against the original path and the cheapest bypass.
        const auto saved = types.type(original[branch]).area * groups[branch].size();
        auto best_wns = best == kNone ? wns : engine.wns();
        auto best_area = best == kNone ? saved : 0.;
        auto best_total = best == kNone ? original_total : engine.tns_below(band);
        for (const auto& size : sizes(parent, old)) {
          if (size.type == old || out_of_work()) {
            continue;
          }
          engine.rollback(trial);
          if (!allowed(size.type)) {
            continue;
          }
          const auto next = engine.wns(), sum = engine.tns_below(band);
          const auto cost = (size.area - types.type(old).area) * groups[parent].size();
          const bool tie = std::abs(next - best_wns) <= tie_ps;
          if (next > best_wns + gain_ps || (tie && sum > best_total + gain_ps) || (tie && sum >= best_total - tie_ps && cost <= best_area)) {
            best = size.type;
            best_wns = next;
            best_total = sum;
            best_area = cost;
          }
        }
        engine.rollback(trial);
        if (best != kNone && best != old) {
          resize(engine, parent, best);
        }
      } else if (best == kNone && ladder_of[old] != kNone) {
        const auto saved = types.type(original[branch]).area * groups[branch].size();
        for (const auto& size : sizes(parent, old)) {
          if (size.type == old || (size.area - types.type(old).area) * groups[parent].size() > saved + kSame) {
            continue;
          }
          engine.rollback(trial);
          if (allowed(size.type)) {
            best = size.type;
            break;
          }
        }
      }
      if (best == kNone) {
        engine.rollback(mark);
        continue;
      }
      dissolved[branch] = true;
      rewires.push_back({branch, 0, 0, kDissolve});
    }
    stats.bypass_work = work();
    // A bypassed stage hands a slower edge to its loads, and they hand it on:
    // a net at its limit any number of stages behind them can now exceed it,
    // where no check of the bypass looked. Find those drivers once, and let
    // the pass below size them.
    if (!rewires.empty()) {
      for (uint32_t p = 0; p < netlist.pins() && !out_of_work(); ++p) {
        const auto net = netlist.net_of(p);
        if (net == kNone || netlist.driver_of(net) == kNone || !engine.trial_electrical(p).count) {
          continue;
        }
        if (const auto g = group_of(netlist.cell_of(netlist.driver_of(net))); g != kNone) {
          touched.insert(g);
        }
      }
    }
    // Load changes propagate upstream. Revisit the affected drivers after
    // sizing the new stages, including stages outside the timing window.
    for (unsigned pass = 0; pass < 2; ++pass) {
      for (const auto group : touched) {
        if (out_of_work()) {
          break;
        }
        const auto old = netlist.type_of(groups[group].front());
        if (dissolved[group] || ladder_of[old] == kNone || !electrical(engine, group)) {
          continue;
        }
        for (const auto& size : sizes(group, old)) {
          if (size.type == old) {
            continue;
          }
          const auto mark = engine.mark();
          if (attempt(engine, mark, group, old, size.type) && !electrical(engine, group) && engine.preserves_setup(mark, 0)) {
            engine.accept_edits();
            break;
          }
          engine.rollback(mark);
        }
      }
    }
    engine.accept_edits();
    engine.defer_required(false);
  }

  // ---- Limits (Design_size_options::meet_limits). A pass goes from the inputs on, so that a driver sees the edges it gets from a stronger
  // one in front of it. What it adds to the load of that one waits for the next pass.
  float tns_floor = stats.tns_before_ps;
  // Price the worst occurrence of each editable driver first. The timer
  // still verifies the edit at every occurrence. Without a shared strength
  // decision, two endpoints can need different upstream edits.
  const auto distinct_drivers = [&](fast::Engine& engine, std::vector<uint32_t>& pins) {
    absl::flat_hash_map<uint32_t, uint32_t> drivers;
    std::erase_if(pins, [&](uint32_t pin) {
      const auto net = netlist.net_of(pin), driver = net == kNone ? kNone : netlist.driver_of(net);
      const auto group = driver == kNone ? kNone : group_of(netlist.cell_of(driver));
      if (group == kNone || !plan.active(group) || ladder_of[netlist.type_of(netlist.cell_of(driver))] == kNone) {
        return false;
      }
      auto [it, first] = drivers.try_emplace(group, pin);
      if (!first && std::pair{engine.endpoint_setup_slack(pin), pin} < std::pair{engine.endpoint_setup_slack(it->second), it->second}) {
        it->second = pin;
      }
      return true;
    });
    for (const auto pin : drivers | std::views::values) {
      pins.push_back(pin);
    }
  };
  // BSYN will spend its next structural search on a bounded set of slow paths.
  // Price strengths on those paths before it chooses them. No topology edits,
  // area sweep or fresh criticality propagation per trial. The final fresh
  // evaluation below checks every setup relation, hold endpoint and limit.
  // A round changes one cell on each of the latest paths and times them
  // together. A set that does not help is halved, and the next one is twice
  // as large when all changes helped: a bad change costs a few trials, and
  // hundreds of equally late paths take few more than one path.
  const auto size_paths = [&](bool repair, std::optional<fast::Engine::Setup_window> active = std::nullopt) {
    auto& engine = session.engine();
    const auto share = inputs.critical_targets->max_cell_percent;
    stats.population = std::ranges::count(engine.timed_combinational(), 1);
    const auto ceiling = share > 0 ? std::max<size_t>(1, stats.population * share / 100) : 0;
    const auto threshold = repair ? tie_ps : gain_ps;
    if (!active) {
      active = repair || plan.reused ? setup_window() : initial_window;
    }
    std::vector<double> credit;
    if (options.arrival_credit && active && stats.searched && engine.wns() < 0) {
      const auto prediction = fast::trace_schedule(engine, netlist, .05, true, false);
      if (!prediction.credit.empty()) {
        credit.resize(netlist.pins());
        for (const auto& e : prediction.edges) {
          if (!e.hold) {
            credit[e.endpoint] = prediction.credit[e.to] - prediction.credit[e.from];
          }
        }
      }
    }
    // The final check compares the violations and the excess of the whole design with these.
    double room = kExcessBand * (before_realization ? *before_realization : engine.report()).electrical_excess;
    struct Over {
      unsigned count = 0;
      double excess = 0;
    };
    const auto over_limits = [&](uint32_t group, unsigned limit) {
      Over over;
      over.count = electrical_at(engine, groups[group], limit, &over.excess);
      return over;
    };
    struct Move {
      uint32_t group, from, to;
    };
    struct Turn {
      bool seen = false;
      uint8_t trials = 0;       // of kTries
      uint32_t failed = kNone;  // the strength that did not help
    };
    std::vector<Turn> turns(groups.size());
    // The share of the changes from one strength to another that helped. The
    // first of many equal paths teach the others which of their cells to change.
    struct Record {
      uint32_t trials = 0, kept = 0;
    };
    absl::flat_hash_map<std::pair<uint32_t, uint32_t>, Record> records;
    const auto trust = [&](uint32_t from, uint32_t to) {
      const auto at = records.find({from, to});
      return at == records.end() ? 1.f : (at->second.kept + 1.f) / (at->second.trials + 1.f);
    };
    const auto group_at = [&](uint32_t pin) {
      if (!netlist.is_driver(pin) || engine.clock_network(pin)) {
        return kNone;
      }
      const auto cell = netlist.cell_of(pin), group = group_of(cell);
      return group == kNone || !plan.active(group) || ladder_of[netlist.type_of(cell)] == kNone || dissolved[group] ? kNone : group;
    };
    // The change with the best estimate on a path, of the cells that still have a trial.
    const auto best_on = [&](std::span<const fast::Path_point> path) {
      std::optional<Move> best;
      float most = threshold;
      std::vector<std::pair<uint32_t, float>> gains;
      for (const auto& point : path) {
        const auto group = group_at(point.pin);
        if (group == kNone || turns[group].trials == kTries) {
          continue;
        }
        stats.candidates += !std::exchange(turns[group].seen, true);
        const auto cell = netlist.cell_of(point.pin), type = netlist.type_of(cell);
        const float now = arrival_as(engine, cell, type);
        float largest = 0;
        gains.clear();
        for (const auto& size : sizes(group, type)) {
          if (size.type != type && size.type != turns[group].failed && !refused.contains({type, size.type})) {
            gains.emplace_back(size.type, (now - arrival_as(engine, cell, size.type)) * trust(type, size.type));
            largest = std::max(largest, gains.back().second);
          }
        }
        if (largest > most) {
          most = largest;
          best = {group, type, std::ranges::find_if(gains, [&](const auto& gain) { return gain.second >= kMostGain * largest; })->first};
        }
      }
      return best;
    };
    // Equally late paths make progress without moving the worst slack.
    const auto keep = [&](std::span<const Move> set, float limit) {
      if (!admitted()) {
        return false;
      }
      const auto total = [&] { return engine.critical_relations() == 1 ? engine.tns_below(limit) : engine.tns(); };
      const auto wns = engine.wns(), tns = engine.tns(), deficit = total();
      // A pin that is over a limit already does not keep its cells weak, but they add no violation.
      std::vector<Over> before;
      for (const auto& move : set) {
        before.push_back(over_limits(move.group, all_limits));
      }
      const auto mark = engine.mark();
      const auto trials = stats.trials;
      const bool fits = std::ranges::all_of(set, [&](const auto& move) { return attempt(engine, mark, move.group, move.from, move.to); });
      stats.trials = trials + fits;  // timed together
      if (!fits) {
        engine.rollback(mark);
        return false;
      }
      const auto now = engine.wns();
      double excess = 0;
      const auto legal = [&](size_t i) {
        const auto over = over_limits(set[i].group, before[i].count);
        excess += over.excess - before[i].excess;
        return over.count <= before[i].count;
      };
      if ((now > wns + threshold || (now >= wns - tie_ps && total() > deficit + threshold)) && engine.tns() >= tns - tie_ps
          && engine.preserves_setup(mark, 0, std::min(0.f, wns)) && std::ranges::all_of(std::views::iota(size_t{0}, set.size()), legal) && excess <= room) {
        room -= std::max(0., excess);
        engine.accept_edits();
        unchecked += set.size();
        return true;
      }
      engine.rollback(mark);
      return false;
    };
    const auto rank = [&](uint32_t pin) { return std::pair{engine.endpoint_setup_slack(pin) + (credit.empty() ? 0. : credit[pin]), pin}; };
    absl::flat_hash_map<uint32_t, float> spent_paths;  // the slack of each endpoint whose path had nothing left to try
    const auto spent_path = [&](uint32_t pin) {
      const auto at = spent_paths.find(pin);
      return at != spent_paths.end() && at->second == engine.endpoint_setup_slack(pin);
    };
    // Replanning virtual trees makes each trial of a repair more expensive. It only serves the worst paths.
    const auto limit = repair ? kPathsPerSet : kPathLimit;
    size_t changed = 0, idle = 0, paths = kPathsPerSet;
    engine.defer_required(true);
    while (active && changed < ceiling && idle < limit && stats.searched && !stats.stopped && !out_of_work()) {
      auto& pins = active->pins;
      std::erase_if(pins, [&](auto pin) {
        return (stats.bounded_candidate && engine.endpoint_setup_slack(pin) >= 0) || (!credit.empty() && rank(pin).first > active->slack_limit);
      });
      if (stats.bounded_candidate && stats.sweeps) {
        distinct_drivers(engine, pins);
      }
      // More rounds only cost area once the clocks are met, and the worst slack stays when the latest path has nothing left to try.
      if (pins.empty() || (stats.paths_checked >= limit && (engine.wns() >= 0 || spent_path(*std::ranges::min_element(pins, {}, rank))))) {
        break;
      }
      std::erase_if(pins, spent_path);
      const auto count = std::min({paths, pins.size(), ceiling - changed});
      std::ranges::partial_sort(pins, pins.begin() + count, {}, rank);
      ++stats.sweeps;
      std::vector<Move> moves;
      absl::flat_hash_set<uint32_t> picked;
      for (const auto ep : std::span(pins).first(count)) {
        ++stats.paths_checked;
        const auto path = engine.worst_path(ep);
        if (std::ranges::any_of(path, [&](const auto& point) { return picked.contains(group_at(point.pin)); })) {
          continue;  // it gains from that change
        }
        if (const auto move = best_on(path)) {
          moves.push_back(*move);
          picked.insert(move->group);
          ++stats.selected;
          stats.violating += engine.endpoint_setup_slack(ep) < 0;
        } else {
          spent_paths[ep] = engine.endpoint_setup_slack(ep);
          ++idle;
        }
      }
      size_t kept = 0;
      std::vector<std::span<const Move>> sets;
      if (!moves.empty()) {
        sets.emplace_back(moves);
      }
      while (!sets.empty()) {
        const auto set = sets.back();
        sets.pop_back();
        const bool helps = keep(set, active->slack_limit);
        if (helps || set.size() == 1) {
          for (const auto& move : set) {
            auto& record = records[{move.from, move.to}];
            ++record.trials;
            record.kept += helps;
            ++turns[move.group].trials;
            turns[move.group].failed = helps ? kNone : move.to;
          }
        } else {
          sets.push_back(set.subspan(set.size() / 2));
          sets.push_back(set.first(set.size() / 2));
        }
        if (helps) {
          kept += set.size();
          idle = 0;
        } else if (++idle >= limit) {
          break;
        }
      }
      if (kept) {
        changed += kept;
        paths = kept < moves.size() ? kPathsPerSet : std::max(paths, 2 * kept);
        active = setup_window();
      }
    }
    engine.defer_required(false);
    engine.settle();
    return changed;
  };
  if (options.local_logic) {
    options.delay_sweeps = options.area_sweeps = 0;
    std::optional<fast::Engine::Setup_window> shortlist;
    if (stats.bounded_candidate && stats.searched) {
      // One edit of a definition changes every instance. A window of
      // hundreds of late endpoints can still get path trials when they
      // share a handful of drivers.
      auto& engine = session.engine();
      shortlist = plan.reused ? setup_window() : initial_window;
      if (shortlist) {
        std::erase_if(shortlist->pins, [&](auto pin) { return !(engine.endpoint_setup_slack(pin) < 0); });
        stats.late_endpoints = shortlist->pins.size();
        distinct_drivers(engine, shortlist->pins);
        if (shortlist->pins.size() > kPathLimit) {
          options.frozen_sweeps = 1;
          stats.batch_candidate = true;
        }
      }
    }
    if (options.frozen_sweeps) {
      std::vector<Drive_steps> steps(types.types());
      for (const auto& ladder : ladders) {
        for (size_t i = 0; i < ladder.size(); ++i) {
          const auto& size = ladder[i];
          auto& step = steps[size.type];
          step.fanout = cells.gate(size.gate).max_fanout.value_or(0);
          if (i) {
            step.weaker = ladder[i - 1].type;
          }
          if (i + 1 < ladder.size()) {
            step.stronger = ladder[i + 1].type;
          }
        }
      }
      std::vector<uint8_t> editable(groups.size());
      for (uint32_t g = 0; g < groups.size(); ++g) {
        const auto cell = groups[g].front(), ladder = ladder_of[netlist.type_of(cell)];
        editable[g] = ladder != kNone && plan.active(g) && !finished(cell)
                      && (!explicit_cell[cell] || std::ranges::all_of(ladders[ladder], [&](const auto& s) { return compatible(g, s.type); }));
      }
      size_frozen(session, inputs, options, groups, editable, steps, stats, spent);
      // A failed joint step should not force BSYN to restructure a path
      // that one checked strength can fix. Reuse the original shortlist
      // after rollback. Replanning virtual trees makes each trial more
      // expensive, so that repair gives up sooner.
      if (stats.batch_candidate && stats.frozen.epochs == stats.frozen.rejected && !stats.work_limited && !stats.stopped) {
        size_paths(inputs.virtual_data_limits != nullptr, std::move(shortlist));
      }
    } else if (!stats.bounded_candidate || stats.late_endpoints) {
      size_paths(false, std::move(shortlist));
    }
  }
  if (options.meet_limits && stats.searched) {
    constexpr unsigned kLimitPasses = 4;
    constexpr float kCloser = 0.95f;  // a strength that cannot end an excess has to take at least the rest of it away
    auto& engine = session.engine();
    engine.defer_required(true);
    const float worst = std::min(0.f, engine.wns());
    struct Driver {
      std::span<const uint32_t> cells;                // the occurrences of one definition cell
      std::vector<std::pair<float, uint32_t>> sizes;  // the area and the type of each strength it can take, the smallest first
    };
    const auto driver_at = [&](uint32_t c) {
      Driver driver;
      const auto old = netlist.type_of(c);
      const auto add = [&](uint32_t type) {
        if (type != old && types.type(type).area >= types.type(old).area) {
          driver.sizes.emplace_back(types.type(type).area, type);
        }
      };
      if (const auto group = group_of(c); group != kNone) {
        if (plan.active(group) && !dissolved[group] && ladder_of[old] != kNone) {
          driver.cells = groups[group];
          for (const auto& size : sizes(group, old)) {
            add(size.type);
          }
        }
      } else if (const auto* ladder = registers_of[old]; ladder && bound.cell_node[c].is_valid()) {
        const auto key = bound.cell_node[c].get_definition_index();
        if (const auto found = register_cells.find({key.gid, key.value}); found != register_cells.end()) {
          driver.cells = found->second;
          for (const auto& cell : *ladder) {
            if (const auto type = types.find(cell.name); type != kNone && registers_of[type] == ladder) {
              add(type);
            }
          }
          std::ranges::stable_sort(driver.sizes, {}, [](const auto& size) { return size.first; });
        }
      }
      return driver;
    };
    const auto retype = [&](const Driver& driver, uint32_t type) {
      const auto edits = batch_edit(engine);
      for (const auto c : driver.cells) {
        engine.resize_cell(c, type);
      }
    };
    bool changed = true;
    for (unsigned pass = 0; pass < kLimitPasses && changed && !stats.stopped; ++pass) {
      changed = false;
      std::vector<uint32_t> over;  // a cell of each driver
      std::unordered_set<uint32_t> roots, listed;
      for (const auto pin : netlist.order()) {
        const auto net = netlist.net_of(pin);
        const auto root = net == kNone ? kNone : netlist.driver_of(net);
        // The builder of a clock tree chose its strengths together with the arrivals at the registers.
        if (root == kNone || clock_net(net) || engine.clock_network(root) || !engine.trial_electrical(pin).count || !roots.insert(root).second) {
          continue;
        }
        if (const auto driver = driver_at(netlist.cell_of(root)); !driver.sizes.empty() && listed.insert(driver.cells.front()).second) {
          over.push_back(driver.cells.front());
        }
      }
      for (const auto cell : over) {
        if (!admitted()) {
          break;
        }
        engine.accept_edits();
        const auto old = netlist.type_of(cell);
        const auto driver = driver_at(cell);
        std::set<uint32_t> nets;
        for (const auto c : driver.cells) {
          for (uint32_t local = 0; local < types.type(old).pin_count; ++local) {
            if (const auto pin = netlist.pin(c, local); pin != kNone && netlist.net_of(pin) != kNone) {
              nets.insert(netlist.net_of(pin));
            }
          }
        }
        const auto excess = [&] {
          float sum = 0;
          for (const auto net : nets) {
            if (const auto root = netlist.driver_of(net); root != kNone) {
              sum += engine.trial_electrical(root).excess;
            }
            for (const auto sink : netlist.sinks_of(net)) {
              sum += engine.trial_electrical(sink).excess;
            }
          }
          return sum;
        };
        float least = excess();
        uint32_t best = kNone;
        const auto mark = engine.mark();
        for (const auto type : driver.sizes | std::views::values) {
          if (!(least > 0)) {
            break;  // also when the stronger driver in front of it was enough
          }
          if (refused.contains({old, type})) {
            continue;
          }
          try {
            retype(driver, type);
          } catch (const std::exception&) {
            engine.rollback(mark);
            refused.emplace(old, type);
            continue;
          }
          ++stats.trials;
          if (const float left = excess(); left < kCloser * least && engine.preserves_setup(mark, 0, worst)) {
            least = left;
            best = type;
          }
          engine.rollback(mark);
        }
        if (best == kNone) {
          continue;
        }
        retype(driver, best);
        changed = true;
        ++unchecked;
        if (registers_of[old]) {
          const auto key = bound.cell_node[cell].get_definition_index();
          register_start.try_emplace({key.gid, key.value}, old);
        }
      }
      engine.accept_edits();
    }
    tns_floor = std::min(tns_floor, engine.tns());
    engine.defer_required(false);
  }
  float period = 0;
  for (const auto& clock : session.engine().constraints().clocks) {
    if (std::isfinite(clock.period_ps)) {
      period = std::max(period, clock.period_ps);
    }
  }
  const auto guard = static_cast<float>(period * inputs.critical_targets->window_percent / 100);
  unsigned delay_visits = 0;
  bool joint_gain = false;
  // Revisit the driver after its tree shrinks.
  const auto area_sweeps = recovery ? 2u : options.area_sweeps;
  // Leave room for recovery even when the clock is impossible to meet.
  const auto delay_limit = stats.work_limit - (area_sweeps ? stats.work_limit / 8 : 0);
  const auto reserve_area = [&] {
    return (joint_gain && options.delay_budget && delay_visits >= options.delay_budget) || exhausted(delay_limit);
  };
  // Near the limit, defer retries that cost more than an average visit
  // and failed last time. Keep the most critical cells first regardless.
  std::vector<uint64_t> last_cost(stats.work_limit ? groups.size() : 0);
  uint64_t previous_work = 0, average_cost = 0;
  // ---- Delay: select again after each change to the critical paths.
  for (uint32_t sweep = 0; sweep < options.delay_sweeps && !stats.stopped && !reserve_area();
       ++sweep) {
    if (sweep != 0) {
      evaluate(true);
    }
    auto &engine = session.engine();
    // The cell ceiling bounds the cells a sweep changes, not the cells it looks at. Of several paths that are critical
    // alike (the bits of a shifter, of a mux) the first cells by rank may have no faster size and no pin to trade: a
    // cut by rank would end the sweep there, with the cells that can gain not visited.
    const auto& policy = *inputs.critical_targets;
    auto in_window = policy;
    in_window.max_cell_percent = policy.max_cell_percent > 0 ? 100 : 0;
    const auto targets = timing::rank_critical_cells(engine, bound, in_window);
    // A share of a few cells is still one cell: a nonzero share never rounds to none.
    const auto share = static_cast<size_t>(std::floor(static_cast<double>(targets.population()) * policy.max_cell_percent / 100));
    const auto ceiling = policy.max_cell_percent > 0 && targets.population() > 0 ? std::max<size_t>(1, share) : share;
    engine.defer_required(true);  // most trials are refused
    // A passing design may hoist a critical input for free. The BSYN delay objective can
    // also spend area on a faster driver, so compare the actual slack throughout that sweep.
    const bool met = hoist_inputs && engine.wns() >= 0 && std::isfinite(engine.wns());
    const bool speed = met && options.size_passing_path;
    const auto worst = [&] { return speed ? engine.wns() : std::min(0.f, engine.wns()); };
    // Improving one of several tied bits changes neither WNS nor TNS. Count progress
    // across the window above the worst passing slack, fixed for this sweep.
    const bool window_score = options.joint_timing && engine.critical_relations() == 1 && std::isfinite(engine.wns());
    const float limit = speed ? engine.wns() + guard : window_score ? timing::window_limit(longest, engine.wns(), percent) : 0.f;
    const auto total = [&] { return speed || window_score ? engine.tns_below(limit) : engine.tns(); };
    float tns = total(), wns = worst();
    const auto sweep_tns = tns, sweep_wns = wns;

    // The absolute setup window can be empty. Rank drivers relative to the
    // worst slack. Where the slacks are about the same (loss_ps), visit loads before their drivers.
    std::vector<timing::Critical_target> passing;
    size_t candidates = targets.candidates();
    if (speed && targets.cells().empty() && guard > 0 && policy.max_cell_percent > 0) {
      const auto& order = netlist.order();
      std::vector<std::pair<float, uint32_t>> ranked;
      for (auto it = order.rbegin(); it != order.rend(); ++it) {
        const auto c = netlist.cell_of(*it);
        if (netlist.is_driver(*it) && engine.timed_combinational()[c] && bound.cell_node[c].is_valid() && sizable_target(c) && !engine.clock_network(*it)
            && engine.slack(*it) < limit) {
          ranked.emplace_back(std::floor((engine.slack(*it) - wns) / loss_ps), c);
        }
      }
      candidates = ranked.size();
      std::stable_sort(ranked.begin(), ranked.end(), [](auto a, auto b) { return a.first < b.first; });
      for (const auto& [slack, c] : ranked) {
        passing.push_back({.node = bound.cell_node[c].get_definition_index()});
      }
    }
    auto selected = passing.empty() ? targets.cells() : std::span<const timing::Critical_target>(passing);
    const auto start_work = work();
    if (delay_limit && passing.empty() && start_work < delay_limit && previous_work > delay_limit - start_work) {
      passing.assign(selected.begin(), selected.end());
      const auto keep = std::min(passing.size(), std::max<size_t>(1, ceiling / 10));
      std::stable_partition(passing.begin() + keep, passing.end(), [&](const auto& t) {
        const auto found = index.find(std::pair{t.node.gid, t.node.value});
        if (found == index.end() || found->second == kNone) {
          return true;
        }
        const auto group = found->second;
        return refusal[group].empty() || last_cost[group] <= average_cost;
      });
      selected = passing;
    }
    float met_slack = engine.wns();
    const auto sweep_met_slack = met_slack;
    if (sweep == 0) {
      stats.population = targets.population();
      stats.candidates = candidates;
      stats.selected = std::min(selected.size(), ceiling);
      const auto first = targets.cells().first(std::min(targets.cells().size(), ceiling));
      stats.violating = static_cast<size_t>(std::count_if(first.begin(), first.end(), [](const auto& t) { return t.violating(); }));
    }
    if ((plan.reused || plan.settled) && !stats.searched) {
      break;
    }
    ++stats.sweeps;
    uint32_t moved = 0;
    size_t changed = 0;  // cells with a kept move, against the ceiling
    uint32_t moved_before = 0;
    std::vector<bool> visited(groups.size());
    // The input load seen by a shared driver depends on all its branches. A
    // single weaker branch can lose more on its own arc than the driver gains.
    // Try the siblings together before screening individual arc improvements.
    std::set<uint32_t> tried_forks;
    const auto shrink_fork = [&](uint32_t cell) {
      if (!options.size_passing_path || !data_stage(cell) || ceiling - changed < 2) {
        return false;
      }
      const auto net = input_net(cell);
      if (net == kNone || netlist.driver_of(net) == kNone || netlist.sinks_of(net).size() < 2 || netlist.sinks_of(net).size() > 32 || engine.timed_as_tree(net)
          || !tried_forks.insert(net).second) {
        return false;
      }
      struct Branch {
        uint32_t group, small, middle;
      };
      std::vector<Branch> fork;
      for (const auto pin : netlist.sinks_of(net)) {
        const auto c = netlist.cell_of(pin);
        const auto type = netlist.type_of(c);
        if (ladder_of[type] == kNone || !tree_kind(c)) {
          continue;
        }
        const auto id = group_of(c);
        if (id == kNone || dissolved[id] || !plan.active(id) || (visited[id] && c != cell)
            || std::ranges::any_of(fork, [id](const auto& branch) { return branch.group == id; }) || !std::ranges::all_of(groups[id], data_stage)) {
          continue;
        }
        const auto cap = cells.gate(gate_of[type]).cap[0];
        auto small = type, middle = type;
        for (const auto& size : ladders[ladder_of[type]]) {
          const auto load = cells.gate(size.gate).cap[0];
          if (size.area > types.type(type).area || load >= cap) {
            continue;
          }
          if (load < cells.gate(gate_of[small]).cap[0]) {
            small = size.type;
          }
          if (std::abs(load - cap / 2) < std::abs(cells.gate(gate_of[middle]).cap[0] - cap / 2)) {
            middle = size.type;
          }
        }
        if (small != type) {
          fork.push_back({id, small, middle == type ? small : middle});
        }
      }
      if (fork.size() < 2 || fork.size() > ceiling - changed) {
        return false;
      }
      for (bool smallest : {false, true}) {
        if (smallest && std::ranges::all_of(fork, [](const Branch& b) { return b.small == b.middle; })) {
          break;
        }
        const auto mark = engine.mark();
        ++stats.trials;
        bool valid = true;
        engine.group_edits(true);
        try {
          for (const auto& b : fork) {
            resize(engine, b.group, smallest ? b.small : b.middle);
          }
        } catch (const std::exception&) {
          valid = false;
        }
        engine.group_edits(false);
        if (valid && worst() >= wns - tie_ps && total() >= tns - tie_ps && (worst() > wns + gain_ps || total() > tns + gain_ps)
            && (options.setup_guard < 0 || engine.preserves_setup(mark, options.setup_guard))
            && std::ranges::none_of(fork, [&](const Branch& b) { return electrical(engine, b.group); })) {
          for (const auto& b : fork) {
            visited[b.group] = true;
            refusal[b.group].clear();
          }
          joint_gain = true;
          changed += fork.size() - 1;  // the loop accounts for the current cell
          ++moved;
          wns = met_slack = worst();
          tns = total();
          return true;
        }
        engine.rollback(mark);
      }
      return false;
    };
    // A stronger register costs the logic in front of it next to nothing. Those that launch into the window go first, by
    // their scores, so the gates behind them are sized for the edges they get.
    if (!met || speed) {
      std::vector<std::pair<float, const std::vector<uint32_t>*>> launches;
      for (const auto& [key, occurrences] : register_cells) {
        float score = -1;
        for (const auto c : occurrences) {
          for (uint32_t local = 0; local < types.type(netlist.type_of(c)).pin_count; ++local) {
            if (const auto pin = netlist.pin(c, local); netlist.is_driver(pin)) {
              score = std::max(score, speed && engine.slack(pin) < limit ? limit - engine.slack(pin) : engine.criticality(pin));
            }
          }
        }
        if (score >= 0) {
          launches.emplace_back(score, &occurrences);
        }
      }
      std::ranges::stable_sort(launches, std::greater{}, [](const auto& l) { return l.first; });
      launches.resize(std::min(launches.size(), std::max<size_t>(1, static_cast<size_t>(register_cells.size() * policy.max_cell_percent / 100))));
      for (const auto& [score, occurrences] : launches) {
        if (reserve_area() || !admitted()) {
          break;
        }
        engine.accept_edits();
        const auto current = netlist.type_of(occurrences->front());
        const auto* ladder = registers_of[current];
        const auto limits = electrical_at(engine, *occurrences, all_limits);
        const auto mark = engine.mark();
        const auto retype = [&](uint32_t type) {
          const auto edits = batch_edit(engine);
          for (const auto c : *occurrences) {
            engine.resize_cell(c, type);
          }
        };
        uint32_t best = kNone;
        float best_tns = tns, best_wns = wns;
        for (const auto& cell : *ladder) {
          const auto type = types.find(cell.name);
          if (type == kNone || type == current || registers_of[type] != ladder || refused.contains({current, type})) {
            continue;
          }
          try {
            retype(type);
          } catch (const std::invalid_argument&) {
            engine.rollback(mark);
            refused.emplace(current, type);
            continue;
          }
          ++stats.trials;
          const float t = total(), w = worst();
          if (((t > best_tns + gain_ps && w >= best_wns - tie_ps) || (w > best_wns + gain_ps && t >= best_tns - tie_ps))
              && electrical_at(engine, *occurrences, limits) <= limits && (options.setup_guard < 0 || engine.preserves_setup(mark, options.setup_guard))) {
            best = type;
            best_tns = t;
            best_wns = w;
          }
          engine.rollback(mark);
        }
        if (best != kNone) {
          retype(best);
          tns = total();
          wns = worst();
          met_slack = wns;
          ++moved;
          const auto key = bound.cell_node[occurrences->front()].get_definition_index();
          register_start.try_emplace({key.gid, key.value}, current);
        }
      }
      moved_before = moved;
    }
    uint32_t priced_group = kNone;
    uint64_t start_visit = 0, visits = 0;
    const auto finish_visit = [&] {
      if (priced_group != kNone) {
        last_cost[priced_group] = engine.edit_work() - start_visit;
        priced_group = kNone;
      }
    };
    for (const auto& target : selected) {
      finish_visit();
      changed += moved != moved_before;
      moved_before = moved;
      if (changed >= ceiling) {
        break;
      }
      if (!target.violating() && !met) {
        continue;
      }
      const auto found = index.find(std::pair{target.node.gid, target.node.value});
      if (found == index.end() || found->second == kNone ||
          !plan.active(found->second) || dissolved[found->second] ||
          visited[found->second]) {
        continue;
      }
      const auto group = found->second;
      visited[group] = true;
      if (reserve_area() || !admitted()) {
        break;
      }
      ++delay_visits;
      engine.accept_edits();
      // The estimate reads the occurrence with the least slack.
      uint32_t cell = groups[group].front();
      for (float least = std::numeric_limits<float>::infinity();
           const auto c : groups[group]) {
        if (const auto slack = slack_of(engine, c); slack < least) {
          least = slack;
          cell = c;
        }
      }
      const auto current = netlist.type_of(groups[group].front());
      auto around = surroundings(engine, cell);
      if (alike(refusal[group], around)) {
        continue;
      }
      if (delay_limit) {
        priced_group = group;
        start_visit = engine.edit_work();
        ++visits;
      }
      if (shrink_fork(cell)) {
        continue;
      }
      refusal[group] = std::move(around); // until a move below is kept
      // A move is kept when it gains total negative slack without losing worst
      // slack, or the reverse, and puts no pin of the cell over an electrical
      // limit.
      const auto limits = electrical(engine, group, all_limits);
      const auto safe = [&](size_t mark) {
        return options.setup_guard < 0 ||
               engine.preserves_setup(mark, options.setup_guard);
      };
      const auto gains = [&](float t, float w, float than_tns, float than_wns) {
        return ((t > than_tns + gain_ps && w >= than_wns - tie_ps) || (w > than_wns + gain_ps && t >= than_tns - tie_ps))
               && electrical(engine, group, limits) <= limits;
      };
      // Pins first: a trade costs no area. Two inputs that read the same way,
      // one of them inside the window (the pin score of the selection,
      // Critical_targets::pin_score), trade nets when the estimate says the
      // cell gains.
      if (!fixed_pins[group] && !met) {
        const auto now = arrival_as(engine, cell, current);
        const Alike *pick = nullptr;
        float most = gain_ps;
        for (const auto &pair : alike_of[group]) {
          if (engine.criticality(netlist.pin(cell, pair.a)) < 0 &&
              engine.criticality(netlist.pin(cell, pair.b)) < 0) {
            continue;
          }
          if (const auto gain =
                  now - arrival_as(engine, cell, current, pair.a, pair.b);
              gain > most) {
            most = gain;
            pick = &pair;
          }
        }
        if (pick != nullptr) {
          const auto mark = engine.mark();
          if (!trade(engine, group, pick->a, pick->b)) {
            engine.rollback(mark);
            fixed_pins[group] = true;
          } else {
            ++stats.trials;
            if (const float t = total(), w = worst();
                gains(t, w, tns, wns) && safe(mark)) {
              const auto a = source_of(cell, pick->i);
              pending.insert_or_assign(input_key(cell, pick->i), source_of(cell, pick->j));
              pending.insert_or_assign(input_key(cell, pick->j), a);
              rewires.push_back({group, pick->i, pick->j, 0});
              tns = t;
              wns = w;
              ++moved;
              refusal[group].clear();
            } else {
              engine.rollback(mark);
            }
          }
        }
      }
      // Then the critical inputs that read a tree cell, each one level up.
      bool flipped = false;
      if (hoist_inputs) {
        const auto &ports = cells.cells().type(gate_of[current]);
        for (uint8_t i = 0; i < ports.inputs.size(); ++i) {
          const auto pin = netlist.pin(cell, ports.inputs[i]);
          if (pin == kNone || engine.criticality(pin) < 0) {
            continue;
          }
          const auto up = above(cell, pin, i);
          if (up.levels == 0) {
            continue;
          }
          const auto mark = engine.mark();
          if (!hoist(engine, group, netlist.local_of(pin), i, up)) {
            engine.rollback(mark);
            continue;
          }
          ++stats.trials;
          const float t = total(), w = worst(), raw = engine.wns();
          // Moving feedback in front of a loaded output buffer can cost the
          // already late output a little slack while shortening the register
          // path. Keep passing checks closed and the old WNS as the floor.
          const bool split_tree
              = options.realized && !met && options.setup_guard == 0 && !engine.constraints().port_period_ps.empty() && outputs.contains(group_of(up.last));
          if ((met ? raw > met_slack + gain_ps && t >= tns - tie_ps && electrical(engine, group, limits) <= limits : gains(t, w, tns, wns))
              && (safe(mark) || (split_tree && engine.preserves_setup(mark, 0, wns)))) {
            pending.insert_or_assign(input_key(cell, i), source_of(up.last, 0));
            rewires.push_back({group, i, 0, up.levels});
            tns = t;
            wns = w;
            met_slack = raw;
            ++moved;
            refusal[group].clear();
            if (up.twin != kNone) {
              // The cell computes another function of its pins now: no pin pair
              // or size of the old one applies.
              ++stats.flipped;
              fixed_pins[group] = true;
              flipped = true;
              break;
            }
          } else {
            engine.rollback(mark);
          }
        }
      }
      if (ladder_of[current] == kNone || (met && !speed) || flipped) {
        continue;
      }
      // The drive strengths the estimate says are faster for this occurrence,
      // the fastest first.
      const auto now = arrival_as(engine, cell, current);
      std::vector<std::pair<float, uint32_t>> faster;
      for (const auto& size : sizes(group, current)) {
        if (folded_input[group] && cells.gate(size.gate).cap[0] > cells.gate(gate_of[current]).cap[0] + kSame) {
          continue;
        }
        if (size.type != current) {
          if (const auto gain = now - arrival_as(engine, cell, size.type); gain > gain_ps) {
            faster.emplace_back(gain, size.type);
          }
        }
      }
      if (faster.empty()) {
        continue;
      }
      std::stable_sort(
          faster.begin(), faster.end(),
          [](const auto &a, const auto &b) { return a.first > b.first; });
      if (faster.size() > kTries) {
        faster.resize(kTries);
      }
      uint32_t best = kNone;
      float best_tns = tns, best_wns = wns;
      for (const auto &[gain, type] : faster) {
        const auto mark = engine.mark();
        if (!attempt(engine, mark, group, current, type)) {
          continue;
        }
        if (const float t = total(), w = worst();
            gains(t, w, best_tns, best_wns) && safe(mark)) {
          best = type;
          best_tns = t;
          best_wns = w;
        }
        engine.rollback(mark);
      }
      if (best != kNone) {
        resize(engine, group, best);
        tns = total();
        wns = worst();
        met_slack = wns;
        ++moved;
        refusal[group].clear();
      }
    }
    finish_visit();
    previous_work = work() - start_work;
    average_cost = visits ? previous_work / visits : 0;
    // The next sweep selects again around the new worst path; it is worth its
    // evaluation while this one gained more than a batch of edits may lose.
    if (reserve_area() || moved == 0
        || (met ? met_slack - sweep_met_slack < loss_ps : tns - sweep_tns < kSweepGain * -sweep_tns && wns - sweep_wns < loss_ps)) {
      break;
    }
  }

  // ---- Area: timed cells outside the window, with slack beyond the guard
  // band.
  for (uint32_t sweep = 0; stats.searched && sweep < area_sweeps && !stats.stopped && !out_of_work(); ++sweep) {
    evaluate();
    auto &engine = session.engine();
    const auto arcs = engine.cell_criticality();
    // In a speed run even short paths can have negative slack. Use the
    // same boundary as the critical-arc selector for each setup relation.
    // A design that passes uses its own period for each guard band.
    const float worst_slack = engine.wns();
    const float preserved_total = options.joint_timing ? engine.tns() : 0.f;
    const bool relative = recovery || (options.size_passing_path && !options.area_priority && !(worst_slack >= 0));
    float area_guard = guard;
    const bool multiple = engine.critical_relations() > 1 && !engine.approximate_criticality();
    fast::Engine::Setup_guards guards;
    std::vector<float> room;
    if (recovery) {
      if (!engine.critical_relations() || engine.approximate_criticality()) {
        break;
      }
      room = engine.window_room(options.recovery_margin_percent, &guards);
      area_guard = guards.least_ps;
    } else if (multiple) {
      guards = engine.setup_guards(inputs.critical_targets->window_percent, relative);
      // Only a prefilter. Every touched launch/capture pair must also
      // pass its own guard before any trial can commit.
      area_guard = guards.least_ps;
    } else if (relative) {
      if (!engine.critical_relations() || engine.approximate_criticality() || arcs.empty()) {
        break;
      }
      float budget = 0;
      for (const auto pin : engine.endpoint_pins()) {
        if (engine.endpoint_setup_slack(pin) < 0) {
          budget = engine.setup_budget_ps(pin);
          break;
        }
      }
      if (budget <= 0) {
        break;
      }
      area_guard = static_cast<float>(timing::window_limit(budget, worst_slack, inputs.critical_targets->window_percent));
    }
    // An edit can change another path through its input load. Check all
    // affected endpoints, including shared occurrences and passing paths.
    const auto safe_area = [&](size_t mark) {
      if (options.joint_timing
          && (engine.wns() < worst_slack - tie_ps || engine.tns() < preserved_total - tie_ps || !engine.preserves_setup(mark, 0, area_guard))) {
        return false;
      }
      if ((recovery || multiple) && !engine.preserves_guards(mark, guards)) {
        return false;
      }
      if (recovery) {
        return engine.wns() >= worst_slack - tie_ps && engine.preserves_setup(mark, 0);
      }
      // The guard band trades the endpoints in it against each other. One that fails has nothing to give.
      if (options.area_priority && !engine.preserves_setup(mark, 0)) {
        return false;
      }
      return !relative || (engine.wns() >= worst_slack - tie_ps && engine.tns() >= stats.tns_before_ps - tie_ps && engine.preserves_setup(mark, 0, area_guard));
    };
    const auto can_shrink = [&](uint32_t c) {
      const auto slack = slack_of(engine, c);
      const auto out = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output);
      // The builder of a clock tree chose its strengths together with the arrivals at the registers.
      if (inputs.physical_clock_tree && out != kNone && engine.clock_network(out)) {
        return false;
      }
      if (recovery) {
        if (out == kNone || !std::isfinite(room[out]) || room[out] <= tie_ps || !std::isfinite(slack) || slack <= area_guard) {
          return false;
        }
        const auto net = netlist.net_of(out);
        return net != kNone && !(roles[net] & (attrs::signal_clock | attrs::signal_reset)) && !engine.clock_network(out) && !engine.timed_as_tree(net)
               && (!tree_kind(c) || data_stage(c));
      }
      return (options.area_priority || arcs.empty() || arcs[c].score < 0) && std::isfinite(slack) && slack > area_guard;
    };
    engine.defer_required(true);
    ++stats.sweeps;
    // Sinks first: a smaller sink is less load for the cells before it.
    std::vector<uint32_t> position(netlist.pins(), 0);
    std::vector<uint32_t> level(netlist.pins(), 0); // cells in front of a pin
    {
      uint32_t at = 0;
      for (const auto pin : netlist.order()) {
        position[pin] = at++;
        if (!netlist.is_driver(pin)) {
          const auto net = netlist.net_of(pin);
          if (net != kNone && netlist.driver_of(net) != kNone) {
            level[pin] = level[netlist.driver_of(net)];
          }
          continue;
        }
        const auto cell = netlist.cell_of(pin);
        for (const auto &arc :
             types.arcs_into(netlist.type_of(cell), netlist.local_of(pin))) {
          if (arc.kind == fast::Arc_kind::combinational) {
            level[pin] =
                std::max(level[pin], level[netlist.pin(cell, arc.from)] + 1);
          }
        }
      }
    }
    std::vector<uint32_t> order;
    for (uint32_t group = 0; group < groups.size(); ++group) {
      const auto current = netlist.type_of(groups[group].front());
      bool free = !outputs.contains(group) && plan.active(group) && !dissolved[group] && ladder_of[current] != kNone
                  && ladders[ladder_of[current]].front().type != current;
      for (const auto c : groups[group]) {
        if (!free) {
          break;
        }
        free = can_shrink(c);
      }
      if (free) {
        order.push_back(group);
      }
    }
    const auto level_of = [&](uint32_t group) {
      uint32_t deepest = 0;
      for (const auto c : groups[group]) {
        for (uint32_t local = 0;
             local < types.type(netlist.type_of(c)).pin_count; ++local) {
          deepest = std::max(deepest, level[netlist.pin(c, local)]);
        }
      }
      return deepest;
    };
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
      const auto x = level_of(a), y = level_of(b);
      return x != y ? x > y
                    : position[netlist.first_pin(groups[a].front())] >
                          position[netlist.first_pin(groups[b].front())];
    });
    uint32_t moved = 0;
    float base = relative ? 0.f : engine.tns_below(area_guard);
    // Cells at one logic level share no path, so the estimate that clears each
    // of them clears them together: they shrink as one edit the timer judges
    // once. A refused edit goes on without the cells that got late. It is only
    // split when none of them did.
    const auto in_time = [&](uint32_t group) { return std::ranges::none_of(groups[group], [&](uint32_t c) { return slack_of(engine, c) < area_guard; }); };
    struct Shrink {
      uint32_t group = 0;
      unsigned limits = 0;
      std::vector<uint32_t> sizes; // the smallest last
    };
    const auto shrink = [&](auto &self, std::span<Shrink> cells_of) -> void {
      std::vector<Shrink> batch;
      for (auto &cell : cells_of) {
        batch.push_back(std::move(cell));
      }
      while (!batch.empty() && admitted()) {
        engine.accept_edits();
        const auto mark = engine.mark();
        const auto refuse = [&](const std::vector<bool> &bad) {
          for (size_t k = 0; k < batch.size(); ++k) {
            if (bad[k]) {
              batch[k].sizes.pop_back();
            }
          }
          std::erase_if(batch,
                        [](const Shrink &cell) { return cell.sizes.empty(); });
        };
        std::vector<bool> bad(batch.size());
        bool any = false;
        engine.group_edits(true);
        for (size_t k = 0; k < batch.size(); ++k) {
          const auto from = netlist.type_of(groups[batch[k].group].front());
          const auto to = batch[k].sizes.back();
          bad[k] = refused.contains({from, to});
          if (!bad[k]) {
            try {
              resize(engine, batch[k].group, to);
            } catch (const std::exception &) {
              refused.emplace(from, to);
              bad[k] = true;
            }
          }
          any = any || bad[k];
        }
        engine.group_edits(false);
        if (any) {
          engine.rollback(mark);
          refuse(bad);
          continue;
        }
        ++stats.trials;
        for (size_t k = 0; k < batch.size(); ++k) {
          bad[k] = electrical(engine, batch[k].group, batch[k].limits) > batch[k].limits;
          any = any || bad[k];
        }
        const float below = any || relative ? 0.f : engine.tns_below(area_guard);
        if (!any && below >= base - tie_ps && safe_area(mark)) {
          base = below;
          moved += static_cast<uint32_t>(batch.size());
          return;
        }
        if (!any && batch.size() > 1) {  // the cells that the late paths go through do not fit, the others do
          engine.settle();
          for (size_t k = 0; k < batch.size(); ++k) {
            bad[k] = !in_time(batch[k].group);
            any = any || bad[k];
          }
        }
        engine.rollback(mark);
        if (any) {
          refuse(bad);
        } else if (batch.size() == 1) {
          refuse({true});
        } else {
          const auto half = batch.size() / 2;
          self(self, std::span{batch}.first(half));
          self(self, std::span{batch}.subspan(half));
          return;
        }
      }
    };
    for (size_t at = 0; at < order.size() && !stats.stopped && !out_of_work();) {
      engine.settle(); // the estimates below read the slack of each cell
      std::vector<Shrink> batch;
      const auto depth = level_of(order[at]);
      for (; at < order.size() && level_of(order[at]) == depth; ++at) {
        const auto group = order[at];
        const auto current = netlist.type_of(groups[group].front());
        Shrink cell{group, 0, {}};
        for (const auto& size : sizes(group, current)) {
          if (size.type == current ||
              size.area >= types.type(current).area ||
              cell.sizes.size() == kTries) {
            break;
          }
          // The slack the estimate leaves every occurrence must clear the guard
          // before the timer is asked.
          bool clears = true;
          for (const auto c : groups[group]) {
            const auto slower = arrival_as(engine, c, size.type) -
                                arrival_as(engine, c, current);
            clears = clears && slack_of(engine, c) - slower > area_guard;
          }
          if (clears) {
            cell.sizes.push_back(size.type);
          }
        }
        if (!cell.sizes.empty()) {
          cell.limits = electrical(engine, group, all_limits);
          std::ranges::reverse(cell.sizes);
          batch.push_back(std::move(cell));
        }
      }
      shrink(shrink, batch);
    }
    // Then the buffers whose loads fit on the net in front of them. Those with
    // time to spare go together while they share no net, and a batch that costs
    // too much goes on without the ones that got late. One on an urgent path
    // goes alone, and only when no endpoint pays for it: a mapped tree serves
    // the driver its region assumed, and the actual one can be stronger.
    // Neither may cost the worst slack: a buffer that shields a load of the
    // worst path from a slow net stays (picorv32: the same area saved either
    // way, with a clearly shorter worst path when it stays).
    // For area recovery the slack guard already protects the worst path.
    if (collapse) {
      constexpr size_t kTogether = 256;
      struct Buffer {
        uint32_t group = 0;
        std::vector<uint32_t> fronts;
        unsigned limits = 0;
      };
      const auto exceeded = [&](const Buffer& buffer) {
        unsigned count = 0;
        for (const auto net : buffer.fronts) {
          count += net_electrical(engine, net);
        }
        return count;
      };
      const auto remove = [&](auto& self, std::vector<Buffer> batch, bool clear) -> void {
        while (!batch.empty() && admitted()) {
          engine.accept_edits();
          const float area_wns = options.area_priority ? std::min(engine.wns(), area_guard) : engine.wns();
          for (auto& buffer : batch) {
            buffer.limits = exceeded(buffer);
          }
          const auto mark = engine.mark();
          std::vector<bool> bad(batch.size());
          engine.group_edits(true);
          for (size_t k = 0; k < batch.size(); ++k) {
            bad[k] = !dissolve(engine, batch[k].group);
          }
          engine.group_edits(false);
          const auto drop = [&] {
            engine.rollback(mark);
            const bool any = std::ranges::contains(bad, true);
            size_t k = 0;
            std::erase_if(batch, [&](const Buffer&) { return bad[k++]; });
            return any;
          };
          if (std::ranges::contains(bad, true)) {
            drop();
            continue;
          }
          ++stats.trials;
          for (size_t k = 0; k < batch.size(); ++k) {
            bad[k] = exceeded(batch[k]) > batch[k].limits;
          }
          if (std::ranges::contains(bad, true)) {
            drop();
            continue;
          }
          if (const float below = relative ? 0.f : engine.tns_below(area_guard);
              below >= base - tie_ps && safe_area(mark) && engine.wns() >= area_wns - tie_ps && (clear || engine.preserves_setup(mark, 0))) {
            base = below;
            for (const auto& buffer : batch) {
              dissolved[buffer.group] = true;
              rewires.push_back({buffer.group, 0, 0, kDissolve});
            }
            moved += static_cast<uint32_t>(batch.size());
            return;
          }
          if (batch.size() == 1) {
            engine.rollback(mark);
            return;
          }
          engine.settle();
          for (size_t k = 0; k < batch.size(); ++k) {
            bad[k] = std::ranges::any_of(batch[k].fronts, [&](uint32_t net) { return engine.slack(netlist.driver_of(net)) < area_guard; });
          }
          if (!drop()) {
            const auto half = batch.begin() + static_cast<ptrdiff_t>(batch.size() / 2);
            self(self, {batch.begin(), half}, clear);
            self(self, {half, batch.end()}, clear);
            return;
          }
        }
      };
      std::vector<Buffer> together;
      std::unordered_set<uint32_t> taken;  // the nets of those buffers
      const auto flush = [&] {
        remove(remove, std::exchange(together, {}), true);
        taken.clear();
      };
      for (uint32_t group = 0; group < groups.size() && !stats.stopped && !out_of_work(); ++group) {
        if (!plan.active(group) || dissolved[group] || outputs.contains(group) || tree_kind(groups[group].front()) != 1) {
          continue;
        }
        std::vector<uint32_t> nets;
        Buffer buffer{group, {}, 0};
        const auto look = [&] {
          nets.clear();
          buffer.fronts.clear();
          for (const auto c : groups[group]) {
            if (const auto net = input_net(c); net != kNone) {
              buffer.fronts.push_back(net);
              nets.push_back(net);
            }
            const auto output = netlist.pin(c, cells.cells().type(gate_of[netlist.type_of(c)]).output);
            if (const auto net = output == kNone ? kNone : netlist.net_of(output); net != kNone) {
              nets.push_back(net);
            }
          }
        };
        look();
        if (together.size() >= kTogether || std::ranges::any_of(nets, [&](uint32_t net) { return taken.contains(net); })) {
          flush();
          look();
        }
        bool clear = true, timed = true;
        engine.settle();
        for (const auto c : groups[group]) {
          clear = clear && can_shrink(c);
          timed = timed && std::isfinite(slack_of(engine, c));
        }
        if (!timed || (!clear && (recovery || options.area_priority))) {
          continue;
        }
        if (clear) {
          taken.insert(nets.begin(), nets.end());
          together.push_back(std::move(buffer));
        } else {
          std::vector<Buffer> alone;
          alone.push_back(std::move(buffer));
          remove(remove, std::move(alone), false);
        }
      }
      flush();
    }
    if (moved == 0) {
      break;
    }
  }

  // Reprice surviving stages against the final source strengths. The subsequent
  // recovery pass preserves those loaded outputs without another speed sweep.
  if (!isolate && !recovery && !outputs.empty() && !stats.stopped && !out_of_work()) {
    auto& engine = session.engine();
    engine.accept_edits();
    engine.defer_required(true);
    for (const auto& [group, pins] : outputs) {
      if (stats.stopped || out_of_work()) {
        break;
      }
      if (!dissolved[group]) {
        size_output(engine, group, pins);
      }
    }
    engine.defer_required(false);
  }

  // ---- The result, timed from scratch; a pass that lost is undone. Local sizing that kept nothing left the design as it was timed.
  if (stats.searched && (!options.local_logic || unchecked)) {
    evaluate(true);
  }

  // A new footprint can change the limiting path even when every
  // incremental trial preserved it at fixed wire lengths. Before losing
  // the entire transaction, check only those new worst paths once.
  if (options.joint_timing && !isolate && !stats.stopped && !out_of_work() && session.engine().wns() + tie_ps < stats.wns_before_ps && size_paths(true)) {
    evaluate();
  }

  // The limit that the netlist breaks now, compared with a report from before the edits. Empty: none.
  const auto harm = [&](const fast::Report& before) -> std::string_view {
    const auto& after = session.engine().report();
    std::string_view lost;
    // Short paths timed with the setup library are estimates. The physical
    // batch is also checked on the updated RC, including the area it saves.
    const bool estimated_hold = inputs.placed && inputs.hold_liberty_text.empty();
    const float padding = estimated_hold ? .05f * longest : recovery ? 0.f : 10 * loss_ps;
    for (const auto& [pin, floor] : hold_floors) {
      if (const auto slack = session.engine().hold_slack(pin); !std::isfinite(slack) || slack + tie_ps + padding < floor) {
        lost = "hold";
        break;
      }
    }
    for (size_t i = 0; i < before.clocks.size(); ++i) {
      const auto& a = after.clocks.at(i);
      const auto& b = before.clocks[i];
      // Final recovery must preserve achieved setup time on passing clocks too.
      const bool slower = recovery ? a.wns_ps + tie_ps < b.wns_ps || a.tns_ps + tie_ps < b.tns_ps : fails_more(a, b);
      if ((recovery || options.local_logic || options.joint_timing) && (slower || a.endpoints < b.endpoints)) {
        lost = "setup";
      }
      // Unplaced, clocks are ideal: every short path misses hold by a few ps and waits for the clock tree to be padded. Only a
      // deficit that grows by a real share of the longest path is new during realization. Recovery keeps the existing floor.
      const float tolerance = recovery && !estimated_hold ? 0.f : .05F * (b.period_ps - b.wns_ps);
      if (a.hold_wns_ps + tie_ps < std::min(0.f, b.hold_wns_ps) - tolerance) {
        lost = "hold";
      }
    }
    // Allow small changes in the excess on pins already over a limit. A smaller excess cannot offset a new violation.
    const auto violations = [](const fast::Report& r) { return r.slew_violations + r.capacitance_violations + r.fanout_violations; };
    if (violations(after) > violations(before) || after.electrical_excess > (1 + kExcessBand) * before.electrical_excess + 1e-6) {
      lost = "electrical";
    }
    return lost;
  };

  // A stronger driver may replace a whole virtual stage. Do this after
  // ordinary shrinking so a subsequent area sweep cannot sell the drive
  // strength back without paying for the tree. Replan the input nets too.
  if (!options.local_logic && inputs.virtual_data_limits && stats.searched && !stats.stopped && !out_of_work() && options.max_fanout >= 2
      && session.engine().virtual_buffer_count()) {
    auto& engine = session.engine();
    const auto before_direct = engine.report();
    const auto setup_before = std::pair{engine.wns(), engine.tns()};
    engine.replan_edited_trees(true);
    engine.defer_required(true);
    std::vector<std::pair<uint32_t, uint32_t>> stronger;  // the groups that changed, with the types they had
    std::vector<uint32_t> virtual_outputs;
    for (uint32_t group = 0; group < groups.size(); ++group) {
      const auto old = netlist.type_of(groups[group].front());
      if (!plan.active(group) || dissolved[group] || ladder_of[old] == kNone) {
        continue;
      }
      virtual_outputs.clear();
      const auto& port = cells.cells().type(gate_of[old]).output;
      size_t loads = 0;
      for (const auto c : groups[group]) {
        const auto pin = netlist.pin(c, port);
        const auto net = pin == kNone ? kNone : netlist.net_of(pin);
        if (net == kNone || net >= engine.wire().net_virtual.size()) {
          continue;
        }
        const auto& vt = engine.wire().net_virtual[net];
        loads = std::max(loads, netlist.sinks_of(net).size());
        if (engine.timed_as_tree(net) && !vt.boundary && netlist.sinks_of(net).size() <= vt.fanout) {
          virtual_outputs.push_back(net);
        }
      }
      if (virtual_outputs.empty()) {
        continue;
      }
      if (!admitted()) {
        break;
      }
      const auto cost = engine.virtual_buffer_area();
      const auto count = engine.virtual_buffer_count();
      const auto wns = engine.wns();
      const auto tns = engine.tns();
      for (const auto& size : sizes(group, old)) {
        const auto& gate = cells.gate(size.gate);
        if (size.type == old || (gate.max_fanout && loads > *gate.max_fanout)) {
          continue;
        }
        const auto mark = engine.mark();
        if (!attempt(engine, mark, group, old, size.type)) {
          continue;
        }
        const auto extra = (size.area - types.type(old).area) * groups[group].size();
        if (engine.virtual_buffer_count() < count && engine.virtual_buffer_area() + extra <= cost + 1e-6
            && std::ranges::none_of(virtual_outputs, [&](uint32_t n) { return engine.timed_as_tree(n); }) && engine.preserves_setup(mark, 0)
            && !electrical(engine, group) && engine.wns() >= wns - tie_ps && engine.tns() >= tns - tie_ps) {
          engine.accept_edits();
          stronger.emplace_back(group, old);
          break;
        }
        engine.rollback(mark);
      }
    }
    follow_trees();
    engine.defer_required(false);
    if (!stronger.empty()) {
      evaluate();
      // These edits stand or fall on their own. The sizes from before them have nothing to do with a limit that they break.
      if (session.engine().wns() + loss_ps < setup_before.first || session.engine().tns() + loss_ps < setup_before.second || !harm(before_direct).empty()) {
        for (const auto& [group, type] : stronger) {
          resize(session.engine(), group, type);
        }
        evaluate();
      }
    }
  }
  stats.timing_work = work() - stats.frozen.sample_work;
  stats.tree_work.add(session.engine().tree_work());
  stats.wns_after_ps = session.engine().wns();
  stats.tns_after_ps = session.engine().tns();
  using Reach = Design_size_options::Reach;
  const bool met_periods = stats.wns_after_ps >= 0;
  if ((options.measure_clocks == Reach::always && (!met_periods || !inputs.setup_periods.empty()))
      || (options.measure_clocks == Reach::met && met_periods && !inputs.setup_periods.empty())) {
    stats.clocks = session.clock_reach();
  }
  // Share the final full evaluation with the regular sweeps. It rebuilds
  // the wire loads and checks hold once for all the accepted local edits.
  if (std::min(0.f, stats.wns_after_ps) < std::min(0.f, stats.wns_before_ps) - loss_ps
      || stats.tns_after_ps < tns_floor - std::max(loss_ps, -tns_floor / 1000)) {
    stats.lost = "setup";
  }
  if (before_realization) {
    if (const auto lost = harm(*before_realization); !lost.empty()) {
      stats.lost = lost;
    }
  }
  if (!stats.lost.empty()) {
    if (options.joint_timing && !isolate && !stats.stopped && !out_of_work() && !options.admit && !options.meet_limits && !recovery) {
      for (const auto& edit : rewires) {
        if (edit.levels == kDissolve) {
          const auto id = bound.cell_node[groups[edit.group].front()].get_definition_index();
          bypasses.branches.emplace_back(id.gid, id.value);
        }
      }
    }
    for (uint32_t group = 0; group < groups.size(); ++group) {
      if (!isolate && !bypasses.branches.empty()) {
        const auto cell = groups[group].front(), type = netlist.type_of(cell);
        if (type != original[group] && ladder_of[type] != kNone && ladder_of[type] == ladder_of[original[group]]) {
          const auto id = bound.cell_node[cell].get_definition_index();
          bypasses.drives.emplace(Bypasses::Key{id.gid, id.value}, types.type(type).name);
        }
      }
      for (const auto c : groups[group]) {
        netlist.retype(c, original[group], true);
      }
    }
    for (const auto& [key, type] : register_start) {
      for (const auto c : register_cells.at(key)) {
        netlist.retype(c, type);
      }
    }
    if (plan.reused) {
      plan.discard();
      return std::nullopt;
    }
    stats.reverted = true;
    stats.flipped = 0;
    stats.clocks.clear();
    stats.refused_wns_ps = stats.wns_after_ps;
    stats.refused_tns_ps = stats.tns_after_ps;
    stats.wns_after_ps = stats.wns_before_ps;
    stats.tns_after_ps = stats.tns_before_ps;
    return stats;
  }
  if (initial_window) {
    if (const auto final_window = setup_window()) {
      std::unordered_set<uint32_t> first(initial_window->pins.begin(), initial_window->pins.end());
      for (auto pin : final_window->pins) {
        stats.entered_window += first.erase(pin) == 0;
      }
      stats.left_window = first.size();
    }
  }
  // The timing netlist keeps bypassed tree cells with empty loads. A later
  // target in the same sweep can still edit their inputs. The graph writer
  // deletes them at the last use, so retire the whole definition group for
  // both subsequent rewires and the final drive-strength update.
  std::vector<bool> removed(groups.size());
  {
    for (const auto &edit : rewires) {
      if (removed[edit.group]) {
        continue;
      }
      const auto node = bound.cell_node[groups[edit.group].front()];
      const auto &names =
          cells.cells().type(gate_of[original[edit.group]]).inputs;
      if (edit.levels == kDissolve) { // every load of the buffer onto the
                                      // driver in front of it
        auto buffer = node;
        const auto front =
            buffer
                .get_sink_pin(
                    buffer.get_subnode_io()->get_input_pin_decls().front().name)
                .get_driver_pin();
        std::vector<hhds::Pin_class> loads;
        for (const auto &edge : buffer.out_edges()) {
          loads.push_back(edge.sink);
        }
        for (const auto &load : loads) {
          load.del_sink(load.get_driver_pin());
          front.connect_sink(load);
        }
        removed[edit.group] = true;
        buffer.del_node();
        ++stats.removed;
        ++stats.dissolved;
        continue;
      }
      if (edit.levels == 0) { // the two drivers, each onto the other's pin
        const auto first = node.get_sink_pin(names[edit.i]),
                   second = node.get_sink_pin(names[edit.j]);
        const auto to_first = first.get_driver_pin(),
                   to_second = second.get_driver_pin();
        first.del_sink(to_first);
        second.del_sink(to_second);
        to_first.connect_sink(second);
        to_second.connect_sink(first);
        ++stats.swapped;
        continue;
      }
      // The input leaves its tree cell for the net in front of it; a tree cell
      // left without a load goes.
      const auto sink = node.get_sink_pin(names[edit.i]);
      const auto out = sink.get_driver_pin();
      // A tree cell has one input: the driver in front of it.
      const auto in_front = [](const hhds::Node_class &cell) {
        return cell
            .get_sink_pin(
                cell.get_subnode_io()->get_input_pin_decls().front().name)
            .get_driver_pin();
      };
      std::vector<hhds::Node_class> passed{out.get_master_node()};
      auto front = in_front(passed.back());
      if (edit.levels == 2) {
        passed.push_back(front.get_master_node());
        front = in_front(passed.back());
      }
      sink.del_sink(out);
      front.connect_sink(sink);
      ++stats.hoisted;
      for (auto &cell : passed) {
        bool loaded = false;
        for (const auto &edge : cell.out_edges()) {
          (void)edge;
          loaded = true;
          break;
        }
        if (loaded) {
          break;
        }
        const auto key = cell.get_definition_index();
        if (auto it = index.find(std::pair{key.gid, key.value}); it != index.end() && it->second != kNone) {
          removed[it->second] = true;
        }
        cell.del_node();
        ++stats.removed;
      }
    }
  }
  for (uint32_t group = 0; group < groups.size(); ++group) {
    const auto type = netlist.type_of(groups[group].front());
    if (type == original[group] || removed[group]) {
      continue;
    }
    // A size of the cell, or its input-complemented twin.
    if (ladder_of[type] == ladder_of[original[group]]) {
      ++(types.type(type).area > types.type(original[group]).area
             ? stats.upsized
             : stats.downsized);
    }
    stats.occurrences += groups[group].size();
    const auto decl =
        synth::declare_cell(library, cells.cells().type(gate_of[type]));
    auto node = bound.cell_node[groups[group].front()];
    const auto old = std::string{types.type(original[group]).name};
    node.set_subnode(decl.io);
    // The region writer names a cell `g<index>_<cell>`: keep the name telling
    // the cell. A placement knows its cells by name.
    if (auto name = node.attr(hhds::attrs::name); name.has() && !inputs.wire.places) {
      const std::string_view text = name.get();
      if (!explicit_cell[groups[group].front()] && text.starts_with("g") && text.ends_with("_" + old)) {
        name.set(std::format("{}{}", text.substr(0, text.size() - old.size()),
                             decl.name));
      }
    }
  }
  for (const auto& [key, start] : register_start) {
    const auto c = register_cells.at(key).front();
    const auto type = netlist.type_of(c);
    if (type == start) {
      continue;
    }
    const auto cell = std::ranges::find(*registers_of[type], types.type(type).name, &liberty::Dff_cell::name);
    bound.cell_node[c].set_subnode(liberty::create_dff_io(library, *cell));
    ++stats.registers;
  }
  session.store_trees(*io->get_graph(), binding);
  stats.area_after = area();  // without the cells deleted above, whose nodes are invalid now
  if (!stats.stopped) {
    plan.save(rewires, groups, original, netlist);
  }
  return stats;
}

std::string Design_size_stats::refusal() const {
  return reverted ? std::format(", reverted: {} at WNS {:.3f} ps TNS {:.3f} ps", lost, refused_wns_ps, refused_tns_ps) : "";
}

Design_size_stats size_design(hhds::GraphLibrary &library, std::string_view top,
                              const fast::Report_inputs &inputs,
                              const Match_library &cells,
                              const Design_size_options &options) {
  Bypasses bypasses;
  auto sized = try_sizing(library, top, inputs, cells, options, true, bypasses);
  if (!sized) {
    // Replace stale advice with the result of the full search.
    bypasses = {};
    sized = try_sizing(library, top, inputs, cells, options, false, bypasses);
  }
  // Validate the previously accepted bypasses without unrelated sizing
  // or rewiring. At most one further check excludes branches in the
  // timing window and changes that need their parent's new strength.
  while (sized->reverted && !bypasses.branches.empty() && (!sized->work_limit || sized->timing_work < sized->work_limit)) {
    auto remaining = options;
    remaining.work.per_pin = 0;
    remaining.work.minimum = sized->work_limit ? sized->work_limit - sized->timing_work : 0;
    auto subset = try_sizing(library, top, inputs, cells, remaining, false, bypasses).value();
    sized->trials += subset.trials;
    sized->evaluations += subset.evaluations;
    sized->timing_work += subset.timing_work;
    sized->tree_work.add(subset.tree_work);
    sized->work_limited |= subset.work_limited;
    if (subset.reverted && bypasses.dependent && !bypasses.independent_only) {
      bypasses.drives.clear();
      bypasses.independent_only = true;
      continue;
    }
    if (!subset.reverted && subset.removed) {
      sized->subset_reason = sized->lost;
      sized->reverted = false;
      sized->lost = {};
      sized->upsized = subset.upsized;
      sized->downsized = subset.downsized;
      sized->occurrences = subset.occurrences;
      sized->dissolved = subset.dissolved;
      sized->removed = subset.removed;
      sized->area_after = subset.area_after;
      sized->clocks = std::move(subset.clocks);
      sized->wns_after_ps = subset.wns_after_ps;
      sized->tns_after_ps = subset.tns_after_ps;
    }
    break;
  }
  return *sized;
}

} // namespace livehd::tmap
