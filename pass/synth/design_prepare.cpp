// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_prepare.hpp"

#include <algorithm>
#include <format>
#include <optional>
#include <string_view>
#include <unordered_set>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "clock_gate.hpp"  // //graph
#include "debug_env.hpp"
#include "diag.hpp"
#include "flat_state.hpp"
#include "graph_library_singleton.hpp"
#include "latch_contract.hpp"
#include "narrow_products.hpp"
#include "node_util.hpp"
#include "pass_partition.hpp"
#include "path_colors.hpp"
#include "reassoc.hpp"
#include "region_blast.hpp"
#include "specialize.hpp"
#include "sweep.hpp"  // //pass/sweep
#include "synth_policy.hpp"

namespace livehd::synth {

namespace {

namespace gu = livehd::graph_util;

// A plain `Clock_cell` (div 1, no invert) is a clock gate whose enable is
// sampled at the reference clock's active edge -- exactly what an integrated
// clock-gate cell does with its transparent-low enable latch. The mappers
// only recognize (and map onto a Liberty ICG) the structural spelling
// `clk & latch(en, transparent while clk low)`, so a Clock_cell -- what a
// Pyrope `Clock(clock_pin=, enable=)` lowers to -- reached the netlist as an
// unmapped native node and the STA refused it. Spell it structurally, on the
// private copies only. Divided/inverted flavours stay native (no ICG maps them).
std::optional<uint64_t> expand_plain_clock_cells(hhds::Graph* g, Preparation_budget* budget, std::optional<uint32_t> min_bits) {
  std::vector<hhds::Node_class> cells;
  for (auto n : g->body().nodes()) {
    if (!admit_preparation(budget, "clock-cell-scan")) {
      return {};
    }
    if (gu::type_op_of(n) == Ntype_op::Clock_cell) {
      cells.push_back(n);
    }
  }
  uint64_t done = 0, kept = 0, bypassed = 0, empty = 0;
  for (auto n : cells) {
    if (!admit_preparation(budget, "clock-cell-expand", 16)) {
      return {};
    }
    const auto clk = gu::get_driver_of_sink_name(n, "clk_ref");
    const auto div = gu::get_driver_of_sink_name(n, "div");
    const auto inv = gu::get_driver_of_sink_name(n, "invert");
    if (clk.is_invalid() || clk.is_const()) {
      continue;
    }
    if (!div.is_invalid() && !(div.is_const() && gu::const_of(div).is_just_i64() && gu::const_of(div).to_just_i64() == 1)) {
      continue;
    }
    if (!inv.is_invalid() && !inv.is_known_false()) {
      continue;
    }
    const auto out = n.get_driver_pin(0);
    if (out.is_invalid()) {
      continue;
    }
    auto choice = latch_contract::Optional_gate_mode::Apply;
    if (!gu::get_driver_of_sink_name(n, "clock_gate_optional_enable").is_invalid()) {
      if (!min_bits) {
        continue;  // Leave optional gates alone during state comparison.
      }
      // Evaluate membership after required-enable factoring. Small groups
      // keep the known data and E, including any pre-existing parent gate.
      uint64_t bits = 0;
      for (auto edge : out.out_edges()) {
        const auto sink = edge.sink.get_master_node();
        if (gu::type_op_of(sink) != Ntype_op::Flop || edge.sink.get_port_id() != Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")) {
          livehd::diag::err("pass.synth", "optional-clock-sink", "unsupported").msg("optional clock gate requires direct flop sinks").emit();
          return {};
        }
        bits += gu::bits_of(sink.get_driver_pin(0));
      }
      const auto action = !bits ? "drop" : bits < *min_bits ? "bypass" : "keep";
      const auto reason = !bits ? "unused" : bits < *min_bits ? "below-minimum" : "eligible";
      diag::outcome("pass.synth", "optional-clock-map", "progress")
          .at(gu::source_span_of(n))
          .msg("module={} gate={} bits={} minimum={} action={} reason={}", g->get_name(), n.get_debug_nid(), bits, *min_bits, action, reason)
          .emit();
      if (bits == 0) {
        ++empty;
        n.del_node();
        continue;
      }
      if (bits < *min_bits) {
        choice = latch_contract::Optional_gate_mode::Bypass;
        ++bypassed;
      } else {
        ++kept;
      }
    }
    const auto en = latch_contract::clock_cell_enable(*g, n, choice);
    hhds::Pin_class gclk = clk;  // an unset enable is always-on
    if (!en.is_invalid()) {
      auto latch = gu::create_typed_node(*g, Ntype_op::Latch);
      clk.connect_sink(gu::setup_sink_by_name(latch, "enable"));
      en.connect_sink(gu::setup_sink_by_name(latch, "din"));
      gu::create_const(*g, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(latch, "posclk"));
      auto q = latch.create_driver_pin(0);
      gu::set_bits(q, 1);
      gu::set_unsign(q);
      // The mapped gate cell takes this latch's name, and covers are compared endpoint by endpoint. A node id moves
      // with the cover being mapped. Name the latch after the cell, or after the first register it clocks.
      std::string stable{gu::pin_name_of(out)};
      if (stable.empty()) {
        for (auto edge : out.out_edges()) {
          const auto sink = edge.sink.get_master_node();
          if (gu::type_op_of(sink) != Ntype_op::Flop) {
            continue;
          }
          const auto reg = gu::pin_name_of(sink.get_driver_pin(0));
          if (!reg.empty() && (stable.empty() || reg < stable)) {
            stable = reg;
          }
        }
      }
      // A gate that only clocks children or memories has no register
      // name to borrow. Use its local clock ordinal, independent of the
      // number of nodes already allocated by other preparation passes.
      if (stable.empty()) {
        stable = std::format("__clock_{}", done);
      }
      gu::set_pin_name(q, stable + "_clkgate");
      auto gate = gu::create_typed_node(*g, Ntype_op::And);
      clk.connect_sink(gate.create_sink_pin(0));
      q.connect_sink(gate.create_sink_pin(1));
      gclk = gate.create_driver_pin(0);
      gu::set_bits(gclk, 1);
      gu::set_unsign(gclk);
    }
    // SNAPSHOT the fan-out: connect_sink mutates the storage out_edges walks.
    std::vector<hhds::Pin_class> readers;
    for (auto e : out.out_edges()) {
      if (!admit_preparation(budget, "clock-cell-reader")) {
        return {};
      }
      readers.push_back(e.sink);
    }
    for (const auto& reader : readers) {
      if (!admit_preparation(budget, "clock-cell-rewire")) {
        return {};
      }
      gclk.connect_sink(reader);
    }
    n.del_node();
    ++done;
  }
  if (kept || bypassed || empty) {
    diag::outcome("pass.synth", "optional-clock-map", "progress")
        .msg("module={} groups_kept={} groups_bypassed={} groups_unused={}", g->get_name(), kept, bypassed, empty)
        .emit();
  }
  return done;
}

}  // namespace

void expose_clock_gate_latches(hhds::Graph& graph) { (void)expand_plain_clock_cells(&graph, nullptr, std::nullopt); }

bool gate_memory_modules(std::span<const std::shared_ptr<hhds::Graph>> modules, uint32_t min_bits, uint32_t depth, std::string_view from_pass,
                         const std::function<bool(std::string_view)>& admission) {
  if (!min_bits || modules.empty()) {
    return true;
  }
  Preparation_budget budget;
  if (admission) {
    // The mapper samples the process footprint on admission. Poll on stage
    // entry and periodically during long scans, never a syscall per node.
    budget.admission = [&, last = std::string_view{}, left = uint64_t{0}](std::string_view stage, uint64_t work) mutable {
      if (stage != last || !work || work >= left) {
        last = stage;
        left = 4096;
        if (!admission(stage)) {
          return false;
        }
      }
      left -= std::min(left, work);
      return true;
    };
  }
  const auto gated = clock_gate::infer_clock_gates(modules, {.min_bits = min_bits, .depth = depth},
                                                   [&](std::string_view stage, uint64_t work) { return budget.check(stage, work); });
  if (!gated) {
    return false;
  }
  if (gated->gates) {
    for (const auto& module : modules) {
      if (!expand_plain_clock_cells(module.get(), &budget, min_bits)) {
        return false;
      }
    }
    diag::stat(from_pass, "clock-gated-memory", "progress")
        .msg("lowered memories: clock gating inferred {} gate(s) over {} register(s) ({} bit(s); {} enable(s) absorbed)", gated->gates, gated->registers,
             gated->bits, gated->enables)
        .emit();
  }
  return budget.check("memory-gates-complete", 0);
}

size_t bind_power_on_reset(hhds::Graph& top, std::string_view input, bool active_low) {
  // A child may already use a port with the same name for unrelated logic.
  // Add a fresh port only along affected paths, once per shared definition.
  using Port = std::optional<hhds::Port_id>;
  absl::flat_hash_map<hhds::Graph*, Port> ports;
  size_t changed = 0;
  auto bind = [&](auto&& self, hhds::Graph& graph) -> Port {
    if (auto [it, fresh] = ports.try_emplace(&graph); !fresh) {
      return it->second;
    }
    std::vector<hhds::Node_class> flops;
    std::vector<std::pair<hhds::Node_class, hhds::Port_id>> children;
    for (auto node : graph.body().nodes()) {
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Sub) {
        if (auto child = node.get_subnode_graph()) {
          if (auto port = self(self, *child)) {
            children.emplace_back(node, *port);
          }
        }
      } else if (op == Ntype_op::Flop && gu::get_driver_of_sink_name(node, "reset_pin").is_invalid()) {
        const auto init = gu::get_driver_of_sink_name(node, "initial");
        if (!init.is_const()) {
          continue;
        }
        const auto& value = gu::const_of(init);
        const auto bits = gu::bits_of(node.get_driver_pin(0));
        for (int bit = 0; bit < bits; ++bit) {
          if (!value.unknown_bit_test(bit)) {
            flops.push_back(node);
            break;
          }
        }
      }
    }
    if (flops.empty() && children.empty()) {
      return {};
    }
    const auto io = graph.get_io();
    std::string name(input);
    if (&graph != &top) {
      name = "__livehd_por";
      while (io->has_input(name) || io->has_output(name)) {
        name += '_';
      }
      hhds::Port_id last = 0;
      for (const auto* pins : {&io->get_input_pin_decls(), &io->get_output_pin_decls()}) {
        for (const auto& pin : *pins) {
          last = std::max(last, pin.port_id);
        }
      }
      io->add_input(name, last + 1);
      io->set_bits(name, 1);
      io->set_unsign(name, true);
      gu::set_ubits(graph.get_input_pin(name), 1);
    }
    const auto reset = graph.get_input_pin(name);
    for (const auto& [instance, port] : children) {
      reset.connect_sink(instance.create_sink_pin(port));
    }
    for (auto flop : flops) {
      // With reset_pin connected the same initial literal is the reset value.
      reset.connect_sink(gu::setup_sink_by_name(flop, "reset_pin"));
      auto set_control = [&](std::string_view control, bool value) {
        auto sink = gu::setup_sink_by_name(flop, control);
        gu::drop_drivers(sink);
        gu::create_const(graph, *Dlop::create_integer(value)).connect_sink(sink);
      };
      set_control("async", true);
      set_control("negreset", active_low);
    }
    changed += flops.size();
    const auto port = io->get_input_port_id(name);
    ports[&graph] = port;
    return port;
  };
  bind(bind, top);
  return changed;
}

