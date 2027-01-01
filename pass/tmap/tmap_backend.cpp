// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tmap_backend.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <tuple>

#include "bus_name.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "region_blast.hpp"
#include "synth/bsyn/backseed.hpp"
#include "synth/xag/and_rewrite.hpp"
#include "synth/xag/region_import.hpp"

namespace livehd::tmap {

std::string Tmap_backend::recipe(const Backend_options& options) {
  auto recipe = std::format("tmap.native-v3|cuts={}|flow={}|exact={}|max_fanout={}{}|size={}", options.cut_limit, options.flow_rounds, options.exact_rounds,
                            options.max_fanout, options.post_fanout != 0 ? (options.post_cap_only ? "/post-cap" : "/post") : "", options.sizing ? 1 : 0);
  if (options.adaptive_cuts) {
    recipe += "|adaptive=1";
  }
  if (options.timing_window_percent) {
    recipe += std::format("|cover_window={}", *options.timing_window_percent);
  }
  if (options.depth_max || options.depth_protect) {
    recipe += std::format("|protect=1|depth={}", options.depth_max);
  }
  if (options.wire_cost) {
    recipe += std::format("|wire_cost={}", options.wire_cost);
  }
  if (options.color_wire > 0) {
    recipe += std::format("|color_wire={}", options.color_wire);
  }
  if (options.peephole) {
    recipe += "|peephole=1";
  }
  return recipe;
}

synth::Region_backend::Start Tmap_backend::start(const synth::Region_ctx&) {
  if (library_) {
    return Start::resumed;
  }
  std::string why;
  library_ = shared_match_library(base_.library, why, true, base_.lef_clock_buffers);
  if (!library_) {
    livehd::diag::err("pass.tmap", "library", "unsupported")
        .msg("the native mapper cannot use Liberty '{}': {}", base_.library, why)
        .hint("it needs an inverter and a two-input AND, NAND, OR or NOR cell with a function it can read")
        .emit();
    return Start::failed;
  }
  if (base_.physical && base_.timing_window_percent) {
    for (const auto& entry : base_.physical->regions) {
      measured_occurrences_ += entry.second.occurrences;
    }
  }
  cells_ = library_->cells();
  if (base_.post_fanout >= 2 && library_->timed()) {
    // The library reference load is four typical inverter inputs.
    const float load = library_->reference_load_ff() * 0.25F * static_cast<float>(base_.post_fanout);
    const float edge = library_->unloaded_slew_ps();  // the model of the trees charges the edge of a loaded driver itself
    cells_.characterize_trees(
        // The cell list ends with the types that are no gate of the mapper (a constant, a register): no drive.
        [&](uint32_t id, float at) {
          if (id >= library_->size()) {
            return std::numeric_limits<float>::infinity();
          }
          const auto& gate = library_->gate(id);
          return gate.pins == 0 || gate.arcs[0].delay.empty() ? std::numeric_limits<float>::infinity() : gate.loaded_delay(0, edge, at);
        },
        [&](uint32_t id) {
          float cap = 0;
          if (id < library_->size()) {
            const auto& gate = library_->gate(id);
            for (unsigned pin = 0; pin < gate.pins; ++pin) {
              cap = std::max(cap, gate.cap[pin]);
            }
          }
          return cap;
        },
        load);
  }
  return Start::started;
}

std::shared_ptr<void> Tmap_backend::region_scope() {
  return std::make_shared<int>(0);  // nothing is entered for a region
}

synth::Region_plan Tmap_backend::plan(const synth::Region_ctx& ctx) {
  synth::Region_plan plan;
  plan.resolved_flow = "tmap.native";
  plan.custom_flow = false;
  plan.preserves_latches = true;  // the cover is combinational: every latch stays as crossed
  plan.recipe = recipe(base_);
  if (base_.feedback) {
    plan.recipe += std::format("|guard={}|growth={}", base_.feedback->guard, base_.feedback->growth);
    if (const auto it = base_.feedback->regions.find(ctx.rb.module_name); it != base_.feedback->regions.end()) {
      const auto& region = it->second;
      plan.recipe += std::format("|critical={}|launch={}", region.critical, region.launch);
      for (const auto& [count, rc] : region.wire_by_fanout) {
        plan.recipe += std::format("|wire{}={},{}", count, rc.first, rc.second);
      }
      for (const auto& [name, port] : region.ports) {
        plan.recipe += std::format("|{}:{}={},{},{},{},{},{}", name.size(), name, port.arrival, port.slew, port.load, port.required, port.before, port.after);
      }
    }
  }
  if ((ctx.flow && !ctx.flow->empty()) || (ctx.pre && !ctx.pre->empty())) {
    // The same source is meant to build under both mappers.
    diag::warn("pass.tmap", "synth-abc-ignored", "unsupported")
        .msg("region '{}': synth.abc / synth.abc_pre only apply to the abc mapper; ignored", ctx.rb.module_name)
        .emit();
  }
  if (ctx.options.region_fanout.requested) {
    plan.recipe += std::format("|cap={}", ctx.options.region_fanout.limit(base_.max_fanout));
  }
  plan.recipe += ctx.budget > 0.0F ? std::format("|budget={}", ctx.budget) : std::string{"|budget=none"};
  plan.recipe += ctx.options.map_register ? "|register=cell" : "|register=native";
  return plan;
}

const synth::Cell_library& Tmap_backend::cells() const { return cells_; }

void Tmap_backend::boundary_times(synth::Tree_context& trees) const {
  trees.arrival = arrival_;
  trees.required = required_;
}

float Tmap_backend::register_slope(const liberty::Dff_cell& cell) const {
  const auto* models = library_->timing();
  const auto model = models ? models->cells.find(cell.name) : std::map<std::string, liberty::timing::Cell>::const_iterator{};
  if (!models || model == models->cells.end()) {
    return 0;
  }
  const auto pin = model->second.pins.find(cell.q_pin);
  const double load = cells_.tree_stage_load_ff();
  if (pin == model->second.pins.end() || !(load > 0)) {
    return 0;
  }
  double unloaded = 0, loaded = 0;
  for (const auto& arc : pin->second.arcs) {
    for (const auto& table : arc.delay) {
      if (arc.related_pin == cell.clk_pin && table) {
        unloaded = std::max(unloaded, table->lookup({.input_slew_ps = library_->reference_slew_ps()}));
        loaded = std::max(loaded, table->lookup({.input_slew_ps = library_->reference_slew_ps(), .output_load_ff = load}));
      }
    }
  }
  return static_cast<float>(std::max(0., loaded - unloaded) / load);
}

uint64_t Tmap_backend::projected_memory(uint64_t aig_nodes) const {
  // Per subject node: its cuts (13 of 40 bytes) and the per-phase tables. The library is shared by every lane.
  return (uint64_t{32} << 20U) + aig_nodes * 1024;
}

namespace {
// Backward search needs the cuts before the rewrite, except for the compact area trial.
// Keep the requested setting in the cache recipe even when the first form cannot use it.
bool use_peephole(const Backend_options& base, const synth::Region_ctx& ctx) {
  return base.peephole && (base.backsynth_seed == "off" || base.backsynth_seed == "native" || (ctx.options.form & synth::Region_form::compact) != 0);
}

std::string port_bit(const partition::Region_body::Port& port, int bit) {
  return port.bits <= 1 ? std::string(port.name) : std::format("{}[{}]", port.name, bit);
}

std::string memory_bit(const synth::Bbox& box, int port, int bit, bool input) {
  return box.op == Ntype_op::Memory ? std::format("{}[{}]", synth::memory_port(box.node, static_cast<uint32_t>(port), input), bit) : std::string{};
}

// The cell of a register bit, as the region writer names it.
std::string register_bit(const std::string& name, int bits, int64_t first, int bit) {
  return "=" + (bits == 1 && first == 0 ? name : livehd::bus_name::bit(name, livehd::bus_name::declared_index(first, bit)));
}

// The outputs of the subject as Cone_choice names them: the bits of the region outputs, what the pins of its memories and
// latches read, then its registers. Several pins can read one output.
template <typename Visit>
void each_output(const synth::Region_ctx& ctx, const synth::Region_blast& blast, const Subject& subject, const Visit& visit) {
  std::vector<std::string> names(1);
  for (size_t i = 0; i < blast.po_order.size(); ++i) {
    const auto [p, bit] = blast.po_order[i];
    names.front() = port_bit(ctx.rb.outputs.at(p), bit);
    visit(i, names);
  }
  for (size_t i = 0; i < blast.bbox_po.size(); ++i) {
    names.clear();
    for (const auto& [box, input, bit] : blast.bbox_po[i]) {
      const auto& b = blast.bboxes.at(box);
      names.push_back(b.latch.map ? register_bit(b.latch.name, b.latch.bits, 0, bit) : memory_bit(b, b.ins.at(input).port_id, bit, true));
    }
    visit(blast.po_order.size() + i, names);
  }
  names.resize(1);
  size_t bits = 0;
  for (const auto& flop : blast.flops) {
    bits += static_cast<size_t>(flop.bits);
  }
  if (bits != subject.latches) {
    return;
  }
  auto at = subject.outputs.size() - subject.latches;
  for (const auto& flop : blast.flops) {
    const auto first = flop.node.attr(attrs::packed_lsb).get_or(0);
    for (int b = 0; b < flop.bits; ++b) {
      names.front() = register_bit(flop.root, flop.bits, first, b);
      visit(at++, names);
    }
  }
}
}  // namespace

Map_result Tmap_backend::map_subject(const synth::Region_ctx& ctx, const synth::Region_blast& blast, const Subject& subject, std::span<const uint32_t> late,
                                     std::string& structure, bool own_miss) {
  const auto& net = blast.lnet;
  Map_options options;
  options.own_miss = own_miss;
  options.cut_limit = base_.cut_limit;
  options.flow_rounds = base_.flow_rounds;
  options.exact_rounds = base_.exact_rounds;
  options.max_fanout = base_.post_fanout != 0 ? 0 : ctx.options.region_fanout.limit(base_.max_fanout);  // synthesis builds the trees after mapping
  options.size = base_.sizing;
  options.post_fanout = ctx.options.post_fanout;
  options.virtual_data = ctx.options.virtual_data;
  options.crossing_inputs = ctx.crossing_inputs;
  options.depth_max = base_.depth_max;
  options.depth_protect = base_.depth_protect;
  options.adaptive_cuts = base_.adaptive_cuts;
  options.wire_cost = base_.wire_cost;
  options.color_wire = base_.color_wire;
  options.peephole = use_peephole(base_, ctx);
  options.admit = [&] { return !ctx.admission || ctx.admission("native-map"); };
  // A delay target means picoseconds: an untimed library maps for depth and then for area.
  if (library_->timed()) {
    if (const auto* boundary = ctx.physical_boundary;
        boundary != nullptr && boundary->inputs.size() == net.inputs().size() && boundary->outputs.size() == net.outputs().size()) {
      options.arrival.assign(subject.sources.size(), 0.0);
      options.input_slew_ps.assign(subject.sources.size(), library_->reference_slew_ps());
      options.required.assign(subject.outputs.size(), boundary->budget_ps);
      for (size_t i = 0; i < boundary->inputs.size(); ++i) {
        options.arrival[i] = boundary->inputs[i].arrival_ps;
        options.input_slew_ps[i] = boundary->inputs[i].slew_ps;
      }
      for (size_t i = 0; i < boundary->outputs.size(); ++i) {
        options.required[i] = boundary->outputs[i].required_ps;
        options.output_load_ff.push_back(boundary->outputs[i].load_ff);
      }
    } else if (ctx.budget > 0.0F) {
      options.target = ctx.budget;
    }
  }
  if ((ctx.options.late_target > 0 || !late.empty()) && library_->timed() && options.arrival.empty()) {
    options.arrival.assign(subject.sources.size(), 0.0);
    const double unit = library_->reference_delay_ps();
    for (size_t i = 0; i < late.size(); ++i) {
      options.arrival[i] = unit * late[i];
    }
    if (ctx.options.late_target > 0) {
      options.target = ctx.options.late_target;
      const bool registers = subject.latches != 0 && ctx.margin_ps > 0;
      if (registers || !ctx.options.due_outputs.empty()) {
        options.required.assign(subject.outputs.size(), options.target);
        // These times count from the clock edge, so the registers of the region take their share of the period.
        if (registers) {
          std::fill(options.arrival.end() - subject.latches, options.arrival.end(), ctx.launch_ps);
          std::fill(options.required.end() - subject.latches, options.required.end(), std::max(unit, options.target - (ctx.margin_ps - ctx.launch_ps)));
        }
        each_output(ctx, blast, subject, [&](size_t i, std::span<const std::string> names) {
          std::optional<int32_t> due;
          for (const auto& name : names) {
            if (const auto found = ctx.options.due_outputs.find(name); found != ctx.options.due_outputs.end()) {
              due = std::min(due.value_or(found->second), found->second);
            }
          }
          if (due) {
            options.required.at(i) = std::max(unit, unit * *due);
          }
        });
      }
    }
  }
  if (ctx.options.limits.size() == subject.outputs.size()) {
    options.required.clear();
    for (const auto& [planned, loaded] : ctx.options.limits) {
      options.planned.push_back(planned);
      options.required.push_back(loaded);
    }
  }
  // What a placement measured on this region (the workdir physical record). In the structure it measured, every root
  // drives the wire the placement gave it. In another structure of the region no literal names the same node: every
  // cell drives the mean wire of the region, so two structures of one region are compared under the same wire.
  structure = std::format("{:016x}", digest(subject));
  if (base_.physical && library_->timed()) {
    if (const auto measured = base_.physical->regions.find(ctx.rb.module_name); measured != base_.physical->regions.end()) {
      size_t timed_inputs = 0, timed_outputs = 0;
      options.cover_wires = base_.timing_window_percent.has_value();
      options.wire_default_ff = measured->second.wire_ff;
      // Port times are relative to a launch edge. Only combine comparable single-period evidence.
      if (options.cover_wires && !ctx.physical_boundary && base_.physical->relations.size() == 1 && ctx.budget > 0) {
        const float period = base_.physical->relations.front().period_ps;
        const auto port = [&](const auto& decl, int bit) -> const synth::Physical_record::Port* {
          const auto name = decl.bits <= 1 ? std::string(decl.name) : std::format("{}[{}]", decl.name, bit);
          const auto found = measured->second.ports.find(name);
          return found != measured->second.ports.end() && found->second.period_ps == period && std::isfinite(found->second.slack_ps) ? &found->second : nullptr;
        };
        for (size_t i = 0; i < blast.all_pi_order.size(); ++i) {
          const auto [kind, index] = blast.all_pi_order[i];
          if (kind != synth::Pi_kind::region_input) {
            continue;
          }
          const auto [p, b] = blast.pi_order.at(index);
          if (const auto* measured_port = port(ctx.rb.inputs.at(p), b)) {
            if (options.arrival.empty()) {
              options.arrival.assign(subject.sources.size(), 0.);
            }
            ++timed_inputs;
            options.arrival.at(i) = measured_port->time_ps;
          }
        }
        for (size_t i = 0; i < blast.po_order.size(); ++i) {
          const auto [p, b] = blast.po_order[i];
          if (const auto* measured_port = port(ctx.rb.outputs.at(p), b)) {
            if (options.required.empty()) {
              options.required.assign(subject.outputs.size(), ctx.budget);
            }
            // Recover the measured arrival. Each region may spend or recover only its share of path slack.
            ++timed_outputs;
            options.required.at(i) = measured_port->time_ps - measured_port->slack_ps + measured_port->slack_ps / std::max<uint64_t>(1, measured_occurrences_);
          }
        }
      }
      if (measured->second.structure == structure && !measured->second.roots.empty()) {
        options.wire_ff.assign(2 * subject.nodes.size(), 0.0F);
        if (options.cover_wires) {
          options.wire_delay_ps.resize(2 * subject.nodes.size());
        }
        for (const auto& root : measured->second.roots) {
          if (root.literal < options.wire_ff.size()) {
            options.wire_ff[root.literal] = root.wire_ff;
            if (options.cover_wires) {
              options.wire_delay_ps[root.literal] = root.wire_delay_ps;
            }
            if (base_.timing_window_percent && root.slack_ps < 0 && base_.physical->score(root, *base_.timing_window_percent) >= 0) {
              options.critical_roots.push_back(root.literal);
            }
          }
        }
      }
      if (options.cover_wires) {
        livehd::diag::info("pass.tmap", "cover-feedback", "time")
            .msg("region {} used {} critical roots, {} input arrivals, {} output budgets and {} measured occurrences", ctx.rb.module_name,
                 options.critical_roots.size(), timed_inputs, timed_outputs, measured_occurrences_)
            .emit();
      }
    }
  }
  if (const auto* boundary = ctx.physical_boundary; boundary && boundary->protect && library_->timed()) {
    options.guard = boundary->guard;
    options.growth = boundary->growth;
    const auto& wire = boundary->wire;
    for (const auto& [count, length] : wire.length_um) {
      if (count && length > 0 && wire.capacitance_ff_um > 0 && wire.resistance_ohm_um >= 0) {
        options.wire_by_fanout[count] = {length * wire.capacitance_ff_um, length * wire.resistance_ohm_um};
      }
    }
    options.cover_wires |= !options.wire_by_fanout.empty();
  }
  std::optional<Map_options> control;
  if (base_.feedback) {
    options.guard = base_.feedback->guard;
    options.growth = base_.feedback->growth;
    const auto it = base_.feedback->regions.find(ctx.rb.module_name);
    if (it != base_.feedback->regions.end() && !it->second.critical) {
      options.depth_max = 0;
      options.depth_protect = options.adaptive_cuts = false;
    } else {
      control = options;
      control->depth_max = 0;
      control->depth_protect = control->adaptive_cuts = false;
      options.control = &*control;
    }
    if (options.control && ctx.rb.reuse_eligible && it != base_.feedback->regions.end()) {
      const auto& profile = it->second;
      const auto lookup = [&](const auto& decl, int bit) -> const synth::Depth_feedback::Port* {
        const auto key = decl.bits <= 1 ? std::string(decl.name) : std::format("{}[{}]", decl.name, bit);
        const auto found = profile.ports.find(key);
        return found == profile.ports.end() ? nullptr : &found->second;
      };
      options.input_depth.resize(subject.sources.size());
      options.downstream_depth.resize(subject.outputs.size());
      const bool timing = library_->timed() && !options.cover_wires;
      if (timing && !profile.wire_by_fanout.empty()) {
        options.wire_by_fanout = profile.wire_by_fanout;
        options.cover_wires = true;
      }
      livehd::diag::info("pass.tmap", "depth-feedback", "time")
          .msg("region {} measured ports {} launch {:.2f} ps", ctx.rb.module_name, profile.ports.size(), profile.launch)
          .emit();
      if (timing) {
        options.arrival.resize(subject.sources.size());
        options.input_slew_ps.resize(subject.sources.size(), library_->reference_slew_ps());
        for (size_t i = subject.sources.size() - subject.latches; i < subject.sources.size(); ++i) {
          options.arrival[i] = profile.launch;
        }
      }
      for (size_t i = 0; i < blast.all_pi_order.size(); ++i) {
        const auto [kind, index] = blast.all_pi_order[i];
        if (kind != synth::Pi_kind::region_input) {
          continue;
        }
        const auto [p, bit] = blast.pi_order.at(index);
        if (const auto* port = lookup(ctx.rb.inputs.at(p), bit)) {
          options.input_depth.at(i) = port->before;
          if (timing) {
            options.arrival.at(i) = port->arrival;
            if (port->slew > 0) {
              options.input_slew_ps.at(i) = port->slew;
            }
          }
        }
      }
      for (size_t i = 0; i < blast.po_order.size(); ++i) {
        const auto [p, bit] = blast.po_order[i];
        if (const auto* port = lookup(ctx.rb.outputs.at(p), bit)) {
          options.downstream_depth.at(i) = port->after;
          if (timing && std::isfinite(port->required) && ctx.budget > 0) {
            options.required.resize(subject.outputs.size(), ctx.budget);
            options.required.at(i) = port->required;
            options.output_load_ff.resize(subject.outputs.size(), library_->reference_load_ff());
            if (port->load > 0) {
              options.output_load_ff.at(i) = port->load;
            }
          }
        }
      }
    }
  }
  arrival_.clear();
  required_.clear();
  if (library_->timed() && !options.arrival.empty() && (!options.required.empty() || options.target > 0)) {
    arrival_.assign(options.arrival.begin(), options.arrival.end());
    required_.assign(options.required.begin(), options.required.end());
    required_.resize(subject.outputs.size(), static_cast<float>(options.target));
  }
  if (!options.admit()) {
    Map_result refused;
    refused.refused = true;
    return refused;
  }
  return tmap::map(subject, *library_, options);
}

namespace {
void report_depth(std::string_view stage, std::string_view region, const xag::Xag_region& logic) {
  std::vector<uint32_t> depth(logic.graph.size(), 0);
  size_t gates = 0;
  for (xag::Id id = 1; id < logic.graph.size(); ++id) {
    const auto& n = logic.graph.node(id);
    if (n.kind != xag::Xag::Kind::source && n.kind != xag::Xag::Kind::constant) {
      depth[id] = 1 + std::max(depth[n.inputs[0].id], depth[n.inputs[1].id]);
      ++gates;
    }
  }
  std::vector<std::pair<uint32_t, std::string>> ends;
  for (const auto& o : logic.outputs) {
    ends.emplace_back(depth[o.signal.id], o.name);
  }
  for (const auto& s : logic.state) {
    ends.emplace_back(depth[s.d.id], "D " + s.name);
  }
  std::ranges::sort(ends, std::greater{});
  const char* path = debug::env<"LHD_TMP_PATH">();
  std::string line;
  for (size_t i = 0; i < ends.size(); ++i) {
    if (i < 4 || (path && ends[i].second.contains(path))) {
      line += std::format(" {}:{}", ends[i].first, ends[i].second);
    }
  }
  diag::info("pass.tmap", "region-depth", "progress").msg("{} {} gates {}{}", region, stage, gates, line).emit();
}
}  // namespace

std::optional<synth::Cell_netlist> Tmap_backend::map(const synth::Region_ctx& ctx, const synth::Region_blast& blast, synth::Region_qor& q) {
  if (!library_) {
    return std::nullopt;
  }
  const auto& net = blast.lnet;
  const auto admitted = [&](std::string_view stage) { return !ctx.admission || ctx.admission(stage); };
  const auto trace = [&](std::string_view stage) {
    if (ctx.trace_stage) {
      ctx.trace_stage(stage);
    }
  };
  if (!admitted("native-subject")) {
    return std::nullopt;
  }
  // Only private objects from here to resume_graph(): the driver may release the shared graph lock.
  if (ctx.pause_graph) {
    ctx.pause_graph();
  }
  const auto resume = [&] {
    if (ctx.resume_graph) {
      ctx.resume_graph();
    }
  };
  std::unique_ptr<bsyn::Backseed> seed;
  std::vector<uint32_t> late;  // per region input, inverter delays
  Subject ordinary;
  if (base_.backsynth_seed != "off") {
    const std::string_view mode = ctx.options.clean_seed ? "clean" : std::string_view(base_.backsynth_seed);
    const bool compact = (ctx.options.form & synth::Region_form::compact) != 0;
    std::string reason = "missing mapped state snapshot";
    xag::Budget work{xag::unlimited_work};
    work.admission = [&] { return admitted("backseed"); };
    if (blast.source_state) {
      // A chain read at every stage takes the carry network of the region: Brent-Kung unless its adder is pinned.
      using Adder = synth::arith::Adder_kind;
      auto chains = xag::Chain_prefix::ripple;
      if (base_.backsynth_prefix && !compact && (ctx.options.form & synth::Region_form::ripple) == 0) {
        const auto& region_options = ctx.options;
        chains = region_options.auto_adder || region_options.adder == Adder::brent ? xag::Chain_prefix::brent
                 : region_options.adder == Adder::prefix                           ? xag::Chain_prefix::kogge
                 : region_options.adder == Adder::sklansky                         ? xag::Chain_prefix::sklansky
                                                                                   : xag::Chain_prefix::ripple;
      }
      if (!ctx.options.late_inputs.empty()) {
        late.resize(net.inputs().size());
        for (size_t i = 0; i < blast.all_pi_order.size(); ++i) {
          const auto [kind, index] = blast.all_pi_order[i];
          std::string name;
          if (kind == synth::Pi_kind::region_input) {
            const auto [p, bit] = blast.pi_order.at(index);
            name = port_bit(ctx.rb.inputs.at(p), bit);
          } else if (kind == synth::Pi_kind::bbox_output) {
            const auto [box, output, bit] = blast.bbox_pi.at(index);
            const auto& b = blast.bboxes.at(box);
            name = memory_bit(b, b.outs.at(output).port_id, bit, false);
          }
          if (const auto found = ctx.options.late_inputs.find(name); found != ctx.options.late_inputs.end()) {
            late.at(i) = found->second;
          }
        }
      }
      // The compact form can trade depth for shared reductions.
      const bool factor = mode == "balanced" && compact;
      seed = bsyn::build_backseed(net, *blast.source_state, library_->maps_xor(), mode, work, reason, chains, late, factor, ctx.options.split_late,
                                  ctx.options.word_seed);
    }
    if (!seed) {
      resume();
      livehd::diag::err("pass.tmap", "backseed", "unsupported").msg("region {}: {}", ctx.rb.module_name, reason).emit();
      return std::nullopt;
    }
    livehd::diag::stat("pass.tmap", "backseed", "progress")
        .msg("region {} seed {} nodes {} chains {} taps {} import {:.3f} ms balance {:.3f} ms cleanup {:.3f} ms", ctx.rb.module_name, mode,
             seed->literals.size(), seed->chains, seed->chain_taps, seed->import_ms, seed->balance_ms, seed->cleanup_ms)
        .emit();
  } else {
    ordinary = subject_from_lnet(net, library_->maps_xor());
  }
  std::string traced_region;
  if (const char* wanted = debug::env<"LHD_TMP_REGION">(); seed && wanted && diag::enabled("pass.tmap", "region-depth")) {
    auto label = std::format("{} form {:x}", ctx.rb.module_name, ctx.options.form);
    if (label.contains(wanted)) {
      traced_region = std::move(label);
    }
  }
  if (!traced_region.empty()) {
    xag::Budget raw{xag::unlimited_work};
    if (auto before = xag::import_region(net, *blast.source_state, raw); before.region) {
      report_depth("imported", traced_region, before.region->logic);
    }
    report_depth("seed", traced_region, seed->region.logic);
  }
  trace("translated");
  q.word_saved = seed && !ctx.options.word_seed && seed->word_saved * 32 > seed->subject.nodes.size() ? seed->word_saved : 0;
  using Clock = std::chrono::steady_clock;
  const auto since = [](Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); };
  // Replacing the imported graph discards its preparation counters.
  const double seed_ms = seed ? seed->import_ms + seed->balance_ms + seed->cleanup_ms : 0;
  double aig_ms = 0, map_ms = 0;
  if (seed && base_.backsynth_topology != "xag" && seed->subject.nodes.size() > seed->subject.sources.size() + 1) {
    xag::Budget work{xag::unlimited_work};
    work.admission = [&] { return admitted("backseed-aig"); };
    std::string reason;
    const auto start = Clock::now();
    const auto chosen = [&](uint32_t knob) { return (ctx.options.form & knob) != 0; };
    const auto rewrite = [&](const xag::Xag& graph, std::span<const xag::Xsignal> outputs, xag::Budget& budget) {
      return xag::rewrite_ands(graph, outputs, {.keep_depth = chosen(synth::Region_form::shallow)}, budget);
    };
    auto mixed = base_.backsynth_topology == "mixed"     ? bsyn::mix_topologies(*seed, work, reason)
                 : chosen(synth::Region_form::ands) ? bsyn::and_topology(*seed, work, reason, rewrite)
                                                    : bsyn::mix_topologies(*seed, work, reason, rewrite);
    aig_ms = since(start);
    if (!mixed && work.resource_exhausted) {
      resume();
      livehd::diag::err("pass.tmap", "backseed-aig", "unsupported").msg("region {}: {}", ctx.rb.module_name, reason).emit();
      return std::nullopt;
    }
    if (mixed) {
      livehd::diag::stat("pass.tmap", "backseed-aig", "progress")
          .msg("region {} sweep {} rewrites {} resubs {} nodes {}", ctx.rb.module_name, mixed->aig_swept, mixed->aig_rewrites, mixed->aig_resubs,
               mixed->subject.nodes.size())
          .emit();
      livehd::diag::stat("pass.tmap", "backseed-mixed", "progress")
          .msg("region {} choices {} merged {} alike {} nodes {} original {}", ctx.rb.module_name, mixed->aig_roots, mixed->aig_merged, mixed->aig_alike,
               mixed->subject.nodes.size(), seed->subject.nodes.size())
          .emit();
      seed = std::move(mixed);
      if (!traced_region.empty()) {
        report_depth("mixed", traced_region, seed->region.logic);
      }
    }
  }
  std::string structure;
  if (seed && !ctx.options.known_structure.empty() && std::format("{:016x}", digest(seed->subject)) == ctx.options.known_structure) {
    resume();
    return std::nullopt;
  }
  const auto map_start = Clock::now();
  // A critical cone names its late inputs: the time of each output is then the one the design sees, so an output keeps
  // the time it reached instead of relaxing to the latest one of the region.
  const bool own_miss
      = seed && (!ctx.options.limits.empty() || ctx.options.late_target > 0 || std::ranges::any_of(late, [](uint32_t units) { return units != 0; }));
  const bool peephole = use_peephole(base_, ctx);
  auto result = map_subject(ctx, blast, seed ? seed->subject : ordinary, late, structure, own_miss);
  map_ms = since(map_start);
  if (seed && livehd::diag::stat_enabled("pass.tmap", "backseed-time")) {
    livehd::diag::stat("pass.tmap", "backseed-time", "progress")
        .msg("region {} nodes {} seed {:.3f} ms aig {:.3f} ms map {:.3f} ms", ctx.rb.module_name, seed->subject.nodes.size(), seed_ms, aig_ms, map_ms)
        .emit();
  }
  if (seed && result.ok && base_.backsynth_topology != "xag" && livehd::diag::stat_enabled("pass.tmap", "backseed-topology")) {
    livehd::diag::stat("pass.tmap", "backseed-topology", "progress")
        .msg("region {} {} delay {:.4f} area {:.6f} cells {} budget {:.4f}", ctx.rb.module_name, base_.backsynth_topology, result.stats.delay,
             result.stats.area, result.stats.gates, ctx.budget)
        .emit();
  }
  if (seed && result.ok && base_.prove_seed) {
    const auto status = bsyn::prove_backseed(net, result.netlist, library_->cells());
    if (status != bsyn::Seed_proof::proven) {
      resume();
      livehd::diag::err("pass.tmap", "backseed-proof", "internal")
          .msg("region {} failed seed equivalence: {}", ctx.rb.module_name,
               status == bsyn::Seed_proof::different ? "different"
               : status == bsyn::Seed_proof::invalid ? "invalid correspondence"
                                                     : "undecided")
          .emit();
      return std::nullopt;
    }
    livehd::diag::stat("pass.tmap", "backseed-proof", "progress")
        .msg("region {} proven: {} PO and {} D bits", ctx.rb.module_name, net.outputs().size(), net.latches().size())
        .emit();
  }
  resume();
  if (!result.ok) {
    if (!result.refused) {
      livehd::diag::err("pass.tmap", "unmapped", "internal")
          .msg("the native mapper produced no netlist for region '{}': {}", ctx.rb.module_name, result.reason)
          .fatal();
    }
    return std::nullopt;
  }
  trace("flow-complete");
  if (ctx.fits && !ctx.fits(blast.rss_before, blast.blast_total, blast.blast_total)) {
    return std::nullopt;  // emit no partial result; the refusal is recorded
  }
  for (size_t k = 0; k < result.netlist.latches.size(); ++k) {
    const auto init = net.latch(static_cast<uint32_t>(k)).init;
    result.netlist.latches[k].init = init == '0'   ? synth::Cell_netlist::Init::zero
                                     : init == '1' ? synth::Cell_netlist::Init::one
                                                   : synth::Cell_netlist::Init::dont_care;
  }
  q.budget = ctx.budget;
  q.delay = static_cast<float>(result.stats.delay);
  q.delay_ps = library_->timed();
  q.area = result.stats.area;
  q.miss = static_cast<float>(result.stats.miss);
  q.mean_miss = static_cast<float>(result.stats.mean_miss);
  q.gates = static_cast<int>(result.stats.gates);
  q.logic_depth = static_cast<int>(result.stats.depth);
  q.structure = structure;
  q.cover = std::move(result.roots);
  if (seed && base_.backsynth_seeds) {
    seed->structure = structure;
    seed->form = ctx.options.form;
    if (!ctx.options.spare_outputs.empty() && ctx.options.limits.empty() && library_->timed()) {
      // Another form may take what this one takes and the time that the design has to spare.
      for (size_t i = 0; i < result.stats.arrival.size(); ++i) {
        q.limits.emplace_back(static_cast<float>(result.stats.planned.at(i)), static_cast<float>(result.stats.arrival[i]));
      }
      each_output(ctx, blast, seed->subject, [&](size_t i, std::span<const std::string> names) {
        auto spare = std::numeric_limits<float>::infinity();
        for (const auto& name : names) {
          const auto found = ctx.options.spare_outputs.find(name);
          spare = std::min(spare, found == ctx.options.spare_outputs.end() ? 0.F : found->second);
        }
        q.limits.at(i).first += spare;
        q.limits.at(i).second += spare;
      });
      q.miss = q.mean_miss = 0;
    }
    seed->cover = q.cover;
    if (!seed->bind_cover(result.netlist, *library_)) {
      livehd::diag::err("pass.tmap", "backseed-binding", "internal").msg("incomplete mapped pin binding for {}", ctx.rb.module_name).emit();
      return std::nullopt;
    }
    // One of several forms of a region may map last and still lose: the driver publishes the one it keeps.
    q.publish = [seeds = base_.backsynth_seeds, kept = std::make_shared<std::unique_ptr<bsyn::Backseed>>(std::move(seed)),
                 cached = bool(base_.evidence_open)](synth::Region_qor& mapped) {
      (*kept)->tight = mapped.tight;
      if (cached) {
        mapped.evidence = std::make_shared<const std::string>((*kept)->bindings());
      }
      std::lock_guard guard(seeds->mutex);
      seeds->regions.insert_or_assign(mapped.module, std::move(*kept));
    };
  }
  q.wired = static_cast<int>(result.stats.wired);
  if (livehd::diag::enabled("pass.tmap", "depth-cover")) {
    const auto& s = result.stats;
    for (size_t i = 0; i < s.fastest.arrival.size(); ++i) {
      const auto& last = peephole ? s.rewritten : s.recovered.rejected ? s.fastest : s.recovered;
      const auto split = [&](const Cover_stage& stage) {
        const auto& d = stage.parts.at(i);
        return std::format("{:.3f}/{:.3f}/{:.3f}/{:.3f}", d.launch, d.logic, d.wire, d.buffer);
      };
      livehd::diag::info("pass.tmap", "depth-cover", "progress")
          .msg("region {} output {} {} arrival/depth delay={:.3f}/{} recovery={:.3f}/{}{} peephole={:.3f}/{}{} launch/logic/wire/buffer={} -> {} -> {}",
               ctx.rb.module_name, i, q.delay_ps ? "ps" : "levels", s.fastest.arrival[i], s.fastest.depth[i], s.recovered.arrival[i], s.recovered.depth[i],
               s.recovered.rejected ? " rejected"
               : s.restored_outputs ? std::format(" repaired({})", s.restored_outputs)
                                    : "",
               last.arrival[i], last.depth[i], peephole ? (last.rejected ? " rejected" : "") : " off", split(s.fastest), split(s.recovered), split(last))
          .emit();
    }
  }
  if (peephole) {
    livehd::diag::info("pass.tmap", "peephole", "progress")
        .msg("region {}: peephole {} cone(s) to one cell, {} to two, {} shared input and {} output inverter(s) absorbed; {} cell(s) fewer, area {:.2f} -> {:.2f}",
             ctx.rb.module_name, result.stats.peephole.collapsed, result.stats.peephole.decomposed, result.stats.peephole.inputs, result.stats.peephole.outputs,
             result.stats.peephole.removed, result.stats.peephole.area_before, result.stats.peephole.area_after)
        .emit();
  }
  if (const auto worst = result.stats.worst_output; worst >= 0 && static_cast<size_t>(worst) < blast.po_order.size() && ctx.critical_output) {
    ctx.critical_output(blast.po_order[static_cast<size_t>(worst)].first, q);
  }
  trace("netlist-ready");
  return std::move(result.netlist);
}

}  // namespace livehd::tmap
