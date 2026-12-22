// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "lib_cell_prep.hpp"

#include <format>
#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "inline_sub.hpp"
#include "latch_contract.hpp"
#include "node_util.hpp"

namespace livehd::lec {

namespace gu = livehd::graph_util;
namespace lc = livehd::latch_contract;

// box_node_key lives in encode.cpp (one definition, shared identity).
std::string box_node_key(const hhds::Occurrence_node& n);

namespace {

// A cell the phase schedule may see through on a latch enable: combinational
// (no state, no memory, no instance, no clock operator -- the "pure" test of
// proof_prep inline_clock_lib_cells) AND a single product term, i.e. no Or.
// gensim writes a model as a sum of products, so this admits BUF/INV/AND/NAND/
// NOR/ANDN (an And of literals, maybe inverted) and keeps OR/XOR/AOI opaque.
// The restriction is deliberate: the schedule models an And-form gate
// (`clk & en`, De Morgan spellings included) with the guard's own polarity,
// but its Or-form gate (`clk | ~en`) only for an inverted HELD-latch operand;
// exposing an arbitrary Or would feed it shapes whose guard polarity it does
// not model. An opaque cell keeps the old, conservative data-latch reading.
bool is_exposable_gate_model(hhds::Graph* model) { return gu::is_pure_comb_body(model, /*single_product=*/true); }

// Splice every listed Sub of `g`'s body from its --lib model. Collected by class
// index and resolved against ONE snapshot of the body: a splice creates and
// deletes nodes, but it never renumbers an untouched node, so the remaining
// handles stay valid (the same batch shape proof_prep's clock-cone splice uses).
// The inliner binds the model by port NAME through the instance's own IO; one it
// refuses stops the batch with `res.error` set, never a silent skip.
void splice_batch(hhds::Graph* g, const absl::flat_hash_set<hhds::Class_index>& subs, const Lib_cell_models& sub_lib, Lib_cell_prep_result& res) {
  std::vector<hhds::Node_class> todo;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) == Ntype_op::Sub && subs.contains(n.get_class_index())) {
      todo.push_back(n);
    }
  }
  for (const auto& inst : todo) {
    auto it = sub_lib.find(inst.get_subnode_gid());
    if (it == sub_lib.end() || it->second == nullptr) {
      continue;  // unreachable: the walk only records cells with a model
    }
    auto* model = it->second;  // combinational (is_exposable_gate_model): no state to name
    if (!gu::inline_sub_instance(g, inst, "pass.lec", model)) {
      res.error = std::format("lec: cannot splice the latch-enable --lib cell instance '{}' (cell '{}') from its --lib model: {}",
                              gu::default_instance_name(inst), model->get_name(), gu::splice_refusal_reason(inst, model));
      return;
    }
    ++res.spliced;
  }
}

}  // namespace