std::unique_ptr<Prepared_design> prepare_design(std::span<const std::shared_ptr<hhds::Graph>> sources, bool unroll_carry, std::string_view from_pass,
                                                Preparation_budget* budget, bool specialize, Loop_reassoc reassociate_loops, const State_options& state) {
  if (!admit_preparation(budget, "begin", 0)) {
    return {};
  }
  auto result = std::make_unique<Prepared_design>();
  for (const auto& source : sources) {
    if (!source) {
      continue;
    }
    auto io = source->get_io();
    auto* library = io ? io->get_library() : nullptr;
    if (!library) {
      diag::err(from_pass, "scratch-copy", "internal").msg("could not copy '{}' into the private synthesis library", source->get_name()).emit();
      return {};
    }
    if (!admit_preparation(budget, "definitions", 0)) {
      return {};
    }
    // copy_from is definition-local; a copied instance resolves only through
    // the destination library. Include callees absent from the input list.
    for (const auto& graph : source->definitions().graphs()) {
      if (result->library.find_io(graph->get_name())) {
        continue;
      }
      if (budget) {
        // Admit the complete source shape before copying its body. Count ports,
        // pins and edges as work too: a small node count need not mean a small
        // graph, especially for opaque interfaces and wide multi-input nodes.
        const auto graph_io = graph->get_io();
        for (const auto& port : graph_io->get_input_pin_decls()) {
          (void)port;
          if (!budget->check("source-port")) {
            return {};
          }
        }
        for (const auto& port : graph_io->get_output_pin_decls()) {
          (void)port;
          if (!budget->check("source-port")) {
            return {};
          }
        }
        const auto admit_pins = [&](const hhds::Node_class& node) {
          for (const auto& pin : node.inp_sorted_pins()) {
            if (!budget->check("source-pin")) {
              return false;
            }
            for (const auto& driver : pin.get_driver_pins()) {
              (void)driver;
              if (!budget->check("source-edge")) {
                return false;
              }
            }
          }
          for (const auto& pin : node.out_sorted_pins()) {
            (void)pin;
            if (!budget->check("source-pin")) {
              return false;
            }
          }
          return true;
        };
        // body().nodes() excludes the primary IO nodes. Include their pins
        // explicitly so output drivers and direct feedthrough edges are charged.
        if (!admit_pins(graph->get_input_node()) || !admit_pins(graph->get_output_node())) {
          return {};
        }
        for (const auto node : graph->body().nodes()) {
          if (!budget->source_node() || !admit_pins(node)) {
            return {};
          }
        }
      }
      if (!admit_preparation(budget, "copy", 0)) {
        return {};
      }
      if (!result->library.copy_from(*library, graph->get_name())) {
        diag::err(from_pass, "scratch-copy", "internal").msg("could not copy '{}' into the private synthesis library", graph->get_name()).emit();
        return {};
      }
      if (!admit_preparation(budget, "copied", 0)) {
        return {};
      }
      for (const auto node : graph->body().nodes()) {
        if (!admit_preparation(budget, "opaque-scan")) {
          return {};
        }
        if (graph_util::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io() && !node.get_subnode_graph()
            && !result->library.find_io(node.get_subnode_io()->get_name())) {
          if (budget) {
            for (const auto& port : node.get_subnode_io()->get_input_pin_decls()) {
              (void)port;
              if (!budget->check("opaque-port")) {
                return {};
              }
            }
            for (const auto& port : node.get_subnode_io()->get_output_pin_decls()) {
              (void)port;
              if (!budget->check("opaque-port")) {
                return {};
              }
            }
          }
          if (!admit_preparation(budget, "opaque-copy", 0)) {
            return {};
          }
          partition::resolve_or_clone_subdef(&result->library, node);
          if (!admit_preparation(budget, "opaque-copied", 0)) {
            return {};
          }
        }
      }
    }
  }
  for (const auto& source : sources) {
    if (!admit_preparation(budget, "roots")) {
      return {};
    }
    auto io = source ? result->library.find_io(source->get_name()) : std::shared_ptr<hhds::GraphIO>{};
    result->roots.push_back(io ? io->get_graph() : std::shared_ptr<hhds::Graph>{});
  }
  for (const auto gid : result->library.all_gids()) {
    if (!admit_preparation(budget, "copied-definitions")) {
      return {};
    }
    if (auto graph = result->library.get_graph(gid)) {
      result->definitions.push_back(std::move(graph));
    }
  }
  // Until the last step below, a node under the top holds the class of its per-path colors as its color.
  const Path_colors path_colors(result->definitions, result->roots);
  // pass.specialize: constants an instance is tied to (and constants a callee
  // returns) cross the instance boundary in the PRIVATE copy, after pass.color
  // decided the regions -- the same specialization the simulator runs on its
  // private library. Only STATE-FREE callees: a stateful definition keeps its
  // identity (register names, DFF picks, clock-gate mapping, LEC pairing).
  // The nodes it creates (only those) inherit a neighbor's color, so no stray
  // color-0 region appears; nothing else is refolded or recolored, so a region
  // no specialization touched maps exactly as before.
  if (const int specialized = specialize ? specialize::specialize_constants(result->definitions, {.inherit_colors = true, .state_free_only = true}) : 0;
      specialized > 0) {
    livehd::diag::stat(from_pass, "constant-specialized", "progress").msg("{}: {} constant-specialized instance definition(s)", from_pass, specialized).emit();
  }
  // synth.flat_sweep: the constant registers whose proof needs the whole flat design (router rings: each is constant only
  // if its neighbors are). Flattens the PRIVATE copy only, so the compile cache and its incremental reuse are untouched.
  if (state.flat_sweep) {
    std::vector<std::shared_ptr<hhds::Graph>> roots;
    for (const auto& graph : result->roots) {
      if (graph && (state.top.empty() || graph->get_name() == state.top)) {
        roots.push_back(graph);
      }
    }
    if (!roots.empty()) {
      const auto flat = sweep::flatten(roots);
      for (const auto& root : roots) {
        sweep::refine_unknown(*root);
        specialize::refold_private_body(root, specialize::Refold_cost::synth, "synth.flat_sweep");
        for (int round = 0; round < 16; ++round) {
          const auto stats = sweep::sweep_state(*root, {.observe_markers = false, .fold_memories = true});
          if (!stats.changed()) {
            break;
          }
          specialize::refold_private_body(root, specialize::Refold_cost::synth, "synth.flat_sweep");
        }
      }
      livehd::diag::stat(from_pass, "flat-swept", "progress")
          .msg("{}: flat sweep inlined {} instance(s) into {} root(s)", from_pass, flat.inlined, roots.size())
          .emit();
    }
  }
  // synth.state_sweep: registers (and the cells behind them) that no output,
  // instance of a body-less cell or memory can ever observe, and the unread
  // upper bits of the rest. Before the loops are prepared: a compact loop and its
  // body are left alone, so the sweep never sees an expansion half done.
  // Latches with constant controls (a tied-off reset or enable, constant data) have no latch cell or waste one: fold
  // them before any analysis counts them as state. Once more below, after the steps that expose more constants.
  const auto simplify_latches = [&](std::string_view when) {
    int simplified = 0;
    for (const auto& graph : result->definitions) {
      simplified += rewrite_unplaceable_latches(graph.get());
    }
    if (simplified > 0) {
      livehd::diag::stat(from_pass, "latch-simplified", "progress")
          .msg("{}: {}: simplified {} latch(es) with constant reset, enable or data", from_pass, when, simplified)
          .emit();
    }
  };
  simplify_latches("before the state passes");
  if (state.merge_registers) {
    const auto merged = merge_equal_registers(result->definitions, budget);
    if (!merged) {
      return {};
    }
    result->merged = *merged;
    if (merged->registers > 0) {
      livehd::diag::stat(from_pass, "registers-merged", "progress")
          .msg("{}: merged {} duplicate register(s) ({} bit(s)) in {} round(s)", from_pass, merged->registers, merged->bits, merged->rounds)
          .emit();
    }
  }
  // The shared global pass again (pass.specialize, the per-bit join every flow runs on its private copy), now that a
  // synthesis-only step exposed new constants. Stateful definitions are refined in place: this is the mapper's own
  // copy and every instance is in it. LHD_NO_CONST_BITS skips it, to compare the results.
  const auto cross_instance_bits = [&](std::string_view when) {
    if (livehd::debug::env<"LHD_NO_CONST_BITS">() != nullptr) {
      return true;
    }
    if (budget != nullptr && !budget->check("const-bits")) {
      return false;
    }
    const int refined
        = specialize::specialize_constants(result->definitions, {.inherit_colors = true, .state_free_only = true, .stateful_in_place = true, .max_splits = 16});
    if (refined > 0) {
      livehd::diag::stat(from_pass, "const-bits", "progress")
          .msg("{}: {}: {} more definition copy(ies) from constants across instance boundaries", from_pass, when, refined)
          .emit();
    }
    return budget == nullptr || !budget->refused;
  };
  if (state.state_sweep && !state.flat_sweep) {
    // The constant and unobserved state only the whole design proves (router rings), found on a flat analysis copy
    // and folded into per-instance-signature copies, so the hierarchy is kept (synth.flat_sweep does it by flattening).
    if (const auto flat = fold_flat_state(result->definitions, state.top, budget);
        flat && flat->folded_bits + flat->memory_columns + flat->memories_dropped > 0) {
      livehd::diag::stat(from_pass, "flat-state", "progress")
          .msg(
              "{}: whole-design state proof folded {} state bit(s), {} memory column(s) and {} memory(ies) in {} definition(s) ({} "
              "instance copy(ies))",
              from_pass, flat->folded_bits, flat->memory_columns, flat->memories_dropped, flat->graphs_folded, flat->copies)
          .emit();
    }
    if (budget != nullptr && budget->refused) {
      return {};
    }
    // What that proof cut often makes PART of a port constant (a spill register's payload bits read 0); pass those
    // bits across the instance boundaries the way flattening would, so a pass-through chain stops carrying them.
    if (!cross_instance_bits("after the whole-design state proof")) {
      return {};
    }
  }
  if (state.state_sweep) {
    // Instances of one definition that read different outputs get their own copies first, so the sweep below
    // drops what each copy's readers ignore instead of what all of them ignore (bsg FIFOs whose data one user
    // reads and another discards).
    const auto split = split_by_demand(result->definitions, state.top, budget);
    if (!split) {
      return {};
    }
    if (*split > 0) {
      livehd::diag::stat(from_pass, "demand-split", "progress")
          .msg("{}: {} definition copy(ies) for instances that read different outputs", from_pass, *split)
          .emit();
    }
    const auto swept = sweep_unobserved_state(result->definitions, state.top, budget);
    if (!swept) {
      return {};
    }
    result->sweep = *swept;
    if (swept->registers_constant + swept->registers_removed + swept->registers_trimmed + swept->registers_split + swept->cells_removed > 0) {
      livehd::diag::stat(from_pass, "state-swept", "progress")
          .msg(
              "{}: state sweep folded {} constant register(s) ({} bit(s)), removed {} unobserved register(s) ({} bit(s)) and {} "
              "cell(s), narrowed {} and split {} register(s), dropping {} unobserved register bit(s)",
              from_pass, swept->registers_constant, swept->constant_bits, swept->registers_removed, swept->register_bits, swept->cells_removed,
              swept->registers_trimmed, swept->registers_split, swept->trimmed_bits)
          .emit();
    }
    // Once more across the instance boundaries: the demand split above gave the instances that read a definition
    // differently their own copies, so a bit that only SOME instances of the shared definition drove with a constant
    // is now driven so by every instance of a copy (floonoc's `lzc`: 128 instances behind two read patterns), and the
    // sweep left constants behind the registers it folded.
    if (!state.flat_sweep && !cross_instance_bits("after the demand split")) {
      return {};
    }
  }
  // The cells each definition holds before its carried loops are expanded:
  // reassociation works only on what the expansion mints (reassoc.hpp). Only
  // a definition with a compact loop can gain any.
  absl::flat_hash_map<hhds::Gid, absl::flat_hash_set<hhds::Class_index>> before_loops;
  if (unroll_carry && reassociate_loops != Loop_reassoc::none) {
    for (const auto& graph : result->definitions) {
      absl::flat_hash_set<hhds::Class_index> cells;
      bool loops = false;
      for (const auto node : graph->body().nodes()) {
        if (!admit_preparation(budget, "loop-snapshot")) {
          return {};
        }
        loops = loops || node.is_loop_subnode();
        cells.insert(node.get_class_index());
      }
      if (loops) {
        before_loops.emplace(graph->get_gid(), std::move(cells));
      }
    }
  }
  if (!prepare_loop_bodies(result->definitions, unroll_carry, result->loops, from_pass, budget)) {
    return {};
  }
  result->definitions.insert(result->definitions.end(), result->loops.shared_bodies.begin(), result->loops.shared_bodies.end());
  for (const auto& graph : result->definitions) {
    auto a = graph->get_input_node().attr(livehd::attrs::synth_policy);
    if (a.has() && livehd::synth_attr::read(a.get()).contains("_reuse_definition")) {
      result->loops.preserved_defs.insert(graph->get_gid());
    }
  }
  // The sweep above skips compact loops: a register one updates or scans bit by bit was read and written in full there.
  // Expanded, every bit has its own readers, so the bits no iteration touches go now.
  if (state.state_sweep && result->loops.expanded > 0) {
    const auto swept = sweep_unobserved_state(result->definitions, state.top, budget);
    if (!swept) {
      return {};
    }
    const uint64_t bits = swept->constant_bits + swept->register_bits + swept->trimmed_bits;
    result->sweep.registers_constant += swept->registers_constant;
    result->sweep.constant_bits += swept->constant_bits;
    result->sweep.registers_removed += swept->registers_removed;
    result->sweep.register_bits += swept->register_bits;
    result->sweep.registers_trimmed += swept->registers_trimmed;
    result->sweep.registers_split += swept->registers_split;
    result->sweep.split_bits += swept->split_bits;
    result->sweep.trimmed_bits += swept->trimmed_bits;
    result->sweep.cells_removed += swept->cells_removed;
    if (bits > 0) {
      livehd::diag::stat(from_pass, "loop-state-swept", "progress")
          .msg("{}: after loop expansion, dropped {} constant or unobserved register bit(s) and {} cell(s)", from_pass, bits, swept->cells_removed)
          .emit();
    }
  }
  // Expanded carried loops leave one link per iteration (`acc |= term` is a
  // left-deep Or chain) in colored cells, which cprop's flattening skips.
  // Merge them into n-ary cells per region so the blaster lowers a balanced
  // tree: only the cells the expansion minted (in an expanded definition, or
  // in a shared body it extracted). Before the clock-cell spelling below: an
  // ICG's `clk & latch` keeps its two-input AND (reassoc.hpp).
  if (reassociate_loops != Loop_reassoc::none && result->loops.expanded > 0) {
    const auto trees = reassociate_loops == Loop_reassoc::guarded ? Reassoc_trees::guarded : Reassoc_trees::all;
    absl::flat_hash_set<hhds::Gid> extracted;
    for (const auto& body : result->loops.shared_bodies) {
      extracted.insert(body->get_gid());
    }
    for (const auto& graph : result->definitions) {
      const auto it = before_loops.find(graph->get_gid());
      if (it == before_loops.end() && !extracted.contains(graph->get_gid())) {
        continue;  // no expansion touched this definition
      }
      const auto* existed = it == before_loops.end() ? nullptr : &it->second;
      if (!reassociate_chains(
              graph.get(), result->reassoc, budget,
              [existed](const hhds::Node_class& node) { return existed == nullptr || !existed->contains(node.get_class_index()); }, trees)) {
        return {};
      }
    }
  }
  Narrowed_products narrowed;
  for (const auto& graph : result->definitions) {
    if (from_pass == "pass.bsyn" && !reassociate_arithmetic(*graph, result->reassoc, budget)) {
      return {};
    }
    const auto done = narrow_products(graph.get(), budget);
    if (!done) {
      return {};
    }
    narrowed.products += done->products;
    narrowed.factor_bits += done->factor_bits;
    narrowed.result_bits += done->result_bits;
  }
  if (result->reassoc.shared || result->reassoc.late) {
    diag::stat(from_pass, "arithmetic-order", "progress")
        .msg("shared {} guarded arithmetic pair(s), moved {} late guard(s) after subtraction", result->reassoc.shared, result->reassoc.late)
        .emit();
  }
  if (narrowed.products > 0) {
    livehd::diag::stat(from_pass, "products-narrowed", "progress")
        .msg("{}: {} product(s) without {} repeated factor bit(s) and {} result bit(s) that nothing reads", from_pass, narrowed.products, narrowed.factor_bits,
             narrowed.result_bits)
        .emit();
  }
  uint64_t clock_cells = 0;
  // synth.clock.gate: tidy the existing gates and factor the enables registers share into new ones, before the Clock_cells are
  // spelled structurally below. After the carried loops are prepared: registers a loop expansion mints share enables too.
  if (state.clock_gate) {
    clock_gate::Clock_gate_options gating{.min_bits = state.clock_gate_min_bits, .depth = state.clock_gate_depth};
    if (!state.clock_data_input.empty()) {
      for (const auto& root : result->roots) {
        if (!root || (!state.top.empty() && root->get_name() != state.top)) {
          continue;
        }
        if (!gating.data_term.is_invalid() || !gating.select_data_input(*root, state.clock_data_input)) {
          gating.data_term = {};
          break;
        }
      }
      if (gating.data_term.is_invalid()) {
        diag::err(from_pass, "clock-data-input", "syntax")
            .msg("synth.clock.data_input needs one scalar input or indexed bus bit on the selected top, got '{}'", state.clock_data_input)
            .emit();
        return {};
      }
    }
    const auto gated = clock_gate::infer_clock_gates(result->definitions, gating,
                                                     [budget](std::string_view stage, uint64_t work) { return admit_preparation(budget, stage, work); });
    if (!gated) {
      return {};
    }
    result->gating = *gated;
    if (!gating.data_term.is_invalid()) {
      diag::stat(from_pass, "clock-data-input", "progress")
          .msg("kept '{}' on the data enable of {} register bit(s)", state.clock_data_input, gated->data_bits)
          .emit();
    }
    if (gated->gates + gated->collapsed + gated->duplicates + gated->redundant > 0) {
      livehd::diag::stat(from_pass, "clock-gated", "progress")
          .msg(
              "{}: clock gating inferred {} gate(s) over {} register(s) ({} bit(s); {} enable(s) absorbed), collapsed {} gate(s), "
              "merged "
              "{} duplicate gate(s), dropped {} implied enable conjunct(s)",
              from_pass, gated->gates, gated->registers, gated->bits, gated->enables, gated->collapsed, gated->duplicates, gated->redundant)
          .emit();
    }
  }
  simplify_latches("before the clock-cell spelling");
  for (const auto& graph : result->definitions) {
    const auto expanded = expand_plain_clock_cells(graph.get(), budget, state.clock_gate_min_bits);
    if (!expanded) {
      return {};
    }
    clock_cells += *expanded;
  }
  if (clock_cells > 0) {
    livehd::diag::stat(from_pass, "clock-cell-expanded", "progress")
        .msg("{}: spelled {} clock gate(s) as `clk & latch` for ICG mapping", from_pass, clock_cells)
        .emit();
  }
  path_colors.restore(result->definitions, result->roots);
  result->resolve_graphs = result->roots;
  std::unordered_set<hhds::Gid> listed;
  for (const auto& graph : result->roots) {
    if (graph) {
      listed.insert(graph->get_gid());
    }
  }
  for (const auto& graph : result->definitions) {
    if (!admit_preparation(budget, "resolve")) {
      return {};
    }
    // Constant outputs and instance inputs can bypass both mappers. Resolve
    // their don't-care bits on the private copy before partitioning.
    sweep::refine_unknown_boundaries(*graph);
    if (listed.insert(graph->get_gid()).second) {
      result->resolve_graphs.push_back(graph);
    }
  }
  if (!admit_preparation(budget, "complete", 0)) {
    return {};
  }
  return result;
}

