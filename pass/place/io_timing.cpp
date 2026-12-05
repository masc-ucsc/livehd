// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "io_timing.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

#include "attrs.hpp"
#include "diag.hpp"
#include "growth_budget.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/synth/region_cache.hpp"
#include "pass/synth/region_qor.hpp"
#include "placement_technology.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "repair_internal.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
std::map<std::string, std::shared_ptr<hhds::Graph>> regions(hhds::Graph& source) {
  std::map<std::string, std::shared_ptr<hhds::Graph>> result;
  for (const auto& graph : source.definitions().graphs()) {
    if (graph->get_input_node().attr(attrs::synth_region).has()) {
      result.emplace(std::string(graph->get_name()), graph);
    }
  }
  return result;
}
std::string stage_name(Placement_stage stage) {
  return stage == Placement_stage::floorplan ? "fp" : stage == Placement_stage::macro ? "macro" : "final";
}
std::string instance(const std::string& pin) {
  const auto colon = pin.rfind(':');
  return colon == std::string::npos ? std::string{} : pin.substr(0, colon);
}
}  // namespace
Io_timing_flow::Io_timing_flow(std::shared_ptr<hhds::Graph> source, const Options& options, std::shared_ptr<synth::Io_store> store,
                               const std::map<std::string, std::string>& mapper_options, Evaluate evaluate, double percent)
    : source_(std::move(source))
    , options_(options)
    , store_(std::move(store))
    , mapper_(synth::make_io_mapper("abc", mapper_options))
    , evaluate_(std::move(evaluate))
    , percent_(percent) {
  if (options_.growth_budget) {
    // Keep the source and technology alive without capturing this flow or the
    // store itself. The query sees already accepted rewrites of other colors.
    store_->admit_physical_rewrite = [source = source_, options = options_](auto& candidate, const auto& masters) {
      return growth_admissible(*source, options, &candidate, masters);
    };
  }
  if (mapper_.attach_store) {
    mapper_.attach_store(store_);
  }
}

