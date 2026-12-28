// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placed_sizing.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <string_view>
#include <utility>

#include "core/json_util.hpp"
#include "graph/graph_library_singleton.hpp"
#include "pass/place/resize_engine.hpp"
#include "pass/timing/window.hpp"

namespace livehd {

namespace {
// A later round has to gain this share of the period in the worst slack, or of the total slack, to be followed by another one.
constexpr double kPeriodGain = .002, kTotalGain = .02;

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

// The rule of the other placed resizers, except that a clock with slack to spare may give some of it for area. The sizer keeps
// the timing window (synth.timing.window_percent) out of that.
bool accepts(const placement::Timing_feedback& before, placement::Timing_feedback after) {
  if (before.wns && after.wns && *before.wns >= 0 && *after.wns >= 0) {
    after.wns = std::max(*before.wns, *after.wns);
  }
  return placement::resize_accepts(before, after);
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
    const auto note = [&](double new_wns, double new_tns, bool keep, std::string_view rejected) {
      result.report += std::format(
          R"({}{{"step":"{}","round":{},"reset_loads":{},"reset_cells":{},"registers":{},"upsized":{},"downsized":{},"swapped":{},"hoisted":{},"removed":{},)"
          R"("wns_before_ps":{},"wns_sized_ps":{},"wns_after_ps":{},"tns_before_ps":{},"tns_sized_ps":{},"tns_after_ps":{},)"
          R"("area_before":{},"area_after":{},"accepted":{},"rejected":"{}"}})",
          round ? "," : "[", setup.name, round, apart.size() - earlier.size(), centers.size(), sized.registers, sized.upsized, sized.downsized, sized.swapped,
          sized.hoisted, sized.removed + sized.dissolved, wns * unit, sized.wns_after_ps, new_wns * unit, tns * unit, sized.tns_after_ps, new_tns * unit,
          sized.area_before, sized.area_after, keep, json_util::escape(rejected));
    };
    const auto edits = sized.registers + sized.upsized + sized.downsized + sized.swapped + sized.hoisted + sized.removed + sized.dissolved;
    if (!edits && centers.empty()) {
      if (sized.reverted) {
        note(wns, tns, false, std::format("the sizer gave back its edits: {}", sized.lost));
      }
      undo();
      break;
    }
    const auto directory = std::format("{}/{}_{}", options.output_dir, setup.name, round);
    std::filesystem::create_directories(directory);
    auto trial = placement::place_edited(placed, edit_options, *graph, evaluate, directory, directory + "/frame.def");
    const bool keep = trial.rejected.empty() && accepts(before, trial.timing);
    const double new_wns = trial.timing.wns.value_or(0), new_tns = trial.timing.tns.value_or(0);
    note(new_wns, new_tns, keep, trial.rejected);
    if (!keep) {
      undo();
      break;
    }
    const bool little = new_wns - wns < kPeriodGain * before.clock_period && new_tns - tns < kTotalGain * std::abs(tns);
    result.owners.push_back(std::move(trial.owner));
    placed = std::move(trial.placed);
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

}  // namespace livehd