namespace {
// Structure by the library's own mutation count. An attribute write does not advance it, so the attributes the passes
// between two mappings can set (the region of a node, its instance-path regions and the synthesis policy) are read.
std::string preparation_key(std::span<const std::shared_ptr<hhds::Graph>> sources, bool unroll_carry, bool specialize, Loop_reassoc reassociate,
                            const State_options& state) {
  auto key = std::format("{}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}", unroll_carry, specialize, static_cast<int>(reassociate), state.state_sweep, state.merge_registers,
                         state.flat_sweep, state.clock_gate, state.clock_gate_min_bits, state.clock_gate_depth, state.clock_data_input, state.top);
  for (const auto& source : sources) {
    if (!source || !source->get_io() || !source->get_io()->get_library()) {
      return {};
    }
    const auto* library = source->get_io()->get_library();
    uint64_t hash = 0;
    const auto mix = [&](uint64_t value) { hash = (hash ^ value) * 0x9E3779B97F4A7C15ull, hash ^= hash >> 29; };
    for (const auto& graph : source->definitions().graphs()) {
      mix(std::hash<std::string_view>{}(graph->get_name()));
      for (const auto node : graph->body().nodes()) {
        mix(node.get_debug_nid());
        mix(static_cast<uint64_t>(gu::color_of(node)));
        if (const auto lsb = node.attr(attrs::packed_lsb); lsb.has()) {
          mix(static_cast<uint32_t>(lsb.get()));
        }
        if (const auto policy = node.attr(attrs::synth_policy); policy.has()) {
          mix(std::hash<std::string_view>{}(policy.get()));
        }
      }
      // The store has no fixed order: add the entries up.
      uint64_t paths = 0;
      if (const auto* store = graph->find_attr_store(attrs::hier_color)) {
        for (const auto& [path, color] : *store) {
          paths += (hhds::Hier_attr_key_hash{}(path) + static_cast<uint64_t>(color) * 0x9E3779B97F4A7C15ull) * 0xBF58476D1CE4E5B9ull;
        }
      }
      mix(paths);
    }
    key += std::format("|{}/{}/{}/{:016x}", static_cast<const void*>(library), library->mutation_epoch(), source->get_name(), hash);
  }
  return key;
}

std::unique_ptr<Prepared_design> clone(Prepared_design& from) {
  auto to = std::make_unique<Prepared_design>();
  for (const auto gid : from.library.all_gids()) {
    const std::string name(from.library.find_io(gid)->get_name());
    if (!to->library.find_io(name) && !copy_with_callees(to->library, from.library, name)) {
      return {};
    }
  }
  bool complete = true;
  const auto bodies = [&](const std::vector<std::shared_ptr<hhds::Graph>>& list) {
    std::vector<std::shared_ptr<hhds::Graph>> result;
    for (const auto& graph : list) {
      const auto io = graph ? to->library.find_io(graph->get_name()) : nullptr;
      result.push_back(io ? io->get_graph() : nullptr);
      complete &= !graph || result.back();
    }
    return result;
  };
  to->roots = bodies(from.roots);
  to->definitions = bodies(from.definitions);
  to->resolve_graphs = bodies(from.resolve_graphs);
  to->loops.shared_bodies = bodies(from.loops.shared_bodies);
  for (const auto gid : from.loops.preserved_defs) {
    const auto io = from.library.find_io(gid);
    const auto copy = io ? to->library.find_io(io->get_name()) : nullptr;
    complete &= copy != nullptr;
    if (copy) {
      to->loops.preserved_defs.insert(copy->get_gid());
    }
  }
  to->loops.independent = from.loops.independent;
  to->loops.carried = from.loops.carried;
  to->loops.expanded = from.loops.expanded;
  to->reassoc = from.reassoc;
  to->merged = from.merged;
  to->sweep = from.sweep;
  to->gating = from.gating;
  return complete ? std::move(to) : nullptr;
}
}  // namespace

Preparation_memo::Preparation_memo() = default;
Preparation_memo::~Preparation_memo() = default;

std::unique_ptr<Prepared_design> Preparation_memo::prepare(std::span<const std::shared_ptr<hhds::Graph>> sources, bool unroll_carry, std::string_view from_pass,
                                                           bool specialize, Loop_reassoc reassociate_loops, const State_options& state) {
  auto key = preparation_key(sources, unroll_carry, specialize, reassociate_loops, state);
  // Only BSYN changes the order of guarded arithmetic on its copy.
  if (!key.empty() && from_pass == "pass.bsyn") {
    key += "/bsyn";
  }
  if (!key.empty() && kept_ && key == key_) {
    if (auto copy = clone(*kept_)) {
      ++reused_;
      return copy;
    }
  }
  kept_.reset();
  auto fresh = prepare_design(sources, unroll_carry, from_pass, nullptr, specialize, reassociate_loops, state);
  if (!fresh || key.empty()) {
    return fresh;
  }
  // The first mapping works on a copy too, so every mapping starts from the same bytes.
  auto copy = clone(*fresh);
  if (!copy) {
    return fresh;
  }
  kept_ = std::move(fresh);
  key_ = std::move(key);
  return copy;
}

}  // namespace livehd::synth
