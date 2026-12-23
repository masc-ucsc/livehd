// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The native mapper as providers of the shared synthesis interfaces: the `native`
// technology-mapping provider pass.usyn selects with pass.usyn.tmap=native, and the `native` cone providers.
// Both run the shared region pipeline (synth::Region_driver) over tmap::Tmap_backend.
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <mutex>
#include <ranges>

#include "absl/container/flat_hash_map.h"
#include "color_boundary.hpp"
#include "cone_map.hpp"
#include "decoder_debug.hpp"
#include "design_prepare.hpp"
#include "diag.hpp"
#include "fold_engine.hpp"
#include "host_mem.hpp"
#include "memory_module.hpp"
#include "node_util.hpp"
#include "pass/usyn/usyn_salt.hpp"
#include "pass_partition.hpp"
#include "region_driver.hpp"
#include "sharing_hint.hpp"
#include "synth/bsyn/backseed.hpp"
#include "synth/bsyn/bsyn_salt.hpp"
#include "synth/ware/generator.hpp"
#include "tmap.hpp"
#include "tmap_backend.hpp"
#include "tmap_cache.hpp"
#include "tmap_salt.hpp"

namespace livehd::tmap {
namespace {

// Inspect the pre-blast operators after the CLI, region and source policies
// have been resolved. Recompute this on hits too, without caching timing.
synth::Cone_choice available_choices(const partition::Region_body& rb, const synth::Driver_options& o, bool balanced) {
  synth::Cone_choice choices;
  for (auto n : rb.nodes) {
    const auto op = graph_util::type_op_of(n);
    if (op != Ntype_op::Sum && op != Ntype_op::LT && op != Ntype_op::GT && op != Ntype_op::Mult && op != Ntype_op::SHL && op != Ntype_op::SRA) {
      continue;
    }
    const auto a = n.attr(attrs::synth_policy);
    const auto hints = a.has() ? synth_attr::read(a.get()) : synth_attr::Policy{};
    const auto automatic = [&](std::string_view key) {
      const auto value = synth_attr::get(hints, key);
      return value.empty() || value == "auto";
    };
    if (op == Ntype_op::SHL || op == Ntype_op::SRA) {
      if (o.auto_barrel && automatic("barrel")) {
        for (auto pin : n.inp_sorted_pins()) {
          choices.reverse |= pin.get_port_id() == 1 && !pin.get_driver_pin().is_const();
        }
      }
      continue;
    }
    choices.prefix |= o.auto_adder && automatic("adder");
  }
  choices.clean = balanced && !choices.prefix && !choices.reverse;
  return choices;
}

synth::Tmap_result map_design(const std::shared_ptr<hhds::Graph>& top, const synth::Tmap_options& request) {
  using synth::Tmap_status;
  if (!std::isfinite(request.delay_ps) || request.delay_ps < 0 || request.delay_ps > std::numeric_limits<float>::max()) {
    return {Tmap_status::invalid, {}, "delay target is outside the supported timing range"};
  }
  if (!std::filesystem::is_regular_file(request.library)) {
    return {Tmap_status::invalid, {}, "technology-mapping Liberty file does not exist: " + request.library};
  }
  if (request.admission && !request.admission("prepare")) {
    return {Tmap_status::refused, {}, "caller refused technology-mapping preparation"};
  }
  const std::array roots{top};
  auto prepared = request.seed_state && request.preparation
                      ? request.preparation->prepare(roots, request.seed_unroll, "pass.usyn.tmap", request.seed_specialize, synth::Loop_reassoc::guarded,
                                                     *request.seed_state)
                  : request.seed_state ? synth::prepare_design(roots, request.seed_unroll, "pass.usyn.tmap", nullptr, request.seed_specialize,
                                                               synth::Loop_reassoc::guarded, *request.seed_state)
                                       : synth::prepare_design(roots, false, "pass.usyn.tmap");
  if (!prepared) {
    return {Tmap_status::invalid, {}, "technology-mapping preparation failed"};
  }
  if (request.sharing_fanout) {
    for (const auto& graph : prepared->definitions) {
      const auto hint = synth::preserve_shared_cones(*graph, request.sharing_fanout, request.admission);
      if (!hint.completed) {
        return {Tmap_status::refused, {}, "shared-cone mapping hint admission"};
      }
    }
  }
  // Memories selected for lowering become child modules of registers and decode, mapped like any other definition.
  const auto memory_mode = synth::parse_memory_fold(request.memory);
  if (!memory_mode) {
    return {Tmap_status::invalid, {}, "technology-mapping memory mode must be false|true|auto, got " + request.memory};
  }
  const auto cells = liberty::resolve_dff_cells(request.library, {});
  std::optional<ware::Generator> generator;
  std::vector<synth::Region_qor> generated;
  if (request.ware_direct && !request.prove_seed) {
    std::string why;
    auto technology = shared_match_library(request.library, why, true);
    if (technology) {
      generator.emplace(
          std::move(technology), cells.base,
          (!request.seed_arithmetic.adder || request.ware_over_adder) && !request.seed_arithmetic.block_size.value_or(0) && request.seed_regions.empty(),
          !request.seed_arithmetic.multiplier || request.ware_over_multiplier, ware::Plan(request.ware_plan), &cells, &request);
      if (request.seed_state) {
        generator->extract(*prepared);
      }
    }
  }
  bool register_file = false;
  if (*memory_mode != synth::Memory_fold::Never) {
    // prune_reads as pass.abc does by default (memory_prune_reads): constant-0 enable lanes / address bits enter the
    // module as constants and unread dout bits are cleared, so the mapper drops their write and read-mux logic.
    const auto modules = synth::build_memory_modules(prepared->definitions, *memory_mode, request.memory_max_bits, nullptr, true,
                                                     [&](std::string_view name, const hhds::Node_class& memory, const hhds::Node_class& source) {
                                                       register_file = true;  // a lowered array, not an SRAM macro
                                                       return generator && generator->claim(name, memory, source);
                                                     });
    if (!cells.icg_ladder.empty()
        && !synth::gate_memory_modules(modules, request.memory_gate_min_bits, request.memory_gate_depth, "pass.usyn.tmap", request.admission)) {
      return {Tmap_status::refused, {}, "lowered memory clock gating refused"};
    }
    prepared->resolve_graphs.insert(prepared->resolve_graphs.end(), modules.begin(), modules.end());
  }
  auto output = std::make_unique<synth::Mapped_design>();
  Backend_options options;
  options.library = request.library;
  options.delay = request.delay_ps > 0 ? std::format("{}", std::max(1.0, request.delay_ps)) : "";
  // A feedback run hands its choice credits from region to region, in partition order.
  const unsigned threads = request.feedback || request.choices.limit || request.prove_seed ? 1 : std::max(1u, request.threads);
  std::mutex admission_mutex;
  options.admission = request.admission;
  if (request.admission && threads > 1) {
    options.admission = [&](std::string_view stage) {
      const std::lock_guard guard(admission_mutex);
      return request.admission(stage);
    };
  }
  options.threads = threads;
  options.ware_trials = false;
  options.memory_fold = *memory_mode;
  options.memory_max_bits = request.memory_max_bits;
  options.large_ge = 0;
  options.max_fanout = request.max_fanout;
  options.post_fanout = request.post_trees ? request.max_fanout : 0;
  options.virtual_data = request.virtual_data;
  options.post_cap_only = request.post_cap_only;
  options.primary_input_trees = request.input_trees;
  options.icg_fanout = request.icg_fanout;
  options.input_clock_min = request.input_clock_min;
  options.port_bypass = request.port_bypass;
  options.drop_init = request.drop_init;
  options.derived_clock = request.derived_clock;
  options.reg_margin = request.reg_margin;
  options.physical = request.physical;
  options.timing_window_percent = request.timing_window_percent;
  options.cut_limit = request.cut_limit;
  options.depth_max = request.depth_max;
  options.feedback = request.feedback;
  options.depth_protect = request.depth_protect;
  options.choices = request.choices;
  options.adaptive_cuts = request.adaptive_cuts;
  options.wire_cost = request.wire_cost;
  options.block_wire = request.block_wire;
  options.aig_mapper = request.aig_mapper;
  options.backsynth_seed = request.backsynth_seed;
  options.backsynth_topology = request.backsynth_topology;
  options.backsynth_prefix = request.seed_prefix;
  options.prove_seed = request.prove_seed;
  const auto* plan = request.cone_plan.get();
  if (request.seed_state) {
    const auto& arith = request.seed_arithmetic;
    options.auto_adder = !arith.adder;
    options.adder = arith.adder.value_or(options.adder);
    options.auto_multiplier = !arith.multiplier;
    options.multiplier = arith.multiplier.value_or(synth::arith::Mult_kind::dadda);
    options.sum_min_width = request.seed_sum_min_width;
    options.auto_barrel = !arith.reverse_barrel;
    options.reverse_barrel = arith.reverse_barrel.value_or(options.reverse_barrel);
    options.block_size = arith.block_size.value_or(options.block_size);
  }
  if (!request.aig_mapper && request.backsynth_seed != "off") {
    output->backsynth_seeds = std::make_shared<synth::Backsynth_seeds>();
    options.backsynth_seeds = output->backsynth_seeds;
  }
  options.peephole = request.peephole;
  // The ABC provider's physical tail (boundary re-size, slack-to-area re-map, GIA `pre` steps) has no native
  // counterpart yet: sizing against the boundary is step 6 of the plan. Those request fields are not read.
  options.region_hook_recipe
      = std::format("native-tmap-v1/sharing-{}/{}{}{}{}{}", request.sharing_fanout, Tmap_backend::recipe(options), request.port_bypass ? "|port_bypass=1" : "",
                    request.drop_init ? "|drop_init=1" : "", request.derived_clock ? "|derived_clock=1" : "",
                    *memory_mode != synth::Memory_fold::Never ? std::format("|memory={}/{}", request.memory, request.memory_max_bits) : std::string{});
  if (generator) {
    options.region_hook_recipe += "|ware-direct-v1";
  }
  if (request.virtual_data) {
    options.region_hook_recipe += "|virtual-data";
  }
  if (options.backsynth_seeds || options.aig_mapper) {
    auto recipe = std::format("{}|{}|{}|{}/{}/{}|{}|{}|{}|{}", options.region_hook_recipe, request.backsynth_seed, static_cast<unsigned>(request.seed_flatten),
                              request.seed_unroll, request.seed_specialize, request.max_fanout, request.input_trees, request.post_cap_only, request.icg_fanout,
                              request.reg_margin);
    recipe += synth::decoder_recipe();
    if (request.backsynth_topology != "xag") {
      recipe += "|topology=" + request.backsynth_topology;
    }
    if (request.seed_prefix) {
      recipe += "|chains=prefix";
    }
    if (request.seed_state) {
      recipe += std::format("|carry={}", request.seed_sum_min_width);
      recipe += std::format("|arith={}/{}/{}/{}", options.auto_adder ? -1 : static_cast<int>(options.adder),
                            options.auto_multiplier ? -1 : static_cast<int>(options.multiplier),
                            options.auto_barrel ? -1 : static_cast<int>(options.reverse_barrel), options.block_size);
    }
    if (options.aig_mapper) {
      options.region_hook_recipe += std::format("|aig={}/{}/{}/{}", bsyn::kBsynSrcSalt, usyn::kUsynSrcSalt, options.aig_mapper->salt, recipe);
    } else {
      options.backsynth_seeds->recipe = std::move(recipe);
    }
  }
  // The caller's network is mapped as it stands: no restructuring before the cover.
  options.region_hook = [](const synth::Lnet& net, const synth::Region_ctx&) {
    synth::Region_rewrite result;
    result.map = synth::Region_rewrite::Map::tmap;
    result.logic = net;
    return result;
  };
  std::unique_ptr<synth::Tmap_cache> cache, changed;
  // Store the mapped body BEFORE any backward edits. The region driver
  // validates its binding evidence before stitching the body into a new
  // hierarchy. A missing or corrupt binding remaps just this region.
  // A plan that names no cache uses the caller's. One over a borrowed cache keeps its changed regions apart.
  const bool borrowed = plan && !plan->cache_directory.empty();
  const auto& cache_directory = borrowed ? plan->cache_directory : request.cache_directory;
  output->cache_enabled = !cache_directory.empty();
  if (output->cache_enabled) {
    if (auto seeds = options.backsynth_seeds) {
      options.cache_numeric_ports = true;
      options.region_hook_recipe += std::format("|bsyn={}/{}/{}/{}", bsyn::kBsynSrcSalt, usyn::kUsynSrcSalt, seeds->recipe, options.prove_seed);
      options.evidence_valid = [](std::string_view, std::string_view bytes) { return bool(bsyn::Backseed::restore(bytes)); };
      options.evidence_replay = [seeds](std::string_view module, std::string_view, std::string_view bytes) {
        auto seed = bsyn::Backseed::restore(bytes);
        std::lock_guard guard(seeds->mutex);
        seeds->regions.insert_or_assign(std::string(module), std::move(seed));
      };
    }
    const auto salt = synth::Region_cache::make_salt(livehd::fold_salt_mix(kTmapSrcSalt), options.library, options.map_register, options.memory_fold,
                                                     options.memory_max_bits,
                                                     liberty::dff_selection_descriptor(cells, options.dff_cell) + "|" + options.region_hook_recipe);
    // Beside the ABC provider's regions, not over them: one workdir can alternate providers and keep both warm.
    cache = std::make_unique<synth::Tmap_cache>(cache_directory
                                                    + (options.aig_mapper        ? "/aig"
                                                       : options.backsynth_seeds ? "/bsyn"
                                                                                 : "/native"),
                                                salt, livehd::cost::configured_budget_bytes(), request.admission);
    output->cache_invalid = cache->invalid();
    if (cache->refused()) {
      return {Tmap_status::refused, {}, "caller refused mapping cache admission"};
    }
    if (borrowed && !request.cache_directory.empty()) {
      changed = std::make_unique<synth::Tmap_cache>(request.cache_directory + (options.aig_mapper ? "/aig" : "/bsyn"), salt,
                                                    livehd::cost::configured_budget_bytes(), request.admission);
      output->cache_invalid += changed->invalid();
      if (changed->refused()) {
        return {Tmap_status::refused, {}, "caller refused cone cache admission"};
      }
    }
  }
  if (auto seeds = options.backsynth_seeds; (seeds || (options.aig_mapper && plan)) && request.seed_state) {
    if (seeds) {
      seeds->available.cache_directory = cache_directory;
      seeds->available.register_file = register_file;
    }
    // Keep the original cache salt above. Only a changed region gets a
    // different recipe, and this speculative view never replaces the baseline.
    options.configure_region = [&, seeds](const partition::Region_body& rb, synth::Driver_options& o) {
      if (!plan) {
        seeds->available.regions.emplace(rb.module_name, available_choices(rb, o, request.backsynth_seed == "balanced"));
        return;
      }
      const auto at = plan->regions.find(rb.module_name);
      if (at == plan->regions.end()) {
        return;
      }
      const auto& choice = at->second;
      if (choice.price > 0) {
        o.form_price = choice.price;
        o.settled_form = choice.form;
        o.clean_form = request.backsynth_seed == "balanced";
        o.adder_forms = choice.prefix && o.auto_adder;
        o.barrel_forms = choice.reverse && o.auto_barrel;
      }
      if (choice.prefix && o.auto_adder && !(choice.price > 0)) {
        o.auto_adder = false;
        o.adder = synth::arith::Adder_kind::prefix;
      }
      if (choice.reverse && o.auto_barrel && !(choice.price > 0)) {
        o.auto_barrel = false;
        o.reverse_barrel = true;
      }
      o.clean_seed = choice.clean && !(choice.price > 0);
      o.split_late = choice.split_late;
      o.late_inputs = choice.late;
      o.late_target = choice.target;
      if (choice.target > 0) {
        o.due_outputs = choice.due;
      }
      // Only this region's recipe. The choices are not part of the design's journal key (seeds->recipe): they follow
      // the critical path, and one changed color would drop the edits and slacks of every other. Replay compares the
      // structure of each edited region instead.
      o.region_hook_recipe += std::format("|cone={}/{}/{}", choice.prefix, choice.reverse, choice.clean);
      if (choice.price > 0) {
        o.region_hook_recipe += std::format("|forms={}", choice.price);
        if (choice.form) {
          o.region_hook_recipe += std::format("|form={}", *choice.form);
        }
      }
      if (choice.split_late) {
        o.region_hook_recipe += "|split_late";
      }
      if (choice.target > 0) {
        o.region_hook_recipe += std::format("|target={}", choice.target);
      }
      for (const auto& [name, units] : choice.late) {
        o.region_hook_recipe += std::format("|late={}:{}", name, units);
      }
      for (const auto& [name, units] : o.due_outputs) {
        o.region_hook_recipe += std::format("|due={}:{}", name, units);
      }
    };
  }
  synth::Region_driver mapper{options, std::make_unique<Tmap_backend>(options)};
  mapper.set_outlib(&output->library);
  mapper.set_dff_cells(cells);
  mapper.set_incr(cache ? cache->regions() : nullptr);
  mapper.set_region_opts(request.seed_regions);
  mapper.prepare_region_opts(prepared->resolve_graphs);
  if (borrowed && cache) {
    // The baseline is a read-only source, only the modified definitions own a trial cache.
    mapper.set_incr_of([&](const std::string& module) {
      auto* view = plan->regions.contains(module) ? changed.get() : cache.get();
      return view ? view->regions() : nullptr;
    });
  }
  bool failed = false;
  bool refused = false;
  const auto build_all = [&](std::span<const partition::Region_body> regions) {
    std::vector<partition::Region_body> left;
    left.reserve(regions.size());
    for (const auto& rb : regions) {
      if (failed) {
        return;
      }
      if (options.admission && !options.admission("region")) {
        failed = refused = true;
        return;
      }
      if (!generator || !generator->build(rb, generated)) {
        left.push_back(rb);
      }
    }
    mapper.map_regions(left);
    failed = mapper.admission_refusal() || diag::sink().has_halting_errors();
  };
  const auto build = [&](const partition::Region_body& rb) { build_all(std::span<const partition::Region_body>(&rb, 1)); };
  std::function<void(hhds::Graph*)> prepare_src;
  if (request.seed_state && request.seed_boundary_bits) {
    prepare_src = [](hhds::Graph* source) { (void)synth::trim_color_boundaries(source); };
  }
  const bool partitioned = Pass_partition::build_decomposition(prepared->resolve_graphs, &output->library, top->get_name(), false, build,
                                                               request.seed_state ? request.seed_flatten : partition::Flatten_mode::off, mapper.incremental(),
                                                               threads > 1 ? partition::Body_batch_builder{build_all} : partition::Body_batch_builder{},
                                                               64 * size_t{threads}, prepared->loops.preserved_defs, prepare_src);
  mapper.stop();
  if (refused) {
    return {Tmap_status::refused, {}, "caller refused technology-mapping region"};
  }
  if (const auto* reason = mapper.admission_refusal()) {
    return {Tmap_status::refused, {}, *reason};
  }
  if (!partitioned || failed) {
    return {Tmap_status::invalid, {}, "technology mapping failed"};
  }
  const auto io = output->library.find_io(top->get_name());
  output->top = io ? io->get_graph() : nullptr;
  if (!output->top) {
    return {Tmap_status::invalid, {}, "technology mapping produced no top definition"};
  }
  if (generator) {
    if (auto missing = generator->unbound(output->library); !missing.empty()) {
      return {Tmap_status::refused, {}, "unbound generated memory region " + missing};
    }
  }
  if (output->backsynth_seeds) {
    // Every block built under "auto" already is its fastest form: asking for "fastest" would repeat the cover.
    const auto is_auto = [](const auto& q) { return q.ware_auto; };
    output->backsynth_seeds->ware_already_fastest
        = std::ranges::any_of(generated, is_auto) && std::ranges::all_of(generated, [](const auto& q) { return !q.ware_auto || q.ware_already_fastest; });
  }
  output->regions = mapper.qor();
  output->regions.insert(output->regions.end(), generated.begin(), generated.end());
  output->delay_ps
      = request.delay_ps > 0 && std::all_of(output->regions.begin(), output->regions.end(), [](const auto& row) { return row.delay <= 0 || row.delay_ps; });
  if (auto* writable = borrowed ? changed.get() : cache.get()) {
    output->cache_store_failed = !writable->save();
    if (writable->refused()) {
      return {Tmap_status::refused, {}, "caller refused mapping cache publication"};
    }
  }
  return {Tmap_status::mapped, std::move(output), {}};
}

// What a cone provider accepts and how it maps: a critical cone is small and mapped for delay alone, a whole
// color has no size limit and the area recovery of ordinary mapping (the ABC providers' profiles).
struct Cut_profile {
  size_t inputs, outputs, nodes;
  bool area_recovery;
  const char* module;
};
std::optional<synth::Cone_mapping> map_cut(const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& liberty,
                                           const Cut_profile& profile) {
  if (logic.inputs().size() > profile.inputs || logic.outputs().empty() || logic.outputs().size() > profile.outputs || logic.size() > profile.nodes
      || !logic.latches().empty() || boundary.inputs.size() != logic.inputs().size() || boundary.outputs.size() != logic.outputs().size()
      || !std::isfinite(boundary.budget_ps) || boundary.budget_ps <= 0 || boundary.budget_ps > std::numeric_limits<float>::max()) {
    return {};
  }
  for (const auto& in : boundary.inputs) {
    if (!std::isfinite(in.arrival_ps) || in.arrival_ps < 0 || !std::isfinite(in.slew_ps) || in.slew_ps < 0) {
      return {};
    }
  }
  for (const auto& out : boundary.outputs) {
    if (!std::isfinite(out.required_ps) || !std::isfinite(out.load_ff) || out.load_ff < 0) {
      return {};
    }
  }
  Backend_options options;
  options.library = liberty;
  options.map_register = false;
  options.depth_max = boundary.depth_max;
  options.depth_protect = boundary.protect;
  options.adaptive_cuts = boundary.adaptive_cuts;
  options.choices = boundary.choices;
  if (!profile.area_recovery) {
    options.flow_rounds = options.exact_rounds = 0;
  }
  partition::Region_body body;
  body.module_name = profile.module;
  synth::Region_ctx ctx(body, options);
  ctx.timing_requested = true;
  ctx.budget = static_cast<float>(boundary.budget_ps);
  ctx.input_ge = logic.size();
  ctx.physical_boundary = &boundary;
  // The footprint is the whole lhd process: admit on the growth since this cone started.
  const uint64_t entry_bytes = cost::process_footprint_bytes();
  ctx.admission = [&](std::string_view) {
    const auto now = cost::process_footprint_bytes();
    return now <= entry_bytes || now - entry_bytes < (uint64_t{12} << 30U);
  };
  ctx.fits = [&](uint64_t, size_t, size_t) { return ctx.admission("memory"); };
  // A cone is an optional trial: on a failure the caller keeps the original cone, so retract what the trial reported.
  auto& sink = livehd::diag::sink();
  const auto mark = sink.mark();
  try {
    Tmap_backend backend(options);
    (void)backend.plan(ctx);
    if (backend.start(ctx) == synth::Region_backend::Start::failed) {
      sink.rollback(mark);
      return {};
    }
    synth::Region_blast blast;
    blast.lnet = logic;
    blast.blast_total = logic.size();
    synth::Region_qor qor;
    auto mapped = backend.map(ctx, blast, {}, qor);
    if (!mapped) {
      sink.rollback(mark);
      return {};
    }
    return synth::Cone_mapping{std::move(*mapped), backend.cells()};
  } catch (const std::exception& e) {
    sink.rollback(mark);
    livehd::diag::warn("pass.tmap", "cone-discarded", "internal").msg("{} left unmapped: {}", profile.module, e.what()).emit();
    return {};
  }
}

[[maybe_unused]] const bool registered
    = synth::register_tmap_provider("native", map_design)
      && synth::register_cone_provider("native",
                                       [](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& liberty) {
                                         return map_cut(logic, boundary, liberty, {12, 8, 128, false, "placed_critical_cone"});
                                       })
      // The same cone with the area recovery of ordinary mapping: the candidate that fits when the design may not grow.
      && synth::register_cone_provider("native.area",
                                       [](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& liberty) {
                                         return map_cut(logic, boundary, liberty, {12, 8, 128, true, "placed_cone_area"});
                                       })
      && synth::register_cone_provider("native.color",
                                       [](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& liberty) {
                                         const auto none = std::numeric_limits<size_t>::max();
                                         return map_cut(logic, boundary, liberty, {none, none, none, true, "placed_color"});
                                       })
      && synth::register_cone_provider("native.color.delay", [](const synth::Lnet& logic, const synth::Cone_boundary& boundary, const std::string& liberty) {
           const auto none = std::numeric_limits<size_t>::max();
           return map_cut(logic, boundary, liberty, {none, none, none, false, "placed_color_delay"});
         });
}  // namespace

}  // namespace livehd::tmap
