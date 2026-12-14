// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_synth.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <print>
#include <unordered_map>

#include "arith_choice.hpp"
#include "color_boundary.hpp"
#include "design_prepare.hpp"
#include "diag.hpp"
#include "fold_engine.hpp"
#include "hash_util.hpp"
#include "latch_contract.hpp"
#include "literal_stats.hpp"
#include "node_util.hpp"
#include "physical_record.hpp"
#include "synth_policy.hpp"
#include "usyn_salt.hpp"

namespace livehd::usyn {
namespace {
namespace gu = graph_util;

// The user-visible names a region binds: top-level design IO (what an
// equivalence check matches, with state names) and native barrier names.
// Definition regions have no design IO; their port and net names, like every
// other boundary-net name, stay out of the cache identity.
Identity_names identity_names(const partition::Region_body& rb, const synth::Region_blast& blast, std::string_view top, Budget& io) {
  Identity_names names;
  const auto source = rb.src ? rb.src->get_name() : std::string_view{};
  // A whole-design flatten partitions a scratch copy that keeps top's IO.
  if (source == top || source == partition::flatten_scratch_name(top)) {
    std::vector<std::string> inputs, outputs;
    for (const auto& port : rb.inputs) {
      if (!io.spend()) {
        return names;
      }
      inputs.emplace_back(gu::is_graph_input_pin(port.src_driver) ? gu::pin_name_of(port.src_driver) : std::string_view{});
    }
    for (const auto& port : rb.outputs) {
      std::vector<std::string_view> driven;
      if (gu::is_graph_input_pin(port.src_driver)) {
        driven.push_back(gu::pin_name_of(port.src_driver));
      }
      for (const auto& edge : port.src_driver.out_edges()) {
        if (!io.spend()) {
          return names;
        }
        if (gu::is_graph_output_pin(edge.sink)) {
          driven.push_back(gu::pin_name_of(edge.sink));
        }
      }
      std::sort(driven.begin(), driven.end());
      std::string joined;
      for (const auto name : driven) {
        joined += joined.empty() ? "" : ",";
        joined += name;
      }
      outputs.push_back(std::move(joined));
    }
    std::vector<bool> positioned(inputs.size() + outputs.size());
    names.inputs.resize(blast.lnet.inputs().size());
    for (size_t i = 0; i < blast.all_pi_order.size() && i < names.inputs.size(); ++i) {
      const auto& origin = blast.all_pi_order[i];
      if (origin.kind == synth::Pi_kind::region_input && origin.index < blast.pi_order.size()) {
        const auto [port, lane] = blast.pi_order[origin.index];
        if (port < inputs.size()) {
          positioned[port] = true;
          if (!inputs[port].empty()) {
            names.inputs[i] = std::format("{}[{}]", inputs[port], lane);
          }
        }
      }
    }
    names.outputs.resize(blast.lnet.outputs().size());
    for (size_t j = 0; j < blast.po_order.size() && j < names.outputs.size(); ++j) {
      const auto [port, lane] = blast.po_order[j];
      if (port < outputs.size()) {
        positioned[inputs.size() + port] = true;
        if (!outputs[port].empty()) {
          names.outputs[j] = std::format("{}[{}]", outputs[port], lane);
        }
      }
    }
    // Design IO on ports without a logical position (an unused input, a direct
    // native output). Port order follows boundary signatures that see logic
    // outside the region, so these are a sorted set, not a sequence.
    for (size_t k = 0; k < positioned.size(); ++k) {
      const auto& name = k < inputs.size() ? inputs[k] : outputs[k - inputs.size()];
      if (!positioned[k] && !name.empty()) {
        names.ports.push_back((k < inputs.size() ? "input " : "output ") + name);
      }
    }
    std::sort(names.ports.begin(), names.ports.end());
  }
  // A memory, instance or clock-cell row is named by the node itself; its
  // snapshot spelling also embeds a node number and a nearby wire.
  const auto& rows = blast.source_state->sources;
  if (std::any_of(rows.begin(), rows.end(), [](const auto& row) { return !row.q.present; })) {
    std::unordered_map<uint64_t, std::string_view> nodes;
    for (const auto& node : rb.nodes) {
      if (!io.spend()) {
        return names;
      }
      nodes.emplace(node.get_debug_nid(), gu::node_name_of(node));
    }
    names.barriers.reserve(rows.size());
    for (const auto& row : rows) {
      const auto it = row.q.present ? nodes.end() : nodes.find(row.node);
      names.barriers.emplace_back(it == nodes.end() ? std::string_view{} : it->second);
    }
  }
  return names;
}

// The design input bit behind each Lnet input, indexed like the frozen inputs:
// `port` for a one-bit design input, `port[lane]` otherwise, and "" for a
// black-box or clock-gate output or a crossing driven by other logic. Like
// identity_names, only the design-top region names inputs: a definition
// region's ports are not design inputs (each instance may drive them from a
// different clock root), so it gets no names at all.
std::vector<std::string> region_input_names(const partition::Region_body& rb, const synth::Region_blast& blast, std::string_view top) {
  const auto source = rb.src ? rb.src->get_name() : std::string_view{};
  if (source != top && source != partition::flatten_scratch_name(top)) {
    return {};
  }
  std::vector<std::string> names(blast.lnet.inputs().size());
  for (size_t i = 0; i < blast.all_pi_order.size() && i < names.size(); ++i) {
    const auto& origin = blast.all_pi_order[i];
    if (origin.kind != synth::Pi_kind::region_input || origin.index >= blast.pi_order.size()) {
      continue;
    }
    const auto [port, lane] = blast.pi_order[origin.index];
    if (port < rb.inputs.size() && gu::is_graph_input_pin(rb.inputs[port].src_driver)) {
      const auto& p = rb.inputs[port];
      const auto name = gu::pin_name_of(p.src_driver);
      names[i] = p.bits > 1 ? std::format("{}[{}]", name, lane) : std::string{name};
    }
  }
  return names;
}

// The frozen input carrying source-graph pin `pin` in this region: a region
// input (its external driver) or a black-box output. -1 when the region
// computes it.
int32_t frozen_input_of(const partition::Region_body& rb, const synth::Region_blast& blast, const hhds::Pin_class& pin) {
  if (pin.is_invalid()) {
    return -1;
  }
  for (size_t i = 0; i < blast.all_pi_order.size() && i < blast.lnet.inputs().size(); ++i) {
    const auto& origin = blast.all_pi_order[i];
    if (origin.kind == synth::Pi_kind::region_input && origin.index < blast.pi_order.size()) {
      const auto [port, lane] = blast.pi_order[origin.index];
      if (lane == 0 && port < rb.inputs.size() && rb.inputs[port].src_driver == pin) {
        return static_cast<int32_t>(i);
      }
    } else if (origin.kind == synth::Pi_kind::bbox_output && origin.index < blast.bbox_pi.size()) {
      const auto [bx, out, bit] = blast.bbox_pi[origin.index];
      if (bit == 0 && bx >= 0 && static_cast<size_t>(bx) < blast.bboxes.size() && out >= 0 && static_cast<size_t>(out) < blast.bboxes[bx].outs.size()
          && blast.bboxes[bx].outs[out].src_pin == pin) {
        return static_cast<int32_t>(i);
      }
    }
  }
  return -1;
}

// The source graph's hints for every source row of the region (Physical_hint):
// the clock-gate fold and, for a synchronous reset, the frozen input or state
// its reset pin reads.
std::vector<Physical_hint> region_hints(const partition::Region_body& rb, const synth::Region_blast& blast, const Stateful_region& region,
                                        const absl::flat_hash_map<hhds::Node_class, synth::Gated_fold_hint>& fold) {
  std::vector<Physical_hint> hints;
  if (!blast.source_state) {
    return hints;
  }
  absl::flat_hash_map<uint64_t, hhds::Node_class> flops;
  for (const auto& n : rb.nodes) {
    if (gu::type_op_of(n) == Ntype_op::Flop) {
      flops.emplace(n.get_debug_nid(), n);
    }
  }
  const auto& rows = blast.source_state->sources;
  hints.resize(rows.size());
  for (size_t r = 0; r < rows.size(); ++r) {
    const auto node = flops.find(rows[r].node);
    if (node == flops.end()) {
      continue;
    }
    if (const auto hint = fold.find(node->second); hint != fold.end()) {
      hints[r].code = hint->second.code;
      if (hint->second.code == "fold") {
        hints[r].root_input = frozen_input_of(rb, blast, hint->second.root);
        hints[r].gclk_input = frozen_input_of(rb, blast, hint->second.gclk);
        hints[r].enable_input = frozen_input_of(rb, blast, hint->second.enable);
      }
    }
    if (!rows[r].reset.present || rows[r].async_reset || rows[r].reset.constant) {
      continue;
    }
    // The synchronous reset's net through identities and inversions: a
    // region input, a black-box output or a register of this region.
    const auto root = latch_contract::control_root(gu::get_driver_of_sink_name(node->second, "reset_pin"));
    if (root.net.is_invalid() || root.net.is_const()) {
      continue;
    }
    hints[r].reset_inverted = root.inverted;
    hints[r].reset_input = frozen_input_of(rb, blast, root.net);
    if (hints[r].reset_input >= 0 || root.net.get_port_id() != 0 || !region.frozen) {
      continue;
    }
    const auto owner = root.net.get_master_node().get_debug_nid();
    for (size_t k = 0; k < region.state_bits.size(); ++k) {
      const auto& bit = region.source.bits[region.state_bits[k]];
      const auto& row = region.source.sources[bit.source];
      if (row.node == owner && row.bits == 1 && bit.stage + 1 == row.stages) {
        hints[r].reset_state = static_cast<int32_t>(k);
      }
    }
  }
  return hints;
}
}  // namespace

Design_result synthesize_cmos_design(const std::shared_ptr<hhds::Graph>& top, const Design_options& options, Budget& work) {
  Design_result result;
  if (!top || !top->get_io() || !top->get_io()->get_library()) {
    result.reason = "missing source design";
    return result;
  }
  // Two deterministic ledgers under the one invocation limit. `work` is the
  // structural allowance: preparation, partition/region admission, translation,
  // each region's mandatory synthesis steps (semantic import, logical
  // admission and identity baseline, freezing) and emission. Region searches
  // draw only on a search-only remainder: region i starts with the limit minus
  // the search work of earlier regions (a hit replays its recorded search
  // work), so structural work never changes a search, and a region starved of
  // search credits publishes its minimal (identity) selection instead of
  // failing the design. A search observes its credits, so a cached decision
  // records its credit floor and is reused only under credits that reproduce
  // it; a hit also replays the region's recorded structural work, so warm
  // structural totals equal cold ones. Both ledgers share process/time
  // admission; any refusal is sticky.
  // Reserve a separate deterministic allowance for mapping-time windows
  // before general search consumes the design budget, including cache replay.
  uint64_t search_left = work.remaining - std::min(work.remaining, options.choice_reserve);
  const auto exhausted = [&] {
    result.status = Status::search_exhausted;
    result.reason = "design preparation budget";
  };
  if (!work.spend()) {
    exhausted();
    return result;
  }
  synth::Preparation_budget preparation;
  preparation.max_source_nodes = options.max_source_nodes;
  preparation.admission = [&](std::string_view, uint64_t amount) {
    if (!amount) {
      work.checkpoint_work = 0;  // force process/time admission around bulk copies
    }
    return work.spend(amount);
  };
  const std::array roots{top};
  const synth::State_options state{.state_sweep = options.state_sweep,
                                   .merge_registers = options.merge_registers,
                                   .flat_sweep = options.flat_sweep,
                                   .clock_gate = options.clock_gate,
                                   .clock_gate_min_bits = options.clock_gate_min_bits,
                                   .clock_gate_depth = options.clock_gate_depth,
                                   .top = top->get_name()};
  // Merge only guarded-accumulation chains (Reassoc_trees::guarded): a plain
  // expanded chain maps well as written, but the chain the guard rewrite
  // leaves maps linearly unless it is balanced first.
  auto prepared = synth::prepare_design(roots, options.unroll_carry, "pass.usyn", &preparation, options.specialize, synth::Loop_reassoc::guarded, state);
  if (!prepared) {
    if (preparation.refused) {
      exhausted();
    } else {
      result.reason = "private design preparation failed";
    }
    return result;
  }
  const uint64_t design_nodes = preparation.source_nodes;  // once per definition, like the regions
  uint64_t nodes_seen = 0;
  auto output = std::make_unique<Logical_design>();
  auto cache_options = options.cache;
  cache_options.context += options.mux_tree ? "/mux-tree" : "/mux-decode";
  cache_options.context += options.eq_balance ? "/eq-balanced" : "/eq-shared";
  cache_options.limits.nodes = options.logical.max_nodes;
  cache_options.limits.formula_nodes = options.logical.endpoint.functions.max_formula_nodes;
  output->cache.enabled = !cache_options.directory.empty();
  bool failed = false;
  const auto fail = [&](Status status, std::string reason) {
    failed = true;
    result.status = status;
    result.reason = std::move(reason);
  };
  // U21: the folded registers of the flat design top, by flat source node.
  absl::flat_hash_map<hhds::Node_class, synth::Gated_fold_hint> fold_hints;
  std::function<void(hhds::Graph*)> prepare_src;
  synth::Register_replicate_stats replicated;
  if (options.gated_fold || options.boundary_bits || options.fanout_replicate > 0) {
    prepare_src = [&](hhds::Graph* source) {
      if (options.fanout_replicate > 0) {
        replicated.add(synth::replicate_registers(source, {options.fanout_replicate, options.max_fanout}));
      }
      if (options.boundary_bits) {
        (void)synth::trim_color_boundaries(source);
      }
      if (!options.gated_fold) {
        return;
      }
      const auto name = source->get_name();
      if (name != top->get_name() && name != partition::flatten_scratch_name(top->get_name())) {
        return;  // a preserved definition: its clock ports are not design inputs
      }
      auto folded = synth::fold_gated_clocks(source, *options.gated_fold);
      for (auto& [node, hint] : folded.registers) {
        fold_hints.insert_or_assign(node, std::move(hint));
      }
      for (const auto& [kind, count] : folded.gates) {
        output->gated_folded[kind] += count;
      }
      for (const auto& [code, count] : folded.refused) {
        output->gated_refused[code] += count;
      }
    };
  }
  std::unordered_map<const hhds::Graph*, synth::Region_opts_map> graph_opts;
  const auto build = [&](const partition::Region_body& rb) {
    if (failed) {
      return;
    }
    if (!work.spend(rb.nodes.size() + 1)) {
      fail(Status::search_exhausted, "region admission budget");
      return;
    }
    synth::Blast_options blast_options;
    blast_options.usyn = true;
    blast_options.reverse_barrel = options.reverse_barrel;
    blast_options.adder = options.adder;
    blast_options.block_size = options.adder_block;
    blast_options.multiplier = options.multiplier;
    blast_options.mux_tree = options.mux_tree;
    blast_options.eq_balance = options.eq_balance;
    bool auto_adder = options.auto_sum_adder, auto_multiplier = options.auto_multiplier, auto_barrel = options.auto_barrel;
    bool allow_tune = true;
    bool abc_ignored_noted = false;
    synth_attr::Policy mapping_policy;
    for (auto n : rb.nodes) {
      auto a = n.attr(attrs::synth_policy);
      if (!a.has()) {
        continue;
      }
      const auto p = synth_attr::read(a.get());
      if ((p.contains("abc") || p.contains("abc_pre")) && !abc_ignored_noted) {
        // ABC steps are specific to the abc mapper. The same source is meant to
        // build under both mappers, so USYN notes it and keeps its own flow.
        abc_ignored_noted = true;
        diag::warn("pass.usyn", "synth-abc-ignored", "unsupported")
            .msg("region '{}': synth.abc / synth.abc_pre only apply to the abc mapper; ignored by USYN", rb.module_name)
            .emit();
      }
      for (const auto* key : {"delay", "ware", "fanout.max"}) {
        if (auto hint = p.find(key); hint != p.end()) {
          auto old = mapping_policy.find(key);
          if (old != mapping_policy.end() && old->second.rank == hint->second.rank && old->second.value != hint->second.value) {
            fail(Status::invalid, "conflicting source synthesis policy in " + rb.module_name);
            return;
          }
          if (old == mapping_policy.end() || old->second.rank <= hint->second.rank) {
            mapping_policy[key] = hint->second;
          }
        }
      }
      if (synth_attr::get(p, "ware") == "false") {
        allow_tune = false;
      }
      if (!auto_adder && synth_attr::get(p, "adder") == "auto") {
        blast_options.inherited_adder = blast_options.adder;
        blast_options.adder = synth::arith::Adder_kind::rca;
        auto_adder = true;
      }
      if (!auto_multiplier && synth_attr::get(p, "multiplier") == "auto") {
        blast_options.inherited_multiplier = blast_options.multiplier;
        blast_options.multiplier = synth::arith::Mult_kind::csa;
        auto_multiplier = true;
      }
      if (!auto_barrel && synth_attr::get(p, "barrel") == "auto") {
        blast_options.inherited_barrel = blast_options.reverse_barrel;
        blast_options.reverse_barrel = false;
        auto_barrel = true;
      }
    }
    if (auto_adder) {
      // Keep small sums and divider internals compact. Use logarithmic
      // carries for wider sums and the final multiplier addition.
      // Brent-Kung, not Kogge-Stone: measured on picorv32 / dino / matched_filter
      // (coarse partition) it is smaller AND at least as fast as the full prefix
      // tree here (picorv32 6840 vs 7727 cells, 1050 vs 1092 ps; dino 19345 vs
      // 19878, 1594 vs 1671 ps), because the mapper cannot recover the area of
      // the redundant prefix cells.
      blast_options.sum_adder = synth::arith::Adder_kind::brent;
      blast_options.sum_adder_min_width = options.prefix_sum_min_width;
      blast_options.multiplier_adder = synth::arith::Adder_kind::brent;
      blast_options.comparator_adder = synth::arith::Adder_kind::brent;
      blast_options.comparator_adder_min_width = 8;
    }
    // The mapper receives a fresh logical graph with its own color ids. Resolve the source
    // region here and carry the policy with its nodes into either technology provider.
    auto [gopts, inserted] = graph_opts.try_emplace(rb.src);
    if (inserted) {
      gopts->second = synth::graph_region_options(*rb.src);
    }
    const auto source_limit = static_cast<uint32_t>(std::stoul(synth_attr::get(mapping_policy, "fanout.max", "0")));
    const auto fanout = synth::region_fanout(rb.color, gopts->second, options.region_opts, source_limit);
    if (fanout.requested) {
      mapping_policy["fanout.max"] = {std::to_string(fanout.requested), 3};
      mapping_policy["_fanout_origin"] = {synth_attr::quote(fanout.origin), 3};
    }
    if (auto it = options.region_opts.find(rb.color); it != options.region_opts.end()) {
      const auto& ro = it->second;
      if ((ro.flow || ro.pre) && !abc_ignored_noted) {
        abc_ignored_noted = true;
        diag::warn("pass.usyn", "synth-abc-ignored", "unsupported")
            .msg("region '{}': a region ABC flow/pre option only applies to the abc mapper; ignored by USYN", rb.module_name)
            .emit();
      }
      if (ro.ware) {
        allow_tune = *ro.ware;
      }
      if (ro.adder) {
        blast_options.source_adder = false;
        blast_options.inherited_adder.reset();
        auto_adder = false;
        blast_options.adder = *ro.adder;
        blast_options.sum_adder = blast_options.comparator_adder = blast_options.multiplier_adder = *ro.adder;
        blast_options.sum_adder_min_width = blast_options.comparator_adder_min_width = 0;
      }
      if (ro.multiplier) {
        blast_options.source_multiplier = false;
        blast_options.inherited_multiplier.reset();
        blast_options.multiplier = *ro.multiplier;
        auto_multiplier = false;
      }
      if (ro.reverse_barrel) {
        blast_options.source_barrel = false;
        blast_options.inherited_barrel.reset();
        blast_options.reverse_barrel = *ro.reverse_barrel;
        auto_barrel = false;
      }
      if (ro.block_size) {
        blast_options.source_block = false;
        blast_options.block_size = *ro.block_size;
      }
    }
    // A placed output is the stable link between a mapped root and the word graph. Subject literal
    // indices belong to the later mapping and cannot identify a word operator in this graph.
    absl::flat_hash_set<hhds::Node_class> timing_cone;
    if (auto_adder && options.measured && options.timing_window_percent) {
      const auto measured = options.measured->regions.find(rb.module_name);
      if (measured != options.measured->regions.end()) {
        std::vector<hhds::Node_class> pending;
        for (const auto& output_port : rb.outputs) {
          for (int bit = 0; bit < std::max(1, output_port.bits); ++bit) {
            const auto label = output_port.bits > 1 ? std::format("{}[{}]", output_port.name, bit) : output_port.name;
            const auto at = measured->second.ports.find(label);
            if (at != measured->second.ports.end() && at->second.slack_ps < 0
                && options.measured->score(at->second.slack_ps, at->second.period_ps, *options.timing_window_percent) >= 0) {
              pending.push_back(output_port.src_driver.get_master_node());
              break;
            }
          }
        }
        if (!pending.empty()) {
          absl::flat_hash_set<hhds::Node_class> members(rb.nodes.begin(), rb.nodes.end());
          while (!pending.empty()) {
            const auto node = pending.back();
            pending.pop_back();
            if (!members.contains(node) || !Ntype::is_comb(gu::type_op_of(node)) || !timing_cone.insert(node).second) {
              continue;
            }
            for (const auto& pin : node.inp_sorted_pins()) {
              for (const auto& driver : pin.get_driver_pins()) {
                if (!driver.is_const()) {
                  pending.push_back(driver.get_master_node());
                }
              }
            }
          }
          blast_options.timing_cone = &timing_cone;
        }
      }
    }
    blast_options.logical_state = true;
    blast_options.state_target = synth::State_target::cmos;
    blast_options.logical_max_nodes = options.logical.max_nodes;
    const auto encoded = [](const synth::Blast_options& o) {
      return synth::arith_choice_json(o, std::format(",\"heuristic\":{}", o.sum_adder_min_width > 0 || o.comparator_adder_min_width > 0));
    };
    synth::Blast_hooks hooks;
    hooks.over_budget = [&](uint64_t, size_t, size_t, size_t) {
      // Force process admission at a blaster checkpoint; do not charge the
      // cumulative blasted count repeatedly as deterministic work.
      work.checkpoint_work = 0;
      return !work.spend();
    };
    auto blast = synth::blast_region(rb, blast_options, hooks);
    if (blast.status == synth::Region_blast::Status::over_budget) {
      // Name the limit: a silent "translation failed" on a large region reads
      // as a source bug, while the fix is a larger pass.usyn.max_nodes.
      fail(Status::search_exhausted, "logical translation of " + rb.module_name
                                         + " exceeds the node/memory admission limit (pass.usyn.max_nodes=" + std::to_string(options.logical.max_nodes) + ")");
      return;
    }
    if (blast.status != synth::Region_blast::Status::blasted || !blast.source_state) {
      fail(Status::invalid, "logical translation failed for " + rb.module_name);
      return;
    }
    std::string tune_key;
    bool replay = false;
    if (options.tune_store && options.tune_profile != "off") {
      Budget identity_work{options.cache.entry_work};
      identity_work.admission = work.admission;
      const auto names = identity_names(rb, blast, top->get_name(), identity_work);
      auto identity = serialize_logical_identity(blast.lnet, *blast.source_state, names, options.logical, livehd::fold_salt_mix(kUsynSrcSalt),
                                                 options.cache.context, identity_work, cache_options.limits);
      std::string recipe = identity.bytes + encoded(blast_options) + options.tune_context
                           + std::format("|inherited={}/{}/{}", blast_options.inherited_adder ? static_cast<int>(*blast_options.inherited_adder) : -1,
                                         blast_options.inherited_multiplier ? static_cast<int>(*blast_options.inherited_multiplier) : -1,
                                         blast_options.inherited_barrel ? static_cast<int>(*blast_options.inherited_barrel) : -1);
      for (auto n : rb.nodes) {
        if (auto a = n.attr(attrs::synth_policy); a.has()) {
          recipe += std::string(a.get());
        }
      }
      if (identity.status == Status::feasible) {
        tune_key = "usyn-" + std::format("{:016x}", livehd::hash_util::fnv1a64(recipe));
      }
      if (!tune_key.empty()) {
        const auto stored = options.tune_store->find(tune_key);
        if (!stored.empty()) {
          rapidjson::Document doc;
          doc.Parse(stored.c_str());
          const auto& o = doc["options"];
          if (auto_adder && (!o.HasMember("heuristic") || !o["heuristic"].GetBool())) {
            blast_options.sum_adder_min_width = blast_options.comparator_adder_min_width = 0;
            blast_options.adder = *synth::arith::parse_adder_kind(o["adder"].GetString());
            blast_options.sum_adder = blast_options.comparator_adder = blast_options.multiplier_adder = blast_options.adder;
          }
          if (auto_multiplier) {
            blast_options.multiplier = *synth::arith::parse_mult_kind(o["multiplier"].GetString());
          }
          if (auto_barrel) {
            blast_options.reverse_barrel = std::string_view(o["barrel"].GetString()) == "reverse";
          }
          blast = synth::blast_region(rb, blast_options, hooks);
          replay = true;
          if (blast.status != synth::Region_blast::Status::blasted || !blast.source_state) {
            fail(Status::invalid, "tuning replay translation failed");
            return;
          }
        }
      }
    }
    // A color with one nonconstant product is an unambiguous request
    // target. Resolve the source policy again on the private rebuild.
    if (options.collect_products && options.auto_multiplier && auto_multiplier && allow_tune && !replay && options.tune_profile != "on"
        && blast_options.multiplier == synth::arith::Mult_kind::tdm) {
      unsigned count = 0;
      bool eligible = false;
      for (auto n : rb.nodes) {
        if (gu::type_op_of(n) != Ntype_op::Mult) {
          continue;
        }
        ++count;
        const auto attr = n.attr(attrs::synth_policy);
        const auto policy = attr.has() ? synth_attr::read(attr.get()) : synth_attr::Policy{};
        const auto kind = synth_attr::get(policy, "multiplier");
        const auto pins = n.inp_sorted_pins();
        eligible = (kind.empty() || kind == "auto") && pins.size() == 2;
        for (auto pin : pins) {
          eligible &= !pin.get_driver_pin().is_const();
        }
      }
      if (count == 1 && eligible) {
        output->automatic_products.push_back(rb.module_name);
        if (rb.module_name == options.csa_region) {
          blast_options.multiplier = synth::arith::Mult_kind::csa;
          blast = synth::blast_region(rb, blast_options, hooks);
          if (blast.status != synth::Region_blast::Status::blasted || !blast.source_state) {
            fail(Status::invalid, "carry-save trial translation failed for " + rb.module_name);
            return;
          }
          output->tried_csa = true;
        }
      }
    }
    // Validate fresh source semantics before any reuse. Cached metadata cannot
    // authorize a target that the current source does not support.
    if (!synth::validate_state_target(*blast.source_state, synth::State_target::cmos)) {
      fail(Status::invalid, "source target validation failed for " + rb.module_name);
      return;
    }
    // The region's allowance. With search_share it is the region's source-node share of what the earlier regions
    // left; what it does not use stays in the remainder for the regions after it.
    const uint64_t region_nodes = rb.nodes.size() + 1;
    const uint64_t nodes_left = std::max(region_nodes, design_nodes - std::min(design_nodes, nodes_seen));
    nodes_seen += region_nodes;
    const uint64_t credits
        = options.search_share ? static_cast<uint64_t>(static_cast<unsigned __int128>(search_left) * region_nodes / nodes_left) : search_left;
    Budget search{credits};
    search.admission = work.admission;
    search.admission_interval = work.admission_interval;
    Budget io{cache_options.entry_work};
    io.admission = work.admission;
    io.admission_interval = work.admission_interval;
    Logical_cache_probe cached;
    if (output->cache.enabled) {
      const auto names = identity_names(rb, blast, top->get_name(), io);
      cached = probe_logical_cache(cache_options, rb.module_name, blast.lnet, *blast.source_state, names, options.logical, credits, io);
    }
    if (io.resource_exhausted) {
      work.resource_exhausted = work.exhausted = true;
      fail(Status::search_exhausted, "logical cache process admission");
      return;
    }
    Stateful_result selected;
    Credit_floor credit;
    uint64_t structural = 0;
    const bool reused = cached.record.has_value();
    if (reused) {
      // The record reproduces under these credits (the probe checked its
      // floor): it stands for the cold search, including its consumed work,
      // and for the cold structural steps, whose plain spends the replay
      // charges at once (refused exactly when the cold run would refuse).
      credit = cached.record->credit;
      structural = cached.record->structural;
      if (!work.spend(structural)) {
        fail(Status::search_exhausted, rb.module_name + (work.resource_exhausted ? ": region process admission" : ": region structural budget"));
        return;
      }
      output->cache.replayed_search_work += credit.work;
      output->cache.replayed_structural_work += structural;
      ++output->cache.reused;
      selected.status = Status::feasible;
      selected.region = std::move(cached.record->selected);
      selected.report = std::move(cached.record->report);
    } else {
      if (output->cache.enabled) {
        ++output->cache.misses;
        output->cache.invalid += cached.outcome == Cache_lookup::invalid;
        output->cache.refused += cached.outcome == Cache_lookup::refused;
        output->cache.credit_misses += cached.outcome == Cache_lookup::credit_miss;
      }
      const auto before = work.consumed;
      selected = synthesize_stateful_region(blast.lnet, *blast.source_state, synth::State_target::cmos, options.logical, work, search);
      structural = work.consumed - before;
      if (search.resource_exhausted || work.resource_exhausted) {
        // A process/time refusal is sticky for the design; its result is not a
        // reproducible function of the credits and is never published or cached.
        work.resource_exhausted = work.exhausted = true;
        fail(Status::search_exhausted, rb.module_name + ": region search process admission");
        return;
      }
      credit = search.credit_floor();
    }
    // Later regions draw on what this search left, whatever its outcome. A
    // search short of credits keeps its complete incumbent, at worst the
    // identity baseline (logical_region); no region is published only when the
    // structural allowance refused it (or its input is invalid).
    search_left -= std::min(search_left, credit.work);
    if (!selected.region) {
      fail(selected.status, rb.module_name + ": " + selected.reason);
      return;
    }
    if (options.tune_store) {
      options.tune_store->applied(rb.module_name, std::format("{{\"key\":{},\"options\":{},\"origin\":\"{}\",\"score_kind\":\"native_logic\"}}",
                                                              synth_attr::quote(tune_key), encoded(blast_options), replay ? "stored" : "source/default"));
    }
    if (options.tune_store && options.tune_profile == "on" && allow_tune && !tune_key.empty()) {
      bool add = false, mult = false, barrel = false;
      for (auto n : rb.nodes) {
        const auto op = graph_util::type_op_of(n);
        auto a = n.attr(attrs::synth_policy);
        auto p = a.has() ? synth_attr::read(a.get()) : synth_attr::Policy{};
        const auto pinned = [&](std::string_view key) {
          const auto v = synth_attr::get(p, key);
          return !v.empty() && v != "auto";
        };
        add |= auto_adder && !pinned("adder") && (op == Ntype_op::Sum || op == Ntype_op::LT || op == Ntype_op::GT);
        mult |= auto_multiplier && !pinned("multiplier") && op == Ntype_op::Mult;
        barrel |= auto_barrel && !pinned("barrel") && (op == Ntype_op::SHL || op == Ntype_op::SRA);
      }
      std::vector<synth::Blast_options> candidates;
      if (mult) {
        for (auto kind : synth::kMultiplierKinds) {
          auto o = blast_options;
          o.multiplier = kind;
          candidates.push_back(o);
        }
      }
      if (add) {
        for (auto kind : synth::kAdderKinds) {
          auto o = blast_options;
          o.adder = kind;
          o.sum_adder = o.multiplier_adder = o.comparator_adder = kind;
          o.sum_adder_min_width = o.comparator_adder_min_width = 0;
          candidates.push_back(o);
        }
      }
      if (barrel) {
        auto o = blast_options;
        o.reverse_barrel = !o.reverse_barrel;
        candidates.push_back(o);
      }
      // Bounded by counts only (attempts, patience); synth.tune.time_ms was retired 2026-12-02 (load-dependent).
      uint32_t attempts = 0;
      uint32_t rejects = 0;  // consecutive non-improving candidates
      for (const auto& candidate : candidates) {
        if (options.tune_patience != 0 && rejects >= options.tune_patience) {
          break;
        }
        if (attempts++ >= options.tune_attempts) {
          break;
        }
        const auto trial_start = std::chrono::steady_clock::now();
        auto trial_blast = synth::blast_region(rb, candidate, hooks);
        if (trial_blast.status != synth::Region_blast::Status::blasted || !trial_blast.source_state) {
          continue;
        }
        Budget trial_work = work.slice(work.remaining / 4), trial_search{credits};
        trial_search.admission = work.admission;
        auto trial
            = synthesize_stateful_region(trial_blast.lnet, *trial_blast.source_state, synth::State_target::cmos, options.logical, trial_work, trial_search);
        const auto used = trial_work.consumed;
        work.absorb(trial_work);
        const bool keep = trial.region && trial.report.after.total() < selected.report.after.total();
        rejects = keep ? 0 : rejects + 1;
        options.tune_store->history(
            std::format("{{\"region\":{},\"candidate\":{},\"kept\":{},\"native_logic\":{},\"validation\":\"structural\",\"time_ms\":{}}}",
                        synth_attr::quote(rb.module_name), encoded(candidate), keep, trial.report.after.total(),
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - trial_start).count()));
        if (keep) {
          selected = std::move(trial);
          blast = std::move(trial_blast);
          blast_options = candidate;
          credit = trial_search.credit_floor();
          structural = used;
          cached.key.clear();
        }
        if (work.resource_exhausted) {
          fail(Status::search_exhausted, "synthesis tune process admission");
          return;
        }
      }
      if (!candidates.empty()) {
        const auto row = std::format("{{\"options\":{},\"validation\":\"structural\",\"native_logic\":{},\"region\":{},\"score_kind\":\"native_logic\"}}",
                                     encoded(blast_options), selected.report.after.total(), synth_attr::quote(rb.module_name));
        options.tune_store->put(tune_key, row);
        options.tune_store->applied(rb.module_name, row);
        output->tune_keys[rb.module_name] = tune_key;
        if (options.tune_validate == "region" && rb.pre_body && rb.pre_lib) {
          if (!output->proof_library.copy_from(*rb.pre_lib, rb.pre_name)) {
            fail(Status::invalid, "cannot preserve tuning proof reference");
            return;
          }
          output->tune_refs[rb.module_name] = rb.pre_name;
        }
        std::print("[synth.tune] mapper=usyn region={} selected={} native_logic={} validation=structural\n", rb.module_name, encoded(blast_options),
                   selected.report.after.total());
      }
    }
    // P2-C always starts from the freshly validated behavioral expansion, even
    // on a selection-cache hit. Its search is separate from cached selection,
    // but consumes the same design-wide remainder before later regions run.
    std::vector<Literal_rewrite> literal_plan;
    if (!options.literal_stats.empty() || options.literal_extract) {
      const auto line = literal_stats_region(rb, blast, selected.region->selected, options.logical.endpoint,
                                             options.literal_stats.empty() ? nullptr : options.literal_tmap.get(), options.literal_tmap_provider,
                                             options.literal_extract ? &literal_plan : nullptr, options.literal_extract);
      if (!options.literal_stats.empty()) {
        std::ofstream stats(options.literal_stats, std::ios::app);
        stats << line << "\n";
      }
    }
    // The physical choice reads the frozen selection only, so a cache hit and
    // a cold search decide alike; it charges the structural allowance.
    std::optional<Physical_emission> physical;
    if (options.physical) {
      const auto gating = region_hints(rb, blast, *selected.region, fold_hints);
      physical = options.physical(*selected.region, region_input_names(rb, blast, top->get_name()), gating, work);
      if (work.resource_exhausted) {
        fail(Status::search_exhausted, rb.module_name + ": physical selection process admission");
        return;
      }
      if (!physical) {
        fail(Status::invalid, rb.module_name + ": physical selection refused the frozen netlist");
        return;
      }
      for (const auto& node : rb.nodes) {
        if (const auto hint = fold_hints.find(node); hint != fold_hints.end() && !hint->second.gate.is_invalid()) {
          physical->gate_boundaries.push_back(hint->second.gate.get_debug_nid());
        }
      }
      std::sort(physical->gate_boundaries.begin(), physical->gate_boundaries.end());
      physical->gate_boundaries.erase(std::unique(physical->gate_boundaries.begin(), physical->gate_boundaries.end()), physical->gate_boundaries.end());
    }
    Budget cmos_search{options.search_share ? credits - std::min(credits, credit.work) : search_left};
    cmos_search.admission = work.admission;
    cmos_search.admission_interval = work.admission_interval;
    const Cmos_cleanup cleanup{options.logical.residual, &cmos_search, options.sop_tree, options.multi_rep, options.cost_model.get(), options.gate_objective};
    auto emitted = emit_logical_region(rb, blast, *selected.region, work, options.logical.max_nodes,
                                       options.cmos_cleanup || options.sop_tree || options.multi_rep ? &cleanup : nullptr, literal_plan,
                                       physical ? &*physical : nullptr);
    search_left -= std::min(search_left, cmos_search.consumed);
    if (options.literal_extract && !literal_plan.empty()) {
      livehd::diag::info("pass.usyn", "literal-extract", "progress")
          .msg("{}: rebuilt {} next state(s) as literal network (depth {}) + template", rb.module_name, literal_plan.size(), options.literal_extract)
          .emit();
    }

    if (emitted.status != Status::feasible) {
      fail(emitted.status, rb.module_name + ": " + emitted.reason);
      return;
    }
    output->gated_dropped += emitted.dropped_gates;
    // The provider can repartition the logical graph. Keep the original owner without
    // coloring the emitted gates (that would constrain its partitioner).
    if (rb.color > 0) {
      rb.body->get_input_node().attr(attrs::color).set(rb.color);
    }
    if (!mapping_policy.empty()) {
      for (auto node : rb.body->body().nodes()) {
        node.attr(attrs::synth_policy).set(synth_attr::write(mapping_policy));
      }
    }
    if (output->cache.enabled && !reused && !cached.key.empty()) {
      if (!replaces_stored_record(cached, credit)) {
        ++output->cache.kept;  // the missed unbound record is the more general one
      } else if (store_logical_cache(cache_options, cached.key, rb.module_name, *selected.region, selected.report, credit, structural, io)) {
        ++output->cache.stored;
      } else {
        ++output->cache.store_failures;
      }
    }
    if (io.resource_exhausted) {
      work.resource_exhausted = work.exhausted = true;
      fail(Status::search_exhausted, "logical cache publication admission");
      return;
    }
    output->cache.io_work += io.consumed;
    output->regions.push_back({rb.module_name, std::move(*selected.region), std::move(selected.report), reused, std::move(cached.key), credits, credit,
                               structural, std::move(emitted.cmos_cleanup), cmos_search.credit_floor(), std::move(emitted.choices), std::move(physical)});
  };
  const auto partition_admission = [&](std::string_view, uint64_t amount) {
    if (failed) {
      return false;  // stop reconstruction immediately after a failed builder
    }
    if (!amount) {
      work.checkpoint_work = 0;
    }
    if (!work.spend(amount)) {
      fail(Status::search_exhausted, "design partition budget");
      return false;
    }
    return true;
  };
  const bool partitioned = Pass_partition::build_decomposition(prepared->resolve_graphs, &output->library, top->get_name(), false, build, options.flatten,
                                                               options.tune_profile == "on" && options.tune_validate == "region", {}, 1,
                                                               prepared->loops.preserved_defs, prepare_src, partition_admission);
  if (options.fanout_replicate > 0) {
    diag::stat("pass.usyn", "fanout-replicate", "progress")
        .msg(
            "pass.usyn: register replication: {} candidate(s) past max_fanout {}, {} not Q-critical, {} replicated with {} cop(ies) "
            "({} bit(s), {} moved into a reading color)",
            replicated.candidates, options.max_fanout, replicated.not_critical, replicated.registers, replicated.copies, replicated.bits, replicated.crossing)
        .emit();
  }
  if (options.search_share) {
    diag::stat("pass.usyn", "search-share", "progress")
        .msg("pass.usyn: search share over {} source node(s): the regions held {}, {} search credit(s) left", design_nodes, nodes_seen, search_left)
        .emit();
  }
  if (failed) {
    return result;
  }
  if (!partitioned) {
    result.reason = "design partition failed";
    return result;
  }
  const auto io = output->library.find_io(top->get_name());
  output->top = io ? io->get_graph() : nullptr;
  if (!output->top) {
    result.reason = "partition produced no top definition";
    return result;
  }
  result.status = Status::feasible;
  result.design = std::move(output);
  return result;
}

}  // namespace livehd::usyn