Lib_cell_prep_result inline_clock_latch_enable_cells(const Lib_cell_models& sub_lib, hhds::Graph* top,
                                                     const std::function<bool(const hhds::Graph*)>& is_boxed) {
  Lib_cell_prep_result res;
  if (top == nullptr || sub_lib.empty()) {
    return res;
  }
  absl::flat_hash_set<hhds::Gid> exposable;
  for (const auto& [gid, model] : sub_lib) {
    if (is_exposable_gate_model(model)) {
      exposable.insert(gid);
    }
  }
  if (exposable.empty()) {
    return res;
  }
  // FAST REJECT, like plan_phases: no latch anywhere, nothing to expose (and
  // no flattened occurrence walk to pay for).
  {
    bool any_latch = false;
    for (auto n : top->grouped_hierarchy().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Latch) {
        any_latch = true;
        break;
      }
    }
    if (!any_latch) {
      return res;
    }
  }
  // The planner's own opacity: a boxed def is one unit, never descended.
  ankerl::unordered_dense::set<hhds::Gid> opaque_subs;
  if (is_boxed) {
    for (auto sn : top->grouped_hierarchy().nodes()) {
      if (gu::type_op_of(sn) != Ntype_op::Sub) {
        continue;
      }
      if (auto def = sn.get_subnode_graph(); def && is_boxed(def.get())) {
        opaque_subs.insert(sn.get_subnode_gid());
      }
    }
  }
  const ankerl::unordered_dense::set<hhds::Gid>* opaque = opaque_subs.empty() ? nullptr : &opaque_subs;

  std::vector<hhds::Occurrence_pin> enables;
  for (auto node : top->occurrences(opaque).nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) == Ntype_op::Latch) {
      enables.push_back(lc::sink_driver_hier(node, "enable"));
    }
  }
  if (enables.empty()) {
    return res;
  }
  // The planner's clock notion (phase_sched.cpp plan_phases).
  const lc::Design_clocks clocks(top, /*hier=*/true, opaque);

  // node key -> 0 no / 1 yes / 2 on the stack. A cell is recorded when ITS
  // output reaches a clock; every operand is explored (no short-circuit) so a
  // clock-dependent cell behind another operand is found too.
  absl::flat_hash_map<std::string, uint8_t> memo;
  absl::flat_hash_map<hhds::Graph*, absl::flat_hash_set<hhds::Class_index>> cells;
  auto reaches = [&](auto&& self, const hhds::Occurrence_pin& p, int depth) -> bool {
    if (p.is_invalid() || p.is_const()) {
      return false;
    }
    if (gu::is_graph_input_pin(p)) {
      return clocks.is_clock(p);
    }
    const auto n = p.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Clock_cell) {
      return true;
    }
    if (gu::is_type_register(n) || op == Ntype_op::Memory || depth > 256) {
      return false;  // state is a data boundary; an absurdly deep cone stays as it was
    }
    const bool is_cell = op == Ntype_op::Sub;
    if (is_cell) {
      // Only a body-less --lib cell (the splice binds its model by port name);
      // a design def with a body is descended by the occurrence walk itself,
      // and anything else stays an opaque boundary.
      if (!exposable.contains(n.get_subnode_gid()) || n.get_subnode_graph() || n.is_loop_subnode() || sub_lib.contains(n.get_graph()->get_gid())) {
        return false;
      }
    }
    const auto key = box_node_key(n);
    if (auto m = memo.find(key); m != memo.end()) {
      return m->second == 1;
    }
    memo[key] = 2;
    bool dep = false;
    for (auto sink : n.inp_sorted_pins()) {
      for (auto driver : sink.get_driver_pins()) {
        dep = self(self, driver, depth + 1) || dep;
      }
    }
    memo[key] = dep ? 1 : 0;
    if (dep && is_cell) {
      cells[n.get_graph()].insert(n.get_class_index());
    }
    return dep;
  };
  for (const auto& en : enables) {
    (void)reaches(reaches, en, 0);
  }
  for (const auto& [g, subs] : cells) {
    splice_batch(g, subs, sub_lib, res);
    if (!res.error.empty()) {
      break;
    }
  }
  return res;
}

