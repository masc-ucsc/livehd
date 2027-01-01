// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placed_sizing.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "core/json_util.hpp"
#include "graph/attrs.hpp"
#include "graph/graph_library_singleton.hpp"
#include "pass/place/pcrs/pcrs.hpp"
#include "pass/place/placement_technology.hpp"
#include "pass/place/resize_engine.hpp"
#include "pass/timing/window.hpp"

namespace livehd {

namespace {
// A later round has to gain this share of the period in the worst slack, or of the total slack, to be followed by another one.
constexpr double kPeriodGain = .002, kTotalGain = .02;
// What new strengths for cells that stay where they are may lose in the worst setup and hold slack, as a share of the period. The delays
// of a placement are not known better than that.
constexpr double kResizeSlip = .002, kResizeHoldSlip = .01;
// How often they are judged. After each refusal the cells that spoiled those pins get their strength back.
constexpr unsigned kResizeTrials = 4;

std::shared_ptr<physical::Places> places_of(const physical::Floorplan& floorplan) {
  auto places = std::make_shared<physical::Places>();
  const double dbu = floorplan.dbu;
  const auto at = [&](double x, double y) { return physical::Place{static_cast<float>(x / dbu), static_cast<float>(y / dbu)}; };
  for (const auto& c : floorplan.components) {
    places->cells.emplace(std::string(c.name), at(c.place.x + .5 * c.place.width, c.place.y + .5 * c.place.height));
  }
  for (const auto& t : floorplan.terminals) {
    places->ports.emplace(t.name, at(t.x, t.y));
  }
  return places;
}

// A change of reset branches can shorten wire without changing a single cell.
// Compare the two estimated trees at the same stage, before virtual realization.
double regroup_saving(const placement::Result& before, const placement::Result& after) {
  if (!before.parasitics || !after.parasitics || before.parasitics->stage != after.parasitics->stage) {
    return 0;
  }
  const auto length = [](const physical::Parasitics& rc) {
    double total = 0;
    for (const auto& net : rc.nets) {
      total += net.wire_length_um;
    }
    return total;
  };
  const double old_wire = length(*before.parasitics), new_wire = length(*after.parasitics);
  return old_wire > 0 && new_wire > 0 ? (old_wire - new_wire) / old_wire : 0;
}

// A clock with slack to spare may give some of it for area. For wire alone
// only tolerate changes within the placement estimate's precision.
bool accepts(const placement::Timing_feedback& before, placement::Timing_feedback after, double saved) {
  if (before.wns && after.wns && *before.wns >= 0 && *after.wns >= 0) {
    if (*after.wns < *before.wns - kResizeSlip * before.clock_period) {
      saved = 0;
    }
    after.wns = std::max(*before.wns, *after.wns);
  }
  return placement::resize_accepts(before, after, saved);
}

// The least setup and hold slack that they may leave.
struct Slack_floor {
  double setup, hold;
};
Slack_floor resize_floor(const placement::Timing_feedback& before) {
  return {std::min(0., before.wns.value_or(0)) - kResizeSlip * before.clock_period,
          std::min(0., before.hold_wns.value_or(0)) - kResizeHoldSlip * before.clock_period};
}

// Why the placement stays as it was. Empty: it takes the new strengths.
std::string_view resize_refusal(const placement::Timing_feedback& before, const placement::Timing_feedback& after) {
  const auto floor = resize_floor(before);
  if (!before.wns || !after.wns || !(*after.wns >= floor.setup)) {
    return "the worst setup slack gets worse";
  }
  if (before.lost_clock(after)) {
    return "a clock endpoint lost its source or edge";
  }
  if (before.hold_wns && (!after.hold_wns || (!(*after.hold_wns >= floor.hold) && !before.trades_hold_for_gain(after)))) {
    return "the worst hold slack gets worse";
  }
  if (after.violations > before.violations) {
    return "more pins exceed an electrical limit";
  }
  return {};
}

// The pins that `after` shows worse than that.
bool spoiled(const placement::Timing_feedback& before, const placement::Timing_feedback& after, const Slack_floor& floor, const Pin_label& label) {
  const auto* now = after.find_label(label);
  if (now == nullptr) {
    return false;
  }
  const auto* was = before.find_label(label);
  return now->violations > (was ? was->violations : 0) || (now->slack && *now->slack < floor.setup) || (now->hold_slack && *now->hold_slack < floor.hold);
}
// At the periods that it sized for.
std::string given_back(const tmap::Design_size_stats& sized) {
  return std::format("the sizer gave back its edits: {}, worst slack {} to {} ps, total {} to {} ps", sized.lost, sized.wns_before_ps, sized.refused_wns_ps,
                     sized.tns_before_ps, sized.refused_tns_ps);
}
}  // namespace

Placed_sizing_result size_placed(placement::Result placed, std::optional<placement::Timing_feedback> timing, const placement::Options& options,
                                 const placement::Evaluate& evaluate, Placed_sizing setup) {
  Placed_sizing_result result;
  const auto earlier_qor = placed.qor;
  auto edit_options = options;
  if (setup.finished && !options.route_handoff) {
    edit_options.wished = false;  // the solve gave the wished positions their sites
  }
  auto& apart = setup.apart;
  for (unsigned round = 0; round < setup.rounds; ++round) {
    if (!timing || timing->ranking_only) {
      timing = evaluate(placed);
    }
    const auto& before = *timing;
    auto places = places_of(placed.floorplan);
    if (setup.virtual_trees) {
      auto parasitics = std::make_shared<physical::Parasitics>(*placed.parasitics);
      setup.virtual_trees(*parasitics);
      setup.timing.placed = std::move(parasitics);
    }
    auto library = std::make_unique<hhds::GraphLibrary>();
    auto graph = copy_with_callees(*library, *placed.graph);

    const auto depth = options.pcrs_depth ? std::optional{*options.pcrs_depth} : std::nullopt;
    const auto window = setup.timing.critical_targets ? setup.timing.critical_targets->window_percent : 0;
    const auto limit = timing::window_limit(before.clock_period, before.wns.value_or(0), window);
    const auto earlier = apart;
    const auto undo = [&] {  // a dropped round leaves the reset branches as they were
      apart = earlier;
      if (depth) {
        *options.pcrs_depth = *depth;
      }
    };
    auto centers = placement::regroup_resets(*graph, placed, options, [&](std::string_view label) {
      if (apart.contains(label)) {
        return true;
      }
      const auto* pin = before.find_label(label);
      if (!pin || !pin->slack || *pin->slack > limit) {
        return false;
      }
      apart.emplace(label);
      return true;
    });
    if (apart.size() == earlier.size() && depth && depth->clustered) {  // the branches it has, with the strengths they got since
      centers.clear();
      graph.reset();
      library = std::make_unique<hhds::GraphLibrary>();
      graph = copy_with_callees(*library, *placed.graph);
    }
    for (const auto& [name, center] : centers) {
      places->cells.insert_or_assign(
          name, physical::Place{static_cast<float>(center.first / placed.floorplan.dbu), static_cast<float>(center.second / placed.floorplan.dbu)});
    }

    setup.timing.wire.places = std::move(places);
    const auto sized = tmap::size_design(*library, graph->get_name(), setup.timing, setup.cells, setup.sizing);
    const double unit = before.time_unit_ps;
    const double wns = before.wns.value_or(0), tns = before.tns.value_or(0);
    const auto note = [&](const placement::Timing_feedback& after, double saved, bool keep, std::string_view rejected) {
      result.report += std::format(
          R"({}{{"step":"{}","round":{},"reset_loads":{},"reset_cells":{},"registers":{},"upsized":{},"downsized":{},"swapped":{},"hoisted":{},"removed":{},)"
          R"("wns_before_ps":{},"wns_sized_ps":{},"wns_after_ps":{},"tns_before_ps":{},"tns_sized_ps":{},"tns_after_ps":{},)"
          R"("violations_before":{},"violations_after":{},"excess_before":{},"excess_after":{},"regroup_wire_saved_fraction":{},)"
          R"("evaluated_area_before":{},"evaluated_area_after":{},)"
          R"("area_before":{},"area_after":{},"accepted":{},"rejected":"{}"}})",
          round ? "," : "[", setup.name, round, apart.size() - earlier.size(), centers.size(), sized.registers, sized.upsized, sized.downsized, sized.swapped,
          sized.hoisted, sized.removed + sized.dissolved, wns * unit, sized.wns_after_ps, after.wns.value_or(0) * unit, tns * unit, sized.tns_after_ps,
          after.tns.value_or(0) * unit, before.violations, after.violations, before.electrical_excess, after.electrical_excess, saved, before.area, after.area,
          sized.area_before, sized.area_after, keep, json_util::escape(rejected));
    };
    const auto edits = sized.registers + sized.upsized + sized.downsized + sized.swapped + sized.hoisted + sized.removed + sized.dissolved;
    if (!edits && centers.empty()) {
      if (sized.reverted) {
        note(before, 0, false, given_back(sized));
      } else if (setup.finished && round == 0) {
        note(before, 0, false, "no change after the final solve");
      }
      undo();
      break;
    }
    const auto directory = std::format("{}/{}_{}", options.output_dir, setup.name, round);
    std::filesystem::create_directories(directory);
    auto trial = placement::place_edited(placed, edit_options, *graph, evaluate, directory, directory + "/frame.def");
    const double saved = !edits && trial.rejected.empty() ? regroup_saving(placed, trial.placed) : 0;
    // Regrouping can retire a generated reset flop. Keep the clock checks
    // on every surviving stage, including one whose clock became untimed.
    auto original_clocks = timing->clocks;
    if (!centers.empty() && trial.rejected.empty() && before.lost_clock(trial.timing)) {
      std::set<Name> retained;
      for (const auto& c : trial.placed.floorplan.components) {
        if (pcrs::is_pcrs_cell(c.name)) {
          retained.insert(c.name);
        }
      }
      auto surviving = std::make_shared<placement::Timing_feedback::Clock_bindings>(*original_clocks);
      std::erase_if(*surviving, [&](const auto& binding) {
        auto cell = binding.pin.instance();
        return pcrs::is_pcrs_cell(cell) && !retained.contains(cell);
      });
      timing->clocks = std::move(surviving);
    }
    const bool keep = trial.rejected.empty() && accepts(before, trial.timing, saved);
    const double new_wns = trial.timing.wns.value_or(0), new_tns = trial.timing.tns.value_or(0);
    if (!keep && trial.rejected.empty()) {
      const auto* lost = before.lost_clock(trial.timing);
      trial.rejected = lost ? std::format("lost clock {} at {} ({} to {} timed pins)", lost->source, lost->pin, before.clocks->size(),
                                          trial.timing.clocks ? trial.timing.clocks->size() : 0)
                            : "no gain within timing and electrical limits";
    }
    timing->clocks = std::move(original_clocks);
    note(trial.timing, saved, keep, trial.rejected);
    if (!keep) {
      undo();
      break;
    }
    const bool little = new_wns - wns < kPeriodGain * before.clock_period && new_tns - tns < kTotalGain * std::abs(tns);
    placed = std::move(trial.placed);
    result.owners.clear();
    result.owners.push_back(std::move(trial.owner));
    timing = std::move(trial.timing);
    if (little) {
      break;
    }
  }
  if (!result.report.empty()) {
    result.report += "]";
  }
  if (!result.owners.empty()) {
    placement::publish_edited(placed, earlier_qor, options);
  }
  result.placed = std::move(placed);
  result.timing = std::move(timing);
  result.apart = std::move(apart);
  return result;
}

// Sizes a copy of the netlist where its cells are, and judges it with the wires it has there. `aim` completes the setup for that copy, and
// `idle` says why nothing changed.
static Placed_resize resize_in_place(const placement::Result& placed, const placement::Timing_feedback& before, const placement::Options& options,
                                     const placement::Evaluate& evaluate, Placed_sizing setup, const std::function<void(hhds::Graph&, Placed_sizing&)>& aim,
                                     std::string_view idle) {
  Placed_resize result{.trial = {}, .timing = before, .report = {}};
  auto library = std::make_shared<hhds::GraphLibrary>();
  auto graph = copy_with_callees(*library, *placed.graph);
  graph->get_input_node().attr(attrs::placement_rc).del();  // the wires of the original, which an accepted trial does not have
  auto& timing = setup.timing;
  timing.wire.places = places_of(placed.floorplan);
  if (setup.virtual_trees) {
    auto parasitics = std::make_shared<physical::Parasitics>(*placed.parasitics);
    setup.virtual_trees(*parasitics);
    timing.placed = std::move(parasitics);
  } else {
    timing.placed = placed.parasitics;
  }
  setup.sizing.max_fanout = 0;  // no input changes its net
  // A cell that the placement holds in place keeps its master, and the others keep to their kind of row.
  timing::fast::Design_part held;
  auto& held_cells = held.cells[std::string(graph->get_name())];
  for (const auto& c : placed.floorplan.components) {
    if (c.place.status != Ann_place::Status::PLACED) {
      held_cells.insert(c.name.str());
    }
  }
  setup.sizing.settled = &held;
  setup.sizing.row = [&macros = options.technology().lef.macros](std::string_view master) {
    const auto at = macros.find(std::string(master));
    return at == macros.end() ? std::string{} : std::format("{}:{}", at->second.site, at->second.height);
  };
  aim(*graph, setup);
  const auto sized = tmap::size_design(*library, graph->get_name(), timing, setup.cells, setup.sizing);

  const auto shown = [&](const std::optional<double>& slack) { return slack ? std::format("{}", *slack * before.time_unit_ps) : "null"; };
  size_t returned = 0;
  unsigned trials = 0;
  const auto note = [&](const placement::Timing_feedback& after, std::string_view rejected) {
    result.report = std::format(
        R"([{{"step":"{}","registers":{},"upsized":{},"downsized":{},"returned":{},"trials":{},"wns_before_ps":{},"wns_after_ps":{},"tns_before_ps":{},)"
        R"("tns_after_ps":{},"hold_wns_before_ps":{},"hold_wns_after_ps":{},"violations_before":{},"violations_after":{},"electrical_excess_before":{},)"
        R"("electrical_excess_after":{},"area_before":{},"area_after":{},"accepted":{},"rejected":"{}"}}])",
        setup.name, sized.registers, sized.upsized, sized.downsized, returned, trials, shown(before.wns), shown(after.wns), shown(before.tns), shown(after.tns),
        shown(before.hold_wns), shown(after.hold_wns), before.violations, after.violations, before.electrical_excess, after.electrical_excess, before.area,
        after.area, rejected.empty(), json_util::escape(rejected));
  };
  if (!sized.registers && !sized.upsized && !sized.downsized) {
    note(before, sized.reverted ? given_back(sized) : idle);
    return result;
  }
  returned = placement::return_misplaced_masters(placed, *graph, options);
  bool confined = !setup.check_route && !setup.before_clock;  // no cell gets wider than the free sites around it allow
  const auto fund_and_fit = [&] {
    for (size_t back = 1; back != 0; returned += back) {  // what goes back for one reason can be one too many for the other
      back = placement::return_unfunded_masters(placed, *graph, options);
      if (confined) {
        back += placement::return_crowded_masters(placed, *graph, options);
      }
    }
  };
  fund_and_fit();
  // One pin can spoil what all of the cells gain together.
  placement::Timing_feedback after = before;
  std::string_view refusal = "every cell got its strength back";
  for (auto resized = placement::resized_cells(placed, *graph, options); resized.cells; resized = placement::resized_cells(placed, *graph, options)) {
    const auto earlier = std::exchange(result.trial, placement::with_masters(placed, library, graph, options));  // the timer still refers to it
    after = evaluate(*result.trial);
    refusal = resize_refusal(before, after);
    if (refusal.empty() && (setup.before_clock || (resized.wider && setup.check_route))) {
      const auto route = [&]() -> placement::Route_verdict {
        if (setup.before_clock) {
          result.trial->buffer_plan = placement::resize_guides(placed, *result.trial, options, after);
          return {result.trial->buffer_plan != nullptr, false};
        }
        return setup.check_route(*result.trial);
      }();
      if (!route.passes) {
        refusal = "the global route fails";
        if (!std::exchange(confined, true)) {
          fund_and_fit();
          continue;
        }
      } else if (route.moved) {
        after = evaluate(*result.trial);
        refusal = resize_refusal(before, after);
      }
    }
    if (++trials == kResizeTrials || refusal.empty()) {
      break;
    }
    const auto floor = resize_floor(before);
    // The last one leaves nothing in front of these pins that could spoil them again.
    const auto back
        = placement::return_masters(placed, *graph, [&](const Pin_label& pin) { return spoiled(before, after, floor, pin); }, trials + 1 == kResizeTrials);
    if (!back) {
      break;
    }
    returned += back;
    refusal = "every cell got its strength back";
    fund_and_fit();
  }
  note(after, refusal);
  result.accepted = refusal.empty();
  if (result.accepted) {
    result.timing = std::move(after);
  }
  return result;
}

bool overloaded_register(const placement::Result& placed, const placement::Timing_feedback& fb, const Placed_sizing& setup,
                         const timing::fast::Cell_types& types) {
  // The normal timer reports absolute violations. Include the requested
  // margin here, before PCRS can fix a pin with too little drive reserve.
  struct Limits {
    Name pin;
    double load_ff, slew_ps;
  };
  const auto usable = 1 - setup.timing.limit_margin;
  std::unordered_map<Name, Limits> outputs;
  for (const auto& ladder : setup.sizing.register_ladders) {
    for (const auto& reg : ladder) {
      const auto type = types.find(reg.name);
      if (type == timing::fast::no_index || !std::ranges::any_of(ladder, [&](const auto& other) { return other.area > reg.area; })) {
        continue;
      }
      const auto q = types.find_pin(type, reg.q_pin);
      if (q != timing::fast::no_index) {
        outputs.emplace(reg.name, Limits{reg.q_pin, usable * types.max_capacitance(type, q, 0), usable * types.max_transition(type, q, 0)});
      }
    }
  }
  for (const auto& c : placed.floorplan.components) {
    if (auto it = outputs.find(c.macro); it != outputs.end() && c.place.status == Ann_place::Status::PLACED) {
      const auto& limits = it->second;
      if (auto p = fb.find_label(Pin_label(c.name, limits.pin)); p
                                                                 && (p->violations || (limits.load_ff > 0 && p->load_ff > limits.load_ff)
                                                                     || (limits.slew_ps > 0 && p->slew.value_or(0) * fb.time_unit_ps > limits.slew_ps))) {
        return true;
      }
    }
  }
  return false;
}

Placed_resize meet_placed_limits(const placement::Result& placed, const placement::Timing_feedback& before, const placement::Options& options,
                                 const placement::Evaluate& evaluate, Placed_sizing setup) {
  const auto aim = [](hhds::Graph&, Placed_sizing& limits) {
    limits.sizing.delay_sweeps = limits.sizing.area_sweeps = 0;
    limits.sizing.meet_limits = true;
  };
  return resize_in_place(placed, before, options, evaluate, std::move(setup), aim, "no driver gets closer to its limits");
}

Placed_resize recover_placed_area(const placement::Result& placed, const placement::Timing_feedback& before, const placement::Options& options,
                                  const placement::Evaluate& evaluate, Placed_sizing setup, double margin_percent, bool at_target) {
  const auto aim = [&](hhds::Graph& graph, Placed_sizing& recovery) {
    auto& timing = recovery.timing;
    if (timing.critical_targets) {
      timing.critical_targets->window_percent = margin_percent;
    }
    recovery.sizing.recover_area();
    recovery.sizing.register_ladders = {};
    timing.setup_periods.clear();
    if (at_target) {
      // The route can change which paths are limiting. Keep the original
      // setup checks and skip the separate solve for achievable periods.
      return;
    }
    // A path that fails is seen from the period its clock reaches: the one that the worst full cycle needs. What has less than a cycle
    // may still fail there, and does not get worse. The paths of the ports have a period of their own, since how far they miss often
    // says more about the constraints of the ports than about the design.
    {
      timing::fast::Synth_timing session(graph, timing);
      const auto& engine = session.engine();
      const auto& clocks = engine.constraints().clocks;
      const auto& falling = engine.constraints().falling_clocks;
      std::vector<timing::fast::Engine::Path_periods> reached;
      (void)engine.needed_periods(&reached, true);
      for (size_t c = 0; c < clocks.size(); ++c) {
        if (std::ranges::contains(falling, c)) {
          continue;  // the same clock, seen from its other edge
        }
        auto registers = std::max(clocks[c].period_ps, reached[c].registers), ports = std::max(clocks[c].period_ps, reached[c].ports);
        if (c < falling.size()) {
          registers = std::max(registers, reached[falling[c]].registers);
          ports = std::max(ports, reached[falling[c]].ports);
        }
        timing.setup_periods[clocks[c].name] = registers;
        timing.setup_periods[timing::fast::port_period_key(clocks[c].name, clocks)] = ports;
      }
    }
  };
  return resize_in_place(placed, before, options, evaluate, std::move(setup), aim, "no cell has slack to spare");
}

}  // namespace livehd
