// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tmap_backend.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <limits>
#include <tuple>

#include "diag.hpp"
#include "region_blast.hpp"
#include "synth/bsyn/backseed.hpp"

namespace livehd::tmap {

std::string Tmap_backend::recipe(const Backend_options& options) {
  auto recipe = std::format("tmap.native-v3|cuts={}|flow={}|exact={}|max_fanout={}{}|size={}", options.cut_limit, options.flow_rounds, options.exact_rounds,
                            options.max_fanout, options.post_fanout != 0 ? (options.post_cap_only ? "/post-cap" : "/post") : "", options.sizing ? 1 : 0);
  if (options.choices.limit) {
    recipe += std::format("|choices={}/{}", options.choices.limit, options.choices.producer);
  }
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
  if (options.block_wire > 0) {
    recipe += std::format("|block_wire={}", options.block_wire);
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
  library_ = shared_match_library(base_.library, why);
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
    cells_.characterize_trees(
        // The cell list ends with the types that are no gate of the mapper (a constant, a register): no drive.
        [&](uint32_t id, float at) {
          if (id >= library_->size()) {
            return std::numeric_limits<float>::infinity();
          }
          const auto& gate = library_->gate(id);
          return gate.pins == 0 || gate.arcs[0].delay.empty() ? std::numeric_limits<float>::infinity()
                                                               : gate.loaded_delay(0, library_->reference_slew_ps(), at);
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
  if (base_.choices.limit) {
    // Native design mapping has a single lane. Charge the same reservation on
    // a cache hit as a miss so the next definition sees identical credits.
    const uint64_t amount = std::min<uint64_t>(uint64_t{base_.choices.limit} * 65536, ctx.physical_boundary ? base_.choices.credits : ctx.input_ge * 256);
    region_credits_ = std::min(amount, base_.choices.credits - assigned_);
    assigned_ += region_credits_;
    plan.recipe += std::format("|choice_work={}", region_credits_);
  }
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
  if (ctx.flow || ctx.pre) {
    plan.recipe += std::format("|flow_override={}|pre_override={}", ctx.flow.value_or(""), ctx.pre.value_or(""));
  }
  if (ctx.options.region_fanout.requested) {
    plan.recipe += std::format("|cap={}", ctx.options.region_fanout.limit(base_.max_fanout));
  }
  plan.recipe += ctx.budget > 0.0F ? std::format("|budget={}", ctx.budget) : std::string{"|budget=none"};
  plan.recipe += ctx.options.map_register ? "|register=cell" : "|register=native";
  return plan;
}

const synth::Cell_library& Tmap_backend::cells() const { return cells_; }

uint64_t Tmap_backend::projected_memory(uint64_t aig_nodes) const {
  // Per subject node: its cuts (13 of 40 bytes) and the per-phase tables. The library is shared by every lane.
  return (uint64_t{32} << 20U) + aig_nodes * 1024;
}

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
  options.depth_max = base_.depth_max;
  options.depth_protect = base_.depth_protect;
  options.choices = base_.choices;
  options.choices.credits = region_credits_;
  options.adaptive_cuts = base_.adaptive_cuts;
  options.wire_cost = base_.wire_cost;
  options.block_wire = base_.block_wire;
  options.peephole = base_.peephole;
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
  if ((!late.empty() || !ctx.options.due_outputs.empty()) && library_->timed() && options.arrival.empty()) {
    options.arrival.assign(subject.sources.size(), 0.0);
    const double unit = library_->reference_delay_ps();
    for (size_t i = 0; i < late.size(); ++i) {
      options.arrival[i] = unit * late[i];
    }
    if (ctx.options.late_target > 0) {
      options.target = ctx.options.late_target;
      if (!ctx.options.due_outputs.empty()) {
        options.required.assign(subject.outputs.size(), options.target);
        for (size_t i = 0; i < blast.po_order.size(); ++i) {
          const auto [p, bit] = blast.po_order[i];
          const auto& decl = ctx.rb.outputs.at(p);
          const auto found = ctx.options.due_outputs.find(decl.bits <= 1 ? std::string(decl.name) : std::format("{}[{}]", decl.name, bit));
          if (found != ctx.options.due_outputs.end()) {
            options.required.at(i) = std::max(unit, unit * found->second);
          }
        }
      }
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
      options.choices = {};
    } else {
      control = options;
      control->depth_max = 0;
      control->depth_protect = control->adaptive_cuts = false;
      control->choices = {};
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
      livehd::diag::info("pass.tmap", "depth-choices", "time")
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
  if (!options.admit()) {
    Map_result refused;
    refused.refused = true;
    return refused;
  }
  if (base_.aig_mapper) {
    auto result = base_.aig_mapper->map(subject, *library_, options);
    livehd::diag::stat("synth.ssyn", "ssyn-aig", "progress")
        .msg("region {} {} ANDs, {} selected cuts, {} bound cells", ctx.rb.module_name, subject.nodes.size() - subject.sources.size() - 1, result.stats.cuts,
             result.stats.gates)
        .emit();
    return result;
  }
  return tmap::map(subject, *library_, options);
}

std::optional<synth::Cell_netlist> Tmap_backend::map(const synth::Region_ctx& ctx, const synth::Region_blast& blast, const synth::Region_rewrite& rewrite,
                                                     synth::Region_qor& q) {
  using Rewrite = synth::Region_rewrite::Map;
  if (rewrite.map == Rewrite::refused || !library_) {
    return std::nullopt;  // the hook recorded the refusal; publish nothing
  }
  const auto& region = blast.lnet;
  const auto& net = rewrite.map == Rewrite::region ? region : rewrite.logic;
  if (net.inputs().size() != region.inputs().size() || net.latches().size() != region.latches().size() || net.outputs().size() != region.outputs().size()) {
    livehd::diag::err("pass.tmap", "invalid-rewrite", "internal")
        .msg("the region hook's logic for region '{}' does not match the region boundary", ctx.rb.module_name)
        .fatal();
    return std::nullopt;
  }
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
    std::string reason = "missing mapped state snapshot";
    usyn::Budget work{usyn::unlimited_work};
    work.admission = [&] { return admitted("backseed"); };
    if (!blast.logical_state && blast.source_state) {
      // A chain read at every stage takes the carry network of the region: Brent-Kung unless its adder is pinned.
      using Adder = synth::arith::Adder_kind;
      auto chains = usyn::Chain_prefix::ripple;
      if (base_.backsynth_prefix) {
        const auto& region_options = ctx.options;
        chains = region_options.auto_adder || region_options.adder == Adder::brent ? usyn::Chain_prefix::brent
                 : region_options.adder == Adder::prefix                           ? usyn::Chain_prefix::kogge
                 : region_options.adder == Adder::sklansky                         ? usyn::Chain_prefix::sklansky
                                                                                   : usyn::Chain_prefix::ripple;
      }
      if (!ctx.options.late_inputs.empty()) {
        late.resize(net.inputs().size());
        for (size_t i = 0; i < blast.all_pi_order.size(); ++i) {
          const auto [kind, index] = blast.all_pi_order[i];
          if (kind != synth::Pi_kind::region_input) {
            continue;
          }
          const auto [p, bit] = blast.pi_order.at(index);
          const auto& decl = ctx.rb.inputs.at(p);
          const auto found = ctx.options.late_inputs.find(decl.bits <= 1 ? std::string(decl.name) : std::format("{}[{}]", decl.name, bit));
          if (found != ctx.options.late_inputs.end()) {
            late.at(i) = found->second;
          }
        }
      }
      // The compact area cover can trade depth for shared reductions.
      const bool factor = mode == "balanced" && base_.peephole && !base_.backsynth_prefix;
      seed = bsyn::build_backseed(net, *blast.source_state, base_.aig_mapper || library_->maps_xor(), mode, work, reason, chains, late, factor,
                                  ctx.options.split_late, ctx.options.word_seed);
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
  trace("translated");
  q.word_saved = seed && !ctx.options.word_seed && seed->word_saved * 32 > seed->subject.nodes.size() ? seed->word_saved : 0;
  std::unique_ptr<bsyn::Backseed> aig;
  using Clock = std::chrono::steady_clock;
  const auto since = [](Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); };
  // Replacing the imported graph discards its preparation counters.
  const double seed_ms = seed ? seed->import_ms + seed->balance_ms + seed->cleanup_ms : 0;
  double aig_ms = 0, map_ms = 0, other_ms = 0;
  const bool compare = base_.backsynth_topology == "best";
  if (seed && base_.backsynth_topology != "xag" && seed->subject.nodes.size() > seed->subject.sources.size() + 1) {
    usyn::Budget work{usyn::unlimited_work};
    work.admission = [&] { return admitted("backseed-aig"); };
    std::string reason;
    const bool mixed = base_.backsynth_topology == "mixed";
    const auto start = Clock::now();
    aig = bsyn::optimize_aig(*seed, work, reason, mixed);
    aig_ms = since(start);
    if (!aig && ((!compare && !mixed) || work.resource_exhausted)) {
      resume();
      livehd::diag::err("pass.tmap", "backseed-aig", "unsupported").msg("region {}: {}", ctx.rb.module_name, reason).emit();
      return std::nullopt;
    }
    if (aig) {
      livehd::diag::stat("pass.tmap", "backseed-aig", "progress")
          .msg("region {} sweep {} rewrites {} resubs {} nodes {}", ctx.rb.module_name, aig->aig_swept, aig->aig_rewrites, aig->aig_resubs,
               aig->subject.nodes.size()).emit();
      if (mixed) {
        livehd::diag::stat("pass.tmap", "backseed-mixed", "progress")
            .msg("region {} choices {} merged {} alike {} nodes {} original {}", ctx.rb.module_name, aig->aig_roots, aig->aig_merged, aig->aig_alike,
                 aig->subject.nodes.size(), seed->subject.nodes.size())
            .emit();
        seed = std::move(aig);
      } else if (!compare) {
        seed = std::move(aig);
      } else if (aig->subject.sources == seed->subject.sources && aig->subject.outputs == seed->subject.outputs
                 && std::ranges::equal(aig->subject.nodes, seed->subject.nodes, [](const auto& a, const auto& b) {
                      return a.kind == b.kind && a.in == b.in;
                    })) {
        aig.reset();  // Identical graph, keep the original cover.
      }
    }
  }
  std::string structure;
  if (seed && !aig && !ctx.options.known_structure.empty() && std::format("{:016x}", digest(seed->subject)) == ctx.options.known_structure) {
    resume();
    return std::nullopt;
  }
  auto map_start = Clock::now();
  // A critical cone names its late inputs: the time of each output is then the one the design sees, so an output keeps
  // the time it reached instead of relaxing to the latest one of the region.
  const bool own_miss = seed && (!ctx.options.due_outputs.empty() || std::ranges::any_of(late, [](uint32_t units) { return units != 0; }));
  auto result = map_subject(ctx, blast, seed ? seed->subject : ordinary, late, structure, own_miss);
  map_ms = since(map_start);
  if (seed && livehd::diag::stat_enabled("pass.tmap", "backseed-time")) {
    livehd::diag::stat("pass.tmap", "backseed-time", "progress")
        .msg("region {} nodes {} seed {:.3f} ms aig {:.3f} ms map {:.3f} ms", ctx.rb.module_name, seed->subject.nodes.size(), seed_ms, aig_ms, map_ms)
        .emit();
  }
  if (seed && result.ok && base_.backsynth_topology == "mixed" && livehd::diag::stat_enabled("pass.tmap", "backseed-topology")) {
    livehd::diag::stat("pass.tmap", "backseed-topology", "progress")
        .msg("region {} mixed delay {:.4f} area {:.6f} cells {} budget {:.4f}", ctx.rb.module_name, result.stats.delay, result.stats.area, result.stats.gates,
             ctx.budget)
        .emit();
  }
  if (aig && !result.refused) {
    // Root literals and measured wires belong to a particular subject. Rebuild
    // its options, then keep the seed, digest, roots and netlist together.
    std::string other_structure;
    map_start = Clock::now();
    auto other = map_subject(ctx, blast, aig->subject, late, other_structure, own_miss);
    other_ms = since(map_start);
    if (livehd::diag::stat_enabled("pass.tmap", "backseed-time")) {
      livehd::diag::stat("pass.tmap", "backseed-time", "progress")
          .msg("region {} nodes {} seed 0 ms aig 0 ms map {:.3f} ms", ctx.rb.module_name, aig->subject.nodes.size(), other_ms)
          .emit();
    }
    if (other.refused) {
      resume();
      return std::nullopt;
    }
    const auto rank = [&](const auto& stats) {
      const double target = library_->timed() ? std::max(0.0F, ctx.budget) : 0;
      // Meeting timing always wins. Once both pass, recover area. For two
      // misses, a marginal speedup must pay for any extra cells it needs.
      const bool misses = stats.delay > target;
      const auto cost = misses ? stats.area * stats.delay * stats.delay : stats.area;
      return std::tuple{misses, cost, stats.delay, stats.area, stats.gates};
    };
    const bool use_aig = other.ok && (!result.ok || rank(other.stats) < rank(result.stats));
    if (result.ok && other.ok && livehd::diag::stat_enabled("pass.tmap", "backseed-topology")) {
      const auto report = [&](std::string_view name, const Map_result& mapped, bool kept) {
        unsigned parity = 0, nor = 0;
        for (const auto& cell : mapped.netlist.cells) {
          if (cell.fanins.size() < 2 || cell.fanins.size() > kMaxLeaves || cell.type >= library_->size()) {
            continue;
          }
          const auto& gate = library_->gate(cell.type);
          uint64_t sum = 0, any = 0;
          for (unsigned pin = 0; pin < cell.fanins.size(); ++pin) {
            sum ^= kVar[pin];
            any |= kVar[pin];
          }
          parity += gate.truth == sum || gate.truth == ~sum;
          nor += gate.truth == ~any;
        }
        const auto& s = mapped.stats;
        livehd::diag::stat("pass.tmap", "backseed-topology", "progress")
            .msg("region {} {} delay {:.4f} area {:.6f} cells {} parity {} nor {} kept {}", ctx.rb.module_name, name,
                 s.delay, s.area, s.gates, parity, nor, kept).emit();
      };
      report("xag", result, !use_aig);
      report("aig", other, use_aig);
    }
    if (use_aig) {
      result = std::move(other);
      structure = std::move(other_structure);
      seed = std::move(aig);
    }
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
    seed->cover = q.cover;
    if (!seed->bind_cover(result.netlist, *library_)) {
      livehd::diag::err("pass.tmap", "backseed-binding", "internal").msg("incomplete mapped pin binding for {}", ctx.rb.module_name).emit();
      return std::nullopt;
    }
    if (base_.evidence_valid) {
      q.hook_evidence = std::make_shared<const std::string>(seed->bindings());
    }
    // One of several forms of a region may map last and still lose: the driver publishes the one it keeps.
    q.publish = [seeds = base_.backsynth_seeds, name = ctx.rb.module_name, kept = std::make_shared<std::unique_ptr<bsyn::Backseed>>(std::move(seed))] {
      std::lock_guard guard(seeds->mutex);
      seeds->regions.insert_or_assign(name, std::move(*kept));
    };
  }
  q.wired = static_cast<int>(result.stats.wired);
  if (base_.choices.limit) {
    const auto& s = result.stats;
    livehd::diag::stat("pass.tmap", "depth-choices", "progress")
        .msg("region {} windows {} alternatives {} work {}/{} selected {}", ctx.rb.module_name, s.windows, s.alternatives, s.choice_work, region_credits_,
             s.choices_selected)
        .emit();
  }
  if (livehd::diag::enabled("pass.tmap", "depth-cover")) {
    const auto& s = result.stats;
    for (size_t i = 0; i < s.fastest.arrival.size(); ++i) {
      const auto& last = base_.peephole ? s.rewritten : s.recovered.rejected ? s.fastest : s.recovered;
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
               last.arrival[i], last.depth[i], base_.peephole ? (last.rejected ? " rejected" : "") : " off", split(s.fastest), split(s.recovered), split(last))
          .emit();
    }
  }
  if (base_.peephole) {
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
