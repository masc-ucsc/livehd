// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The two uses of the native mapper: map_design() for BSYN, and the `native` cone providers of the placement. Both run
// the shared region pipeline (synth::Region_driver) over tmap::Tmap_backend.
#include "tmap_provider.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <mutex>
#include <ranges>
#include <tuple>

#include "absl/container/flat_hash_map.h"
#include "color_boundary.hpp"
#include "cone_map.hpp"
#include "design_prepare.hpp"
#include "diag.hpp"
#include "fold_engine.hpp"
#include "host_mem.hpp"
#include "memory_module.hpp"
#include "node_util.hpp"
#include "pass_partition.hpp"
#include "region_driver.hpp"
#include "sharing_hint.hpp"
#include "synth/bsyn/backseed.hpp"
#include "synth/bsyn/bsyn_salt.hpp"
#include "synth/ware/generator.hpp"
#include "synth/xag/xag_salt.hpp"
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

bool same_ports(const std::vector<hhds::GraphIO::DeclaredIoPin>& left, const std::vector<hhds::GraphIO::DeclaredIoPin>& right) {
  const auto keys = [](const auto& ports) {
    std::vector<std::tuple<std::string, hhds::Port_id, uint32_t, bool, bool>> result;
    result.reserve(ports.size());
    for (const auto& port : ports) {
      result.emplace_back(port.name, port.port_id, port.bits, port.unsign, port.loop_break);
    }
    std::ranges::sort(result);
    return result;
  };
  return left.size() == right.size() && keys(left) == keys(right);
}

bool valid_margin(std::string_view text) {
  double margin = 0;
  const auto* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, margin);
  return text == "auto" || (parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(margin) && margin >= 0);
}