Lib_cell_prep_result inline_level_reset_latch_cells(const Lib_cell_models& sub_lib, hhds::Graph* g) {
  Lib_cell_prep_result res;
  if (g == nullptr || sub_lib.empty() || sub_lib.contains(g->get_gid())) {
    return res;
  }
  // The latch models: exactly one one-bit active-high Latch, no other state,
  // enable and din each an input port (no inversion on the way).
  struct Latch_model {
    std::string en, din;
  };
  absl::flat_hash_map<hhds::Gid, std::optional<Latch_model>> models;
  auto model_of = [&](hhds::Gid gid) -> const std::optional<Latch_model>& {
    auto [it, fresh] = models.try_emplace(gid);
    if (!fresh) {
      return it->second;
    }
    auto mit = sub_lib.find(gid);
    if (mit == sub_lib.end() || mit->second == nullptr) {
      return it->second;
    }
    hhds::Node_class latch;
    int n_latch = 0;
    for (auto n : mit->second->body().nodes()) {
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Latch) {
        latch = n;
        ++n_latch;
      } else if (gu::is_type_register(n) || op == Ntype_op::Memory || op == Ntype_op::Sub || op == Ntype_op::Clock_cell) {
        return it->second;
      }
    }
    if (n_latch != 1 || gu::bits_of(latch.get_driver_pin(0)) != 1 || gu::get_driver_of_sink_name(latch, "posclk").is_known_false()
        || !gu::get_driver_of_sink_name(latch, "reset_pin").is_invalid()) {
      return it->second;
    }
    const auto en = lc::control_root(gu::get_driver_of_sink_name(latch, "enable"));
    const auto din = gu::get_driver_of_sink_name(latch, "din");
    if (en.inverted || en.net.is_invalid() || !gu::is_graph_input_pin(en.net) || din.is_invalid() || !gu::is_graph_input_pin(din)) {
      return it->second;
    }
    it->second = Latch_model{std::string(gu::pin_name_of(en.net)), std::string(gu::pin_name_of(din))};
    return it->second;
  };
  auto port_driver = [](const hhds::Node_class& inst, hhds::Port_id pid) -> hhds::Pin_class {
    for (auto sink : inst.inp_sorted_pins()) {
      if (sink.get_port_id() != pid) {
        continue;
      }
      for (const auto& d : sink.get_driver_pins()) {
        return d;
      }
    }
    return {};
  };
  // The latch cells, with the drivers of their enable and data ports.
  struct Candidate {
    hhds::Node_class inst;
    hhds::Pin_class en, din;
  };
  auto candidates = [&]() {
    std::vector<Candidate> out;
    for (auto n : g->body().nodes()) {
      if (gu::type_op_of(n) != Ntype_op::Sub || n.get_subnode_graph() || n.is_loop_subnode()) {
        continue;
      }
      const auto& m = model_of(n.get_subnode_gid());
      auto sio = n.get_subnode_io();
      if (!m || sio == nullptr || !sio->has_input(m->en) || !sio->has_input(m->din)) {
        continue;
      }
      out.push_back({n, port_driver(n, sio->get_input_port_id(m->en)), port_driver(n, sio->get_input_port_id(m->din))});
    }
    return out;
  };
  // The window and data of such a latch are themselves mapped cells (NAND2,
  // AND2, INV...) whose shape only shows once spliced. Expose the purely
  // combinational cells a few levels up both cones (through cells and native
  // inversions only) -- exact, like any splice, and it touches only data and
  // enable logic of latch cells -- then match. Buffers and inverters are free:
  // a reset tree has any number of them before the gate that makes the reset.
  constexpr int kConeDepth = 3;
  absl::flat_hash_set<hhds::Class_index> comb_cells;
  absl::flat_hash_map<hhds::Class_index, int> reached;  // node -> the least depth it was walked at
  auto collect = [&](auto&& self, const hhds::Pin_class& p, int depth) -> void {
    if (depth >= kConeDepth || p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
      return;
    }
    const auto n = p.get_master_node();
    if (const auto [it, fresh] = reached.try_emplace(n.get_class_index(), depth); !fresh) {
      if (it->second <= depth) {
        return;
      }
      it->second = depth;
    }
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Sub) {
      if (n.get_subnode_graph() || n.is_loop_subnode()) {
        return;
      }
      auto it = sub_lib.find(n.get_subnode_gid());
      if (it == sub_lib.end() || it->second == nullptr || !gu::is_pure_comb_body(it->second)) {
        return;
      }
      comb_cells.insert(n.get_class_index());
    } else if (op != Ntype_op::EQ && op != Ntype_op::Not) {
      return;  // only inversions are crossed natively; the cones are cells
    }
    int n_inputs = 0;
    for (auto sink : n.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        n_inputs += driver.is_const() ? 0 : 1;
      }
    }
    const int next = n_inputs > 1 ? depth + 1 : depth;
    // inp_SORTED_pins: the raw list omits port 0, where a cell's first input sits.
    for (auto sink : n.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        self(self, driver, next);
      }
    }
  };
  for (const auto& c : candidates()) {
    collect(collect, c.en, 0);
    collect(collect, c.din, 0);
  }
  if (!comb_cells.empty()) {
    std::vector<hhds::Node_class> cells;
    for (auto n : g->body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Sub && comb_cells.contains(n.get_class_index())) {
        cells.push_back(n);
      }
    }
    for (const auto& inst : cells) {
      auto* model = sub_lib.find(inst.get_subnode_gid())->second;
      if (!gu::inline_sub_instance(g, inst, "pass.lec", model)) {
        res.error = std::format("lec: cannot splice the latch-cone --lib cell instance '{}' (cell '{}') from its --lib model: {}",
                                gu::default_instance_name(inst), model->get_name(), gu::splice_refusal_reason(inst, model));
        return res;
      }
      ++res.comb_spliced;
    }
  }
  std::vector<hhds::Node_class> todo;
  for (const auto& c : candidates()) {
    if (lc::is_gate_level_reset_window(c.en, c.din)) {
      todo.push_back(c.inst);
    }
  }
  for (const auto& inst : todo) {
    auto* model = sub_lib.find(inst.get_subnode_gid())->second;
    if (!gu::inline_sub_instance(g, inst, "pass.lec", model, /*name_state=*/true)) {
      res.error = std::format("lec: cannot splice the level-reset latch --lib cell instance '{}' (cell '{}') from its --lib model: {}",
                              gu::default_instance_name(inst), model->get_name(), gu::splice_refusal_reason(inst, model));
      return res;
    }
    ++res.spliced;
  }
  return res;
}

}  // namespace livehd::lec