std::map<std::string, synth::Io_environment> Io_timing_flow::harvest(const Result& placed, const Timing_feedback& timing) {
  std::map<std::string, synth::Io_environment> result;
  const auto                                   modules = regions(*source_);
  const auto&                                  tech    = options_.technology().lef;
  const auto                                   rc      = technology_wire_rc(tech,
                                                                            options_.liberty,
                                                                            options_.tech_rc_file,
                                                                            options_.resistance_ohm_um,
                                                                            options_.capacitance_ff_um,
                                                                            options_.rc_pessimism,
                                                                            options_.technology().cells.contents);
  const auto                    controls = detail::scan_special_pins(options_.technology().cells, /*protect_reset=*/true);
  // Instance paths are used only for matching the measured physical pins. The
  // persisted key is the stable region module + port bit, never a flat net name.
  occurrence_environments_.clear();
  struct Physical_pin_owner {
    std::string            name;
    synth::Io_environment* occurrence;  // Stable map element throughout harvest.
  };
  std::map<std::pair<std::string, std::string>, std::vector<Physical_pin_owner>> occurrences;
  struct Driver_owner {
    std::string            module;
    synth::Io_environment* occurrence = nullptr;
  };
  std::map<std::string, Driver_owner> owners;
  std::map<std::string, std::string>  masters;
  std::set<std::string_view, std::less<>> placed_names;
  for (auto node : placed.graph->body().nodes()) {
    if (const auto io = node.get_subnode_io()) {
      placed_names.emplace(node.get_name());
      masters.emplace(node.get_name(), io->get_name());
    } else if (graph_util::type_op_of(node) == Ntype_op::Memory) {
      placed_names.emplace(node.get_name());
    }
  }
  auto policy = [&](const hhds::Instance_site& site) {
    return tech.macros.contains(std::string(site.target_io().get_name())) ? hhds::Instance_action::opaque
                                                                        : hhds::Instance_action::descend;
  };
  const auto hierarchy = source_->grouped_hierarchy(hhds::Hierarchy_policy{policy});
  auto* const source_library = source_->get_io()->get_library();
  struct Source_cell {
    hhds::Node_class node;
    std::string      prefix;
    bool             exact;
    bool             ambiguous = false;
  };
  std::map<std::string, Source_cell, std::less<>> sources;
  for (const auto& occurrence : hierarchy.nodes()) {
    const auto node = occurrence.base_node();
    if ((!node.get_subnode_io() && graph_util::type_op_of(node) != Ntype_op::Memory) || node.get_name().empty()) {
      continue;
    }
    auto steps = occurrence.path().steps();
    if (!steps.empty() && steps.back().subnode == node.get_definition_index()) {
      steps = steps.first(steps.size() - 1);  // the leaf instance's name is appended below
    }
    std::string prefix;
    for (const auto& step : steps) {
      prefix += graph_util::physical_instance_prefix(source_library->get_node(step.subnode));
    }
    auto name = prefix + std::string(node.get_name());
    const bool exact = placed_names.contains(name);
    if (!exact) {
      name = graph_util::logical_hier_name(name, true);
      if (!placed_names.contains(name)) {
        continue;
      }
    }
    auto [it, inserted] = sources.try_emplace(std::move(name), node, std::move(prefix), exact);
    if (!inserted && exact && !it->second.exact) {
      it->second = {node, std::move(prefix), true};
    } else if (!inserted && it->second.exact == exact) {
      it->second.ambiguous = true;
    }
  }
  for (const auto& [name, match] : sources) {
    if (match.ambiguous) {
      continue;
    }
    const auto module = std::string(match.node.get_graph()->get_name());
    if (modules.contains(module)) {
      std::string_view path = match.prefix;
      if (path.ends_with('.')) {
        path.remove_suffix(1);
      }
      auto& env = occurrence_environments_[{module, std::string(path)}];
      occurrences[{module, std::string(match.node.get_name())}].push_back({name, &env});
      owners[name] = {module, &env};
    }
  }
  // Resizing preserves identities; new repair buffers carry their region ID.
  std::map<uint32_t, std::string> module_ids;
  for (const auto& [name, graph] : modules) {
    if (const auto id = graph->get_input_node().attr(attrs::synth_region_id); id.has()) {
      module_ids[id.get()] = name;
    }
  }
  for (auto node : placed.graph->body().nodes()) {
    if (const auto id = node.attr(attrs::synth_region_id); id.has() && module_ids.contains(id.get())) {
      auto&       owner  = owners[std::string(node.get_name())];
      const auto& module = module_ids.at(id.get());
      if (owner.module != module) {
        owner = {module, nullptr};  // A region ID alone cannot identify a physical occurrence.
      }
    }
  }
  std::set<std::string> protected_pins, clock_net_pins;
  for (const auto& net : placed.parasitics->nets) {
    bool protected_net = false, clock_net = false;
    for (const auto& node : net.nodes) {
      const auto pin   = timing.find_label(node.pin);
      const auto colon = node.pin.rfind(':');
      if (pin != nullptr && pin->clock) {
        protected_net = true;
        clock_net     = true;
      }
      // A net into the native clock tree is a clock net even where the timer labels the buffer input as data: on
      // Sky130HD NVDLA partition_a a gated clock feeding the tree was taken for data, its region was resynthesized
      // and a clkbuf_1 came to drive 4,353 clock sinks (clock latency median 5.6 ns against 3.3 ns without).
      if (colon != std::string::npos) {
        const std::string instance = node.pin.substr(0, colon);
        const auto        dot      = instance.rfind('.');
        if (std::string_view(instance).substr(dot == std::string::npos ? 0 : dot + 1).starts_with("__pcrs_clk")) {
          protected_net = true;
          clock_net     = true;
        }
      }
      if (colon != std::string::npos) {
        const auto master = masters.find(node.pin.substr(0, colon));
        const auto control = master == masters.end() ? controls.end() : controls.find(master->second);
        if (control != controls.end() && control->second.contains(node.pin.substr(colon + 1))) {
          protected_net = true;
        }

      }
    }
    if (protected_net) {
      for (const auto& node : net.nodes) {
        if (!node.pin.empty()) {
          protected_pins.insert(node.pin);
          if (clock_net) {
            clock_net_pins.insert(node.pin);
          }
        }
      }
    }
  }
  for (const auto& [module, graph] : modules) {
    auto& env           = result[module];
    env.wire            = store_->wire(module);
    const auto bindings = mapper_.bindings(*graph);
    std::set<std::string> clock_outputs, data_outputs;
    for (const auto& binding : bindings) {
      const auto names = occurrences.find({module, binding.instance});
      if (names == occurrences.end()) {
        continue;
      }
      for (const auto& [name, occurrence] : names->second) {
        const auto key = name + ":" + binding.pin;
        const auto pin = timing.find_label(key);
        if (!binding.input) {  // which of the region's outputs are on a clock net
          (clock_net_pins.contains(key) ? clock_outputs : data_outputs).insert(binding.port);
        }
        if (protected_pins.contains(key) || pin == nullptr || pin->clock) {
          continue;
        }
        const auto value = binding.input ? pin->arrival : pin->required;
        if (!value || !std::isfinite(*value)) {
          continue;
        }
        const auto ps     = *value * timing.time_unit_ps;
        auto       record = [&](synth::Io_environment& destination) {
          if (timing.critical_targets) {
            if (!destination.critical_ports) {
              destination.critical_ports.emplace();
            }
            if (pin->criticality > 0.5f) {
              auto& ports = binding.input ? destination.critical_ports->inputs : destination.critical_ports->outputs;
              ports.insert(binding.port);
            }
          }
          auto& times      = binding.input ? destination.inputs : destination.required;
          auto [it, added] = times.try_emplace(binding.port, ps);
          if (!added) {
            it->second = binding.input ? std::max(it->second, ps) : std::min(it->second, ps);
          }
        };
        record(env);
        record(*occurrence);
      }
    }
    // Clock network: every output the region has is on a clock net (a clock gate, a clock buffer or mux). A region
    // with data outputs as well keeps its feedback; the remap protects the clock cells it can see.
    env.drives_clock = !clock_outputs.empty() && std::ranges::none_of(data_outputs, [&](const auto& port) {
      return !clock_outputs.contains(port);
    });
    // Fresh measurements replace the previous stage's connectivity histogram.
    env.wire                   = {};
    env.wire.capacitance_ff_um = (rc.horizontal_c + rc.vertical_c) / 2;
    env.wire.resistance_ohm_um = (rc.horizontal_r + rc.vertical_r) / 2;
  }
  synth::Wire_load global;
  global.capacitance_ff_um = (rc.horizontal_c + rc.vertical_c) / 2;
  global.resistance_ohm_um = (rc.horizontal_r + rc.vertical_r) / 2;
  for (const auto& net : placed.parasitics->nets) {
    if (protected_pins.contains(net.driver)) {
      continue;
    }
    unsigned fanout = 0;
    for (const auto& n : net.nodes) {
      if (!n.pin.empty() && n.pin != net.driver) {
        ++fanout;
      }
    }
    if (!fanout) {
      continue;
    }
    double length = net.wire_length_um;
    if (length <= 0) {
      double xl = INFINITY, yl = INFINITY, xh = -INFINITY, yh = -INFINITY;
      for (const auto& n : net.nodes) {
        if (const auto p = placed.pin_locations.find(n.pin); p != placed.pin_locations.end()) {
          xl = std::min(xl, p->second.first);
          xh = std::max(xh, p->second.first);
          yl = std::min(yl, p->second.second);
          yh = std::max(yh, p->second.second);
        }
      }
      if (std::isfinite(xl)) {
        length = (xh - xl + yh - yl) / tech.dbu;
      }
    }
    if (!std::isfinite(length) || length < 0) {
      continue;
    }
    const auto add_sample = [&](synth::Wire_load& wire) {
      wire.length_um[fanout] += length;
      ++wire.samples[fanout];
    };
    add_sample(global);
    const auto owner = owners.find(instance(net.driver));
    if (owner != owners.end()) {
      add_sample(result[owner->second.module].wire);
      if (owner->second.occurrence) {
        add_sample(owner->second.occurrence->wire);
      }
    }
  }
  const auto average_lengths = [](synth::Wire_load& wire) {
    for (auto& [fanout, length] : wire.length_um) {
      length /= wire.samples.at(fanout);
    }
  };
  average_lengths(global);
  store_->global_wire = global;
  for (auto& [module, env] : result) {
    (void)module;
    average_lengths(env.wire);
    if (env.wire.empty()) {
      env.wire = global;
    }
  }
  for (auto& [key, env] : occurrence_environments_) {
    (void)key;
    average_lengths(env.wire);
    env.wire.capacitance_ff_um = global.capacitance_ff_um;
    env.wire.resistance_ohm_um = global.resistance_ohm_um;
  }
  return result;
}