synth::Tmap_result map_prepared(const std::shared_ptr<hhds::Graph>& top, const synth::Tmap_options& request) {
  using synth::Tmap_status;
  if (!std::filesystem::is_regular_file(request.library)) {
    return {Tmap_status::invalid, {}, "technology-mapping Liberty file does not exist: " + request.library};
  }
  if (request.admission && !request.admission("prepare")) {
    return {Tmap_status::refused, {}, "caller refused technology-mapping preparation"};
  }
  const std::array roots{top};
  const auto state = request.seed_state ? *request.seed_state : synth::State_options{};
  auto prepared = request.preparation
                      ? request.preparation->prepare(roots, request.seed_unroll, "pass.bsyn", request.seed_specialize, synth::Loop_reassoc::guarded, state)
                      : synth::prepare_design(roots, request.seed_unroll, "pass.bsyn", nullptr, request.seed_specialize, synth::Loop_reassoc::guarded, state);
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
  const auto* gates = request.ware_env.wire ? request.ware_env.wire->physical_icgs.get() : nullptr;
  const auto cells = liberty::resolve_dff_cells(request.library, {}, gates);
  Backend_options options;
  options.missing_icg_lef = gates && gates->empty();
  options.library = request.library;
  if (request.ware_env.wire) {
    options.lef_clock_buffers = request.ware_env.wire->clock_buffers;
  }
  std::optional<ware::Generator> generator;
  std::vector<synth::Region_qor> generated;
  if (request.ware_direct && !request.prove_seed) {
    std::string why;
    auto technology = shared_match_library(request.library, why, true, options.lef_clock_buffers);
    if (technology) {
      generator.emplace(
          std::move(technology), cells.base,
          (!request.seed_arithmetic.adder || request.ware_over_adder) && !request.seed_arithmetic.block_size.value_or(0) && request.seed_regions.empty(),
          !request.seed_arithmetic.multiplier || request.ware_over_multiplier, ware::Plan(request.ware_plan), &cells, &request);
      generator->extract(*prepared);
    }
  }
  bool register_file = false;
  if (*memory_mode != synth::Memory_fold::Never) {
    // Constant-0 enable lanes / address bits enter the
    // module as constants and unread dout bits are cleared, so the mapper drops their write and read-mux logic.
    const auto modules = synth::build_memory_modules(
        prepared->definitions, *memory_mode, request.memory_max_bits, request.drop_init, nullptr,
        [&](std::string_view name, const hhds::Node_class& memory, const hhds::Node_class& source) {
          register_file = true;  // a lowered array, not an SRAM macro
          return generator && generator->claim(name, memory, source);
        },
        request.preparation ? &request.preparation->memories : nullptr);
    prepared->resolve_graphs.insert(prepared->resolve_graphs.end(), modules.begin(), modules.end());
    if (state.state_sweep && !modules.empty()) {
      synth::sweep_lowered_memories(prepared->resolve_graphs, top->get_name(), "pass.bsyn");
    }
    if (!cells.icg_ladder.empty()
        && !synth::gate_memory_modules(modules, request.memory_gate_min_bits, request.memory_gate_depth, "pass.bsyn", request.admission)) {
      return {Tmap_status::refused, {}, "lowered memory clock gating refused"};
    }
  }
  auto output = std::make_unique<synth::Mapped_design>();
  options.delay = request.delay_ps > 0 ? std::format("{}", std::max(1.0, request.delay_ps)) : "";
  const unsigned threads = request.feedback || request.prove_seed ? 1 : std::max(1u, request.threads);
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
  options.trees = {.wire = request.ware_env.wire, .area_um2 = request.ware_env.area_scale};
  options.primary_input_trees = request.input_trees;
  options.icg_fanout = request.icg_fanout;
  options.input_clock_min = request.input_clock_min;
  options.port_bypass = request.port_bypass;
  options.drop_init = request.drop_init;
  options.derived_clock = request.derived_clock;
  options.reg_margin_percent = request.reg_margin_percent;
  options.physical = request.physical;
  options.timing_window_percent = request.timing_window_percent;
  options.cut_limit = request.cut_limit;
  options.depth_max = request.depth_max;
  options.feedback = request.feedback;
  options.depth_protect = request.depth_protect;
  options.adaptive_cuts = request.adaptive_cuts;
  options.wire_cost = request.wire_cost;
  options.color_wire = request.color_wire;
  options.backsynth_seed = request.backsynth_seed;
  options.backsynth_topology = request.backsynth_topology;
  options.rewritten_forms = request.backsynth_topology == "rewritten";
  options.compact_form = request.backsynth_seed == "balanced";
  options.backsynth_prefix = request.seed_prefix;
  options.prove_seed = request.prove_seed;
  const auto* plan = request.cone_plan.get();
  const auto& arith = request.seed_arithmetic;
  options.auto_adder = !arith.adder;
  options.adder = arith.adder.value_or(options.adder);
  options.auto_multiplier = !arith.multiplier;
  options.multiplier = arith.multiplier.value_or(synth::arith::Mult_kind::dadda);
  options.sum_min_width = request.seed_sum_min_width;
  options.auto_barrel = !arith.reverse_barrel;
  options.reverse_barrel = arith.reverse_barrel.value_or(options.reverse_barrel);
  options.block_size = arith.block_size.value_or(options.block_size);
  const auto seeds = std::make_shared<synth::Backsynth_seeds>();
  output->backsynth_seeds = seeds;
  options.backsynth_seeds = seeds;
  options.peephole = request.peephole;
  options.backend_recipe
      = std::format("native-tmap-v1/sharing-{}/{}{}{}{}{}", request.sharing_fanout, Tmap_backend::recipe(options), request.port_bypass ? "|port_bypass=1" : "",
                    request.drop_init ? "|drop_init=1" : "", request.derived_clock ? "|derived_clock=1" : "",
                    *memory_mode != synth::Memory_fold::Never ? std::format("|memory={}/{}", request.memory, request.memory_max_bits) : std::string{});
  if (generator) {
    options.backend_recipe += "|ware-direct-v1";
  }
  if (request.virtual_data) {
    options.backend_recipe += "|virtual-data";
  }
  if (const auto& wire = options.trees.wire; wire && options.post_fanout) {
    options.backend_recipe
        += std::format("|tree-wire={}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}", wire->cap_ff_um, wire->res_ohm_um, wire->way_ohm, wire->turn_ohm, wire->access_um,
                       wire->turn_length, wire->sharing.pins, wire->sharing.metal, wire->utilization, wire->color, options.trees.area_um2);
    for (const auto& [readers, um] : wire->fanout_um) {
      options.backend_recipe += std::format("/{}:{}", readers, um);
    }
    if (!wire->fanout_um.empty()) {
      options.backend_recipe += std::format("/{}", wire->slope_um);
    }
  }
  {
    auto recipe = std::format("{}|{}|{}|{}/{}/{}|{}|{}|{}|{}", options.backend_recipe, request.backsynth_seed, static_cast<unsigned>(request.seed_flatten),
                              request.seed_unroll, request.seed_specialize, request.max_fanout, request.input_trees, request.post_cap_only, request.icg_fanout,
                              request.reg_margin_percent);
    if (request.backsynth_topology != "xag") {
      recipe += "|topology=" + request.backsynth_topology;
    }
    if (request.seed_prefix) {
      recipe += "|chains=prefix";
    }
    if (options.missing_icg_lef) {
      recipe += "|missing-icg-lef";
    }
    for (const auto& gate : cells.icg_ladder) {
      recipe += std::format("|icg={}:{}", gate.name.size(), gate.name);
    }
    for (const auto& name : options.lef_clock_buffers) {
      recipe += std::format("|clkbuf={}:{}", name.size(), name);
    }
    recipe += std::format("|carry={}", request.seed_sum_min_width);
    recipe += std::format("|arith={}/{}/{}/{}", options.auto_adder ? -1 : static_cast<int>(options.adder),
                          options.auto_multiplier ? -1 : static_cast<int>(options.multiplier),
                          options.auto_barrel ? -1 : static_cast<int>(options.reverse_barrel), options.block_size);
    seeds->recipe = std::move(recipe);
  }
  options.capture_state = true;
  std::unique_ptr<synth::Tmap_cache> cache, changed;
  // Store the mapped body BEFORE any backward edits. The region driver
  // validates its binding evidence before stitching the body into a new
  // hierarchy. A missing or corrupt binding remaps just this region.
  // A plan that names no cache uses the caller's. One over a borrowed cache keeps its changed regions apart.
  const bool borrowed = plan && !plan->cache_directory.empty();
  const auto& cache_directory = borrowed ? plan->cache_directory : request.cache_directory;
  output->cache_enabled = !cache_directory.empty();
  if (output->cache_enabled) {
    options.cache_numeric_ports = true;
    options.backend_recipe += std::format("|bsyn={}/{}/{}/{}", bsyn::kBsynSrcSalt, xag::kXagSrcSalt, seeds->recipe, options.prove_seed);
    options.evidence_open = [](std::string_view bytes) { return std::shared_ptr<const bsyn::Backseed>(bsyn::Backseed::restore(bytes)); };
    options.evidence_replay = [seeds](std::string_view module, std::shared_ptr<const void> opened) {
      std::lock_guard guard(seeds->mutex);
      seeds->regions.insert_or_assign(std::string(module), std::static_pointer_cast<const bsyn::Backseed>(std::move(opened)));
    };
    const auto salt
        = synth::Region_cache::make_salt(livehd::fold_salt_mix(kTmapSrcSalt), options.library, options.map_register, options.memory_fold,
                                         options.memory_max_bits, liberty::dff_selection_descriptor(cells, options.dff_cell) + "|" + options.backend_recipe);
    cache = std::make_unique<synth::Tmap_cache>(cache_directory, salt, livehd::cost::configured_budget_bytes(), request.admission, threads);
    output->cache_invalid = cache->invalid();
    if (cache->refused()) {
      return {Tmap_status::refused, {}, "caller refused mapping cache admission"};
    }
    if (borrowed && !request.cache_directory.empty()) {
      changed = std::make_unique<synth::Tmap_cache>(request.cache_directory, salt, livehd::cost::configured_budget_bytes(), request.admission, threads);
      output->cache_invalid += changed->invalid();
      if (changed->refused()) {
        return {Tmap_status::refused, {}, "caller refused cone cache admission"};
      }
    }
  }
  seeds->available.cache_directory = cache_directory;
  seeds->available.register_file = register_file;
  seeds->available.rest = plan ? plan->rest : nullptr;
  // Keep the original cache salt above. Only a changed region gets a
  // different recipe, and this speculative view never replaces the baseline.
  options.configure_region = [&, seeds](const partition::Region_body& rb, synth::Driver_options& o) {
    const bool balanced = request.backsynth_seed == "balanced";
    const auto available = available_choices(rb, o, balanced);
    o.ripple_form = balanced && available.prefix;
    o.reverse_form = balanced && available.reverse;
    if (!plan || plan->regions.empty()) {
      seeds->available.regions.emplace(rb.module_name, available);
    }
    const auto source_pin = [](const hhds::Pin_class& pin) {
      return synth::Source_pin{static_cast<uint64_t>(pin.get_master_node().get_debug_nid()), static_cast<uint32_t>(pin.get_port_id())};
    };
    const auto each_port = [&](const auto& ports, const auto& visit) {
      for (const auto& port : ports) {
        if (!port.src_driver.is_invalid() && !port.src_driver.is_const()) {
          visit(port, source_pin(port.src_driver));
        }
      }
    };
    synth::Backsynth_seeds::Place place{std::string(rb.src->get_name()), rb.color, {}};
    for (const auto* ports : {&rb.inputs, &rb.outputs}) {
      each_port(*ports, [&](const auto& port, const auto& driver) {
        place.drivers.emplace(port.name, driver);
        const auto op = graph_util::type_op_of(port.src_driver.get_master_node());
        if (ports == &rb.inputs) {
          place.reads.emplace(driver, std::max(1, port.bits));
        } else if (op != Ntype_op::Flop && op != Ntype_op::Latch && op != Ntype_op::Fflop) {
          place.writes.emplace(driver, std::max(1, port.bits));
        }
      });
    }
    // The pins of a memory have times too, although they are no ports. An input can have the number of an output.
    using Named_pins = std::vector<std::pair<std::string, synth::Source_pin>>;
    Named_pins read, written;
    for (const auto& node : rb.nodes) {
      if (graph_util::type_op_of(node) != Ntype_op::Memory || !graph_util::has_name(node)) {
        continue;
      }
      const auto id = static_cast<uint64_t>(node.get_debug_nid());
      const auto add = [&](Named_pins& pins, hhds::Port_id at, bool input) {
        const auto port = static_cast<uint32_t>(at);
        pins.emplace_back(synth::memory_port(node, port, input), synth::Source_pin{id, input ? port | uint32_t{1} << 31U : port});
      };
      for (const auto& pin : node.out_sorted_pins()) {
        add(read, pin.get_port_id(), false);
      }
      for (const auto& pin : node.inp_sorted_pins()) {
        add(written, pin.get_port_id(), true);
      }
    }
    place.drivers.insert(read.begin(), read.end());
    place.drivers.insert(written.begin(), written.end());
    const auto* request_of = plan ? plan->find(rb.module_name) : nullptr;
    synth::Cone_choice joined;
    if (plan && plan->rest) {
      const auto& groups = plan->rest->groups;
      const auto group
          = std::ranges::find_if(groups, [&](const auto& g) { return g.definition == place.definition && std::ranges::contains(g.colors, rb.color); });
      if (group != groups.end() && !request_of) {
        joined = available;
        joined.target = group->target;
        joined.price = group->price;
        const auto take = [&](const auto& ports, const Named_pins& pins, const auto& from, auto& into) {
          each_port(ports, [&](const auto& port, const auto& driver) {
            for (int bit = 0; bit < std::max(1, port.bits); ++bit) {
              if (const auto at = from.find({driver, bit}); at != from.end()) {
                into.insert_or_assign(port.bits <= 1 ? port.name : std::format("{}[{}]", port.name, bit), at->second);
              }
            }
          });
          for (const auto& [name, pin] : pins) {
            for (auto at = from.lower_bound({pin, 0}); at != from.end() && at->first.first == pin; ++at) {
              into.insert_or_assign(std::format("{}[{}]", name, at->first.second), at->second);
            }
          }
        };
        take(rb.inputs, read, group->late, joined.late);
        take(rb.outputs, written, group->due, joined.due);
        joined.due.insert(group->registers.begin(), group->registers.end());
        request_of = &joined;
      }
    }
    seeds->places.insert_or_assign(rb.module_name, std::move(place));
    if (!request_of) {
      return;
    }
    const auto& choice = *request_of;
    if (choice.budget > 0) {
      o.delay = std::format("{}", std::max(1.0, choice.budget));  // as options.delay, which is part of the recipe
    }
    o.settled_form = choice.form;
    o.spare_outputs = choice.spare;
    if (choice.price > 0) {
      o.form_price = choice.price;
      o.clean_form = balanced;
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
    o.backend_recipe += std::format("|cone={}/{}/{}", choice.prefix, choice.reverse, choice.clean);
    if (choice.price > 0) {
      o.backend_recipe += std::format("|forms={}", choice.price);
    }
    if (choice.form) {
      o.backend_recipe += std::format("|form={}", *choice.form);
    }
    if (choice.split_late) {
      o.backend_recipe += "|split_late";
    }
    if (choice.target > 0) {
      o.backend_recipe += std::format("|target={}", choice.target);
    }
    for (const auto& [name, units] : choice.late) {
      o.backend_recipe += std::format("|late={}:{}", name, units);
    }
    for (const auto& [name, units] : o.due_outputs) {
      o.backend_recipe += std::format("|due={}:{}", name, units);
    }
    for (const auto& [name, time] : choice.spare) {
      o.backend_recipe += std::format("|spare={}:{}", name, time);
    }
  };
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
  if (request.seed_boundary_bits) {
    prepare_src = [](hhds::Graph* source) { (void)synth::trim_color_boundaries(source); };
  }
  if (plan && plan->rest && !plan->rest->groups.empty()) {
    prepare_src = [plan, trim = std::move(prepare_src)](hhds::Graph* source) {
      // With the original colors: the times of the ports were measured on that source.
      if (trim) {
        trim(source);
      }
      std::map<int, int> into;
      for (const auto& group : plan->rest->groups) {
        if (group.definition == source->get_name()) {
          const auto first = *std::ranges::find_if(group.colors, [](int color) { return color != 0; });
          for (const auto color : group.colors) {
            into.emplace(color, first);
          }
        }
      }
      for (auto node : source->body().nodes()) {
        if (const auto at = into.find(graph_util::color_of(node)); at != into.end() && !graph_util::is_builtin_node(node)) {
          graph_util::set_color(node, at->second);
        }
      }
    };
  }
  const bool partitioned
      = Pass_partition::build_decomposition(prepared->resolve_graphs, &output->library, top->get_name(), false, build, request.seed_flatten,
                                            mapper.incremental(), threads > 1 ? partition::Body_batch_builder{build_all} : partition::Body_batch_builder{},
                                            64 * size_t{threads}, prepared->loops.preserved_defs, prepare_src);
  mapper.stop();
  if (refused) {
    return {Tmap_status::refused, {}, "caller refused technology-mapping region"};
  }
  if (const auto* reason = mapper.admission_refusal()) {
    return {Tmap_status::refused, {}, *reason, true};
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
  // Every block built under "auto" already is its fastest form: asking for "fastest" would repeat the cover.
  const auto is_auto = [](const auto& q) { return q.ware_auto; };
  seeds->ware_already_fastest
      = std::ranges::any_of(generated, is_auto) && std::ranges::all_of(generated, [](const auto& q) { return !q.ware_auto || q.ware_already_fastest; });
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
    auto mapped = backend.map(ctx, blast, qor);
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
    = synth::register_cone_provider("native",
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

synth::Tmap_result map_design(const std::shared_ptr<hhds::Graph>& top, const synth::Tmap_options& request) {
  using synth::Tmap_status;
  if (!top || !top->get_io() || !top->get_io()->get_library() || request.library.empty() || !std::isfinite(request.delay_ps) || request.delay_ps < 0
      || request.delay_ps > std::numeric_limits<int>::max() || !valid_margin(request.reg_margin_percent)
      || (request.sharing_fanout && (request.sharing_fanout < 2 || request.sharing_fanout > 4096))) {
    return {Tmap_status::invalid, {}, "invalid technology-mapping source, library or limits"};
  }
  auto result = map_prepared(top, request);
  if (result.design) {
    const auto source = top->get_io(), mapped = result.design->top->get_io();
    if (source->get_name() != mapped->get_name() || !same_ports(source->get_input_pin_decls(), mapped->get_input_pin_decls())
        || !same_ports(source->get_output_pin_decls(), mapped->get_output_pin_decls())) {
      return {Tmap_status::invalid, {}, "technology mapping changed the top port interface"};
    }
  }
  return result;
}

}  // namespace livehd::tmap
