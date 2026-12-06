// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tmap_backend.hpp"

#include <algorithm>
#include <format>

#include "diag.hpp"
#include "region_blast.hpp"

namespace livehd::tmap {

std::string Tmap_backend::recipe(const Backend_options& options) {
  return std::format("tmap.native-v2|cuts={}|flow={}|exact={}|max_fanout={}|size={}",
                     options.cut_limit,
                     options.flow_rounds,
                     options.exact_rounds,
                     options.max_fanout,
                     options.sizing ? 1 : 0);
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
  cells_ = library_->cells();
  return Start::started;
}

std::shared_ptr<void> Tmap_backend::region_scope() {
  return std::make_shared<int>(0);  // nothing is entered for a region
}

synth::Region_plan Tmap_backend::plan(const synth::Region_ctx& ctx) {
  synth::Region_plan plan;
  plan.resolved_flow      = "tmap.native";
  plan.custom_flow        = false;
  plan.preserves_latches  = true;  // the cover is combinational: every latch stays as crossed
  plan.recipe             = recipe(base_);
  plan.recipe            += ctx.budget > 0.0F ? std::format("|budget={}", ctx.budget) : std::string{"|budget=none"};
  plan.recipe            += ctx.rb.ctrl ? "|ctrl=1" : "|ctrl=0";
  plan.recipe            += ctx.options.map_register ? "|register=cell" : "|register=native";
  return plan;
}

const synth::Cell_library& Tmap_backend::cells() const { return cells_; }

uint64_t Tmap_backend::projected_memory(uint64_t aig_nodes) const {
  // Per subject node: its cuts (13 of 40 bytes) and the per-phase tables. The library is shared by every lane.
  return (uint64_t{32} << 20U) + aig_nodes * 1024;
}

std::optional<synth::Cell_netlist> Tmap_backend::map(const synth::Region_ctx& ctx, const synth::Region_blast& blast,
                                                     const synth::Region_rewrite& rewrite, synth::Region_qor& q) {
  using Rewrite = synth::Region_rewrite::Map;
  if (rewrite.map == Rewrite::refused || !library_) {
    return std::nullopt;  // the hook recorded the refusal; publish nothing
  }
  const auto& region = blast.lnet;
  const auto& net    = rewrite.map == Rewrite::region ? region : rewrite.logic;
  if (net.inputs().size() != region.inputs().size() || net.latches().size() != region.latches().size()
      || net.outputs().size() != region.outputs().size()) {
    livehd::diag::err("pass.tmap", "invalid-rewrite", "internal")
        .msg("the region hook's logic for region '{}' does not match the region boundary", ctx.rb.module_name)
        .fatal();
    return std::nullopt;
  }
  const auto admitted = [&](std::string_view stage) { return !ctx.admission || ctx.admission(stage); };
  const auto trace    = [&](std::string_view stage) {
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
  const auto subject = subject_from_lnet(net, library_->maps_xor());
  trace("translated");
  Map_options options;
  options.cut_limit    = base_.cut_limit;
  options.flow_rounds  = base_.flow_rounds;
  options.exact_rounds = base_.exact_rounds;
  options.max_fanout   = base_.max_fanout;
  options.size         = base_.sizing;
  options.admit        = [&] { return admitted("native-map"); };
  // A delay target means picoseconds: an untimed library maps for depth and then for area.
  if (library_->timed()) {
    if (const auto* boundary = ctx.physical_boundary;
        boundary != nullptr && boundary->inputs.size() == net.inputs().size() && boundary->outputs.size() == net.outputs().size()) {
      options.arrival.assign(subject.sources.size(), 0.0);
      options.input_slew_ps.assign(subject.sources.size(), library_->reference_slew_ps());
      options.required.assign(subject.outputs.size(), boundary->budget_ps);
      for (size_t i = 0; i < boundary->inputs.size(); ++i) {
        options.arrival[i]       = boundary->inputs[i].arrival_ps;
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
  // What a placement measured on this region (the workdir physical record). In the structure it measured, every root
  // drives the wire the placement gave it. In another structure of the region no literal names the same node: every
  // cell drives the mean wire of the region, so two structures of one region are compared under the same wire.
  const auto structure = std::format("{:016x}", digest(subject));
  if (base_.physical && library_->timed()) {
    if (const auto measured = base_.physical->regions.find(ctx.rb.module_name); measured != base_.physical->regions.end()) {
      options.wire_default_ff = measured->second.wire_ff;
      if (measured->second.structure == structure && !measured->second.roots.empty()) {
        options.wire_ff.assign(2 * subject.nodes.size(), 0.0F);
        for (const auto& root : measured->second.roots) {
          if (root.literal < options.wire_ff.size()) {
            options.wire_ff[root.literal] = root.wire_ff;
          }
        }
      }
    }
  }
  if (!admitted("native-map")) {
    resume();
    return std::nullopt;
  }
  auto result = tmap::map(subject, *library_, options);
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
    const auto init                = net.latch(static_cast<uint32_t>(k)).init;
    result.netlist.latches[k].init = init == '0'   ? synth::Cell_netlist::Init::zero
                                     : init == '1' ? synth::Cell_netlist::Init::one
                                                   : synth::Cell_netlist::Init::dont_care;
  }
  q.budget      = ctx.budget;
  q.delay       = static_cast<float>(result.stats.delay);
  q.delay_ps    = library_->timed();
  q.area        = result.stats.area;
  q.gates       = static_cast<int>(result.stats.gates);
  q.logic_depth = static_cast<int>(result.stats.depth);
  q.structure   = structure;
  q.cover       = std::move(result.roots);
  q.wired       = static_cast<int>(result.stats.wired);
  if (const auto worst = result.stats.worst_output;
      worst >= 0 && static_cast<size_t>(worst) < blast.po_order.size() && ctx.critical_output) {
    ctx.critical_output(blast.po_order[static_cast<size_t>(worst)].first, q);
  }
  trace("netlist-ready");
  return std::move(result.netlist);
}

}  // namespace livehd::tmap