int Io_timing_flow::target_history(uint32_t region_id) {
  for (const auto& [module, graph] : regions(*source_)) {
    const auto id = graph->get_input_node().attr(attrs::synth_region_id);
    if (!id.has() || id.get() != region_id) {
      continue;
    }
    const auto row = store_->rows.find(module);
    if (row == store_->rows.end() || row->second.netlist != synth::mapped_identity(*graph)) {
      return 0;
    }
    // The first synthesis has a delay hint but no measured boundary times: what it met or missed says nothing about
    // what real arrival and required times can do. Only a body mapped with placement feedback has a history.
    const auto& known = row->second;
    if (known.used.inputs.empty() && known.used.required.empty()) {
      return 0;
    }
    return known.failed_budget_ps > 0 ? 2 : known.requested_period_ps > 0 ? 1 : 0;
  }
  return 0;
}
bool Io_timing_flow::check(const std::string& stage, const std::map<std::string, synth::Io_environment>* measurements,
                           bool automatic) {
  const auto modules = regions(*source_);
  bool       fired = false, accepted = false;
  for (const auto& [module, graph] : modules) {
    const auto identity = synth::mapped_identity(*graph);
    if (measurements) {
      const auto env = measurements->find(module);
      if (env == measurements->end()) {
        continue;
      }
      if (!store_->record(module, identity, stage, env->second)) {
        continue;
      }
    }
    auto row = store_->rows.find(module);
    if (row == store_->rows.end() || row->second.netlist != identity || row->second.stage.empty()) {
      continue;
    }
    auto environment = row->second.placed;
    if (options_.shared_timing_targets) {
      if (!measurements) {
        continue;  // The active policy needs a fresh physical timing snapshot.
      }
      const auto current = measurements->find(module);
      if (current == measurements->end() || !current->second.critical_ports) {
        continue;
      }
      environment.critical_ports = current->second.critical_ports;
    }
    const auto used         = row->second.used;
    if (environment.drives_clock) {
      continue;  // clock network (a discrete clock gate): placement feedback does not remap it
    }
    auto       decision     = mapper_(*graph, environment, used, store_->period_ps, percent_, automatic && !automatic_used_);
    fired                  |= decision.fired;
    accepted               |= decision.accepted;
    if (decision.accepted) {
      store_->used(module, synth::mapped_identity(*graph), environment);
    }
    if (decision.fired && !automatic) {
      // With synth.timing.targets a rerun cannot replay this measurement: its critical ports are not saved.
      diag::warn("synth", "io-resynth-pending", "time")
          .msg("color '{}' would resynthesize after {} (slack {} ps, tightening {} ps); {}",
               module,
               stage,
               decision.slack_before_ps,
               decision.delta_ps,
               options_.shared_timing_targets
                   ? "not applied: synth.timing.targets resynthesizes only at a run's first placement stage"
                   : "rerun lhd synth on the same workdir")
          .emit();
    }
    samples_.push_back({stage, std::move(decision), environment, used, automatic});
  }
  if (fired && automatic) {
    automatic_used_ = true;
  }
  if (accepted) {
    if (mapper_.refine) {
      mapper_.refine(*source_->get_io()->get_library(), std::string(source_->get_name()));
    }
    // Boundary refinement can resize neighbouring colors. Publish those bodies
    // too, retaining every pre-body and recipe gate verbatim.
    for (const auto& [module, graph] : modules) {
      const auto found    = store_->rows.find(module);
      const auto env      = found == store_->rows.end() ? synth::Io_environment{} : found->second.used;
      auto       measured = mapper_(*graph, env, env, store_->period_ps, percent_, false);
      if (found != store_->rows.end()) {
        const auto identity = synth::mapped_identity(*graph);
        if (found->second.netlist != identity) {
          // A neighbour changed during refinement. Its old physical measurement
          // belongs to the previous body; retain what mapping used, then wait
          // for fresh placement before attaching another measured environment.
          store_->refined(module, identity);
        }
      }
      if (store_->cache && measured.checked) {
        synth::Region_qor q;
        q.module   = module;
        q.area     = measured.area;
        q.gates    = measured.gates;
        q.delay    = measured.wire_delay_ps;
        q.delay_ps = true;
        store_->cache->update_mapped(module, *source_->get_io()->get_library(), q, synth::environment_identity(env));
      }
    }
    if (store_->cache) {
      store_->cache->save();
    }
  }
  store_->save();
  std::filesystem::create_directories(options_.output_dir);
  std::ofstream output(options_.output_dir + "/io_resynth.json");
  if (!(output << report() << '\n')) {
    throw std::runtime_error("cannot save IO resynthesis report");
  }
  return accepted;
}
bool Io_timing_flow::before_placement() { return check("before_placement", nullptr, true); }
bool Io_timing_flow::after_stage(Placement_stage stage, const Result& placed, std::optional<Timing_feedback> prior) {
  final_timing_.reset();
  const bool automatic = first_stage_ && !automatic_used_;
  first_stage_         = false;
  std::map<std::string, synth::Io_environment> values;
  if (stage == Placement_stage::macro && !options_.macro_legalize_cells) {
    if (!placed.macro_gp_timing || !placed.macro_gp_timing->parasitics) {
      throw std::runtime_error("macro-only resynthesis requires a selected GP timing measurement");
    }
    // harvest reads graph connectivity/identities, not graph placement. Use
    // both timing and RC from the same pre-snap GP frame, never a mixed frame.
    Result measurement;
    measurement.graph         = placed.graph;
    measurement.parasitics    = placed.macro_gp_timing->parasitics;
    measurement.pin_locations = placed.macro_gp_timing->pin_locations;
    measurement.floorplan     = placed.floorplan;
    measurement.prects        = placed.prects;
    const auto timing = placed.macro_gp_timing->timing.ranking_only ? evaluate_(measurement) : placed.macro_gp_timing->timing;
    values            = harvest(measurement, timing);
  } else {
    auto timing = prior && !prior->ranking_only ? std::move(*prior) : evaluate_(placed);
    // A synthesis-internal color budget must not restart a physical stage
    // whose actual SDC setup objective is already satisfied.
    if (timing.wns && *timing.wns >= 0) {
      ++setup_met_stages_;
      if (stage == Placement_stage::final) {
        final_timing_ = std::move(timing);
      }
      std::filesystem::create_directories(options_.output_dir);
      std::ofstream output(options_.output_dir + "/io_resynth.json");
      if (!(output << report() << '\n')) {
        throw std::runtime_error("cannot save IO resynthesis report");
      }
      return false;
    }
    values = harvest(placed, timing);
    if (stage == Placement_stage::final) {
      final_timing_ = std::move(timing);
    }
  }
  measured_stage_    = stage_name(stage);
  const bool restart = check(stage_name(stage), &values, automatic);
  if (restart) {
    final_timing_.reset();
    ++restarted_;
    restarted_stage_ = stage_name(stage);
  }
  return restart;
}
std::string Io_timing_flow::report() const {
  rapidjson::StringBuffer                    buffer;
  rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartObject();
  w.Key("schema");
  w.Int(1);
  w.Key("percent");
  w.Double(percent_);
  w.Key("setup_met_stages");
  w.Uint(setup_met_stages_);
  w.Key("restarts");
  w.Uint(restarted_);
  w.Key("restarted_stage");
  w.String(restarted_stage_.c_str());
  unsigned checked = 0, fired = 0, accepted = 0, rejected = 0, warnings = 0;
  double   seconds = 0;
  for (const auto& sample : samples_) {
    checked  += sample.decision.checked;
    fired    += sample.decision.fired;
    accepted += sample.decision.accepted;
    rejected += sample.automatic && sample.decision.fired && !sample.decision.accepted;
    warnings += !sample.automatic && sample.decision.fired;
    seconds  += sample.decision.seconds;
  }
  w.Key("checked");
  w.Uint(checked);
  w.Key("fired");
  w.Uint(fired);
  w.Key("accepted");
  w.Uint(accepted);
  w.Key("rejected");
  w.Uint(rejected);
  w.Key("warnings");
  w.Uint(warnings);
  w.Key("seconds");
  w.Double(seconds);
  w.Key("occurrence_timing_stage");
  w.String(measured_stage_.c_str());
  w.Key("occurrence_timing");
  w.StartArray();
  for (const auto& [key, env] : occurrence_environments_) {
    if (env.inputs.empty() && env.required.empty() && env.wire.samples.empty()) {
      continue;
    }
    w.StartObject();
    w.Key("module");
    w.String(key.first.c_str());
    w.Key("instance");
    w.String(key.second.c_str());
    auto pins = [&](const char* label, const auto& times) {
      w.Key(label);
      w.StartObject();
      for (const auto& [port, value] : times) {
        w.Key(port.c_str());
        w.Double(value);
      }
      w.EndObject();
    };
    pins("arrival_ps", env.inputs);
    pins("required_ps", env.required);
    w.Key("driven_wires");
    w.StartArray();
    for (const auto& [fanout, count] : env.wire.samples) {
      w.StartObject();
      w.Key("fanout");
      w.Uint(fanout);
      w.Key("nets");
      w.Uint(count);
      w.Key("mean_length_um");
      w.Double(env.wire.length_um.at(fanout));
      w.EndObject();
    }
    w.EndArray();
    w.EndObject();
  }
  w.EndArray();
  w.Key("colors");
  w.StartArray();
  for (const auto& sample : samples_) {
    const auto& d = sample.decision;
    w.StartObject();
    w.Key("module");
    w.String(d.module.c_str());
    w.Key("stage");
    w.String(sample.stage.c_str());
    w.Key("decision");
    w.String(d.decision.c_str());
    w.Key("checked");
    w.Bool(d.checked);
    w.Key("automatic");
    w.Bool(sample.automatic);
    w.Key("fired");
    w.Bool(d.fired);
    w.Key("accepted");
    w.Bool(d.accepted);
    w.Key("slack_before_ps");
    w.Double(d.slack_before_ps);
    w.Key("slack_after_ps");
    w.Double(d.slack_after_ps);
    w.Key("tightening_ps");
    w.Double(d.delta_ps);
    w.Key("required_period_ps");
    w.Double(d.required_period_ps);
    w.Key("requested_period_ps");
    w.Double(d.requested_period_ps);
    w.Key("input");
    w.String(d.input.c_str());
    w.Key("output");
    w.String(d.output.c_str());
    w.Key("no_wire_delay_ps");
    w.Double(d.no_wire_delay_ps);
    w.Key("wire_delay_ps");
    w.Double(d.wire_delay_ps);
    w.Key("used");
    const auto used = synth::describe_environment(sample.used);
    w.RawValue(used.data(), used.size(), rapidjson::kObjectType);
    w.Key("placed");
    const auto placed = synth::describe_environment(sample.placed);
    w.RawValue(placed.data(), placed.size(), rapidjson::kObjectType);
    w.Key("input_bits");
    w.Uint(sample.placed.inputs.size());
    w.Key("output_bits");
    w.Uint(sample.placed.required.size());
    w.Key("seconds");
    w.Double(d.seconds);
    w.EndObject();
  }
  w.EndArray();
  w.EndObject();
  return buffer.GetString();
}
}  // namespace livehd::placement
