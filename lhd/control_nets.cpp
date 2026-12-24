// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "control_nets.hpp"

#include "latch_contract.hpp"
#include "node_util.hpp"
#include "str_tools.hpp"

namespace lhd {
namespace gu = livehd::graph_util;

namespace {
using Pin = hhds::Pin_class;

// A synchronous reset leaves no structural mark: the front end folds it into the
// flops' din/enable logic (`din = d & !rst`, `en = t | rst`) instead of reset_pin.
// Recognize it like the LEC reset harness does, by the canonical reset-name token
// test, on a 1-bit module port or register (the last component of a flattened
// instance path such as `fabric.rg_reset`). Returns the level at which it resets
// (`rst_n`: low), 0 for another net.
uint8_t reset_level_by_name(const Pin& pin) {
  if (pin.is_invalid() || gu::bits_of(pin) != 1) {
    return 0;
  }
  if (!gu::is_graph_input_pin(pin)) {
    const auto op = gu::type_op_of(pin.get_master_node());
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch) {
      return 0;
    }
  }
  const auto name = gu::pin_name_of(pin);
  const auto dot = name.rfind('.');
  bool low = false;
  if (name.empty() || !str_tools::reset_name_polarity(dot == std::string_view::npos ? name : name.substr(dot + 1), low)) {
    return 0;
  }
  return low ? Control_nets::reset_low : Control_nets::reset_high;
}

uint8_t inverted(uint8_t levels) {
  return static_cast<uint8_t>((levels & Control_nets::reset_high ? Control_nets::reset_low : 0)
                              | (levels & Control_nets::reset_low ? Control_nets::reset_high : 0));
}

bool constant_true(const hhds::Node_class& node, std::string_view sink) {
  const auto pin = gu::get_driver_of_sink_name(node, sink);
  return !pin.is_invalid() && pin.is_const() && !gu::const_of(pin).is_known_false();
}

// The 1-bit inversion of a control net (`!rst`, `rst == 0`, `rst ^ 1`) carries the
// same control: the folded reset logic reads it once per register. `fn` gets the
// net and whether it is the inverse (`rst == 1` is not).
template <typename Fn>
void for_each_inversion(const Pin& control, Fn&& fn) {
  for (const auto& edge : control.out_edges()) {
    const auto node = edge.sink.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Not && op != Ntype_op::EQ && op != Ntype_op::Xor) {
      continue;
    }
    bool only_constants = true, inverts = op == Ntype_op::Not;
    for (auto sink : node.inp_sorted_pins()) {
      for (auto driver : sink.get_driver_pins()) {
        only_constants = only_constants && (driver == control || driver.is_const());
        if (driver.is_const() && op != Ntype_op::Not) {
          inverts = gu::const_of(driver).is_known_false() == (op == Ntype_op::EQ);
        }
      }
    }
    if (!only_constants) {
      continue;
    }
    for (auto out : node.out_sorted_pins()) {
      if (gu::bits_of(out) == 1) {
        fn(out, inverts);
      }
    }
  }
}
}  // namespace

Control_nets::Control_nets(std::span<const hhds::Graph* const> roots) : definitions(roots.begin(), roots.end()) {
  absl::flat_hash_set<const hhds::Graph*> seen(roots.begin(), roots.end());
  std::vector<Pin> pending;
  std::vector<std::pair<Pin, uint8_t>> named;
  // The level a reset pin declares beats the one a net name suggests.
  constexpr uint8_t declared = 4;
  uint8_t source = declared;
  const auto mark = [&](const Pin& pin, uint8_t levels) {
    if (pin.is_invalid() || pin.is_const()) {
      return;
    }
    const auto [it, fresh] = nets.try_emplace(Pin_key{pin.get_graph(), pin}, uint8_t{0});
    const auto old = it->second;
    if (levels != 0 && (source == declared || (old & declared) == 0)) {
      it->second |= static_cast<uint8_t>(levels | source);
    }
    if (fresh || it->second != old) {
      pending.push_back(pin);
    }
  };
  const auto clock = [&](const Pin& pin) { mark(pin, 0); };
  for (size_t i = 0; i < definitions.size(); ++i) {
    const auto* graph = definitions[i];
    for (auto pin : graph->get_input_node().out_sorted_pins()) {
      if (const auto level = reset_level_by_name(pin)) {
        named.emplace_back(pin, level);
      }
    }
    for (const auto node : graph->body().nodes()) {
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        for (auto pin : node.out_sorted_pins()) {
          if (const auto level = reset_level_by_name(pin)) {
            named.emplace_back(pin, level);
          }
        }
      }
      if (op == Ntype_op::Sub) {
        if (const auto callee = node.get_subnode_graph()) {
          callers[callee.get()].push_back(node);
          if (seen.insert(callee.get()).second) {
            definitions.push_back(callee.get());
          }
        }
      } else if (op == Ntype_op::Memory) {
        gu::for_each_memory_clock_driver(node, clock);
        mark(gu::get_driver_of_sink_name(node, "reset"), reset_high);
      } else if (op == Ntype_op::Clock_cell) {
        clock(gu::get_driver_of_sink_name(node, "clk_ref"));
      } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        clock(gu::get_driver_of_sink_name(node, "clock_pin"));
        mark(gu::get_driver_of_sink_name(node, "reset_pin"), op != Ntype_op::Fflop && constant_true(node, "negreset") ? reset_low : reset_high);
      }
    }
  }
  // Carry clock and reset identity across transparent wiring and instance ports.
  const auto spread = [&] {
    for (size_t i = 0; i < pending.size(); ++i) {
      const auto pin = pending[i];
      const auto levels = static_cast<uint8_t>(nets.at(Pin_key{pin.get_graph(), pin}) & (reset_high | reset_low));
      const auto root = livehd::latch_contract::control_root(pin);
      if (!root.net.is_invalid() && !root.net.is_const() && gu::bits_of(root.net) == 1) {
        mark(root.net, root.inverted ? inverted(levels) : levels);
      }
      if (gu::bits_of(pin) == 1) {
        for_each_inversion(pin, [&](const Pin& out, bool inverts) { mark(out, inverts ? inverted(levels) : levels); });
      }
      if (gu::is_graph_input_pin(pin)) {
        if (const auto it = callers.find(pin.get_graph()); it != callers.end()) {
          for (const auto& caller : it->second) {
            const auto sink = caller.try_get_sink_pin(pin.get_port_id());
            if (!sink.is_invalid()) {
              mark(sink.get_driver_pin(), levels);
            }
          }
        }
      } else if (const auto node = pin.get_master_node(); gu::type_op_of(node) == Ntype_op::Sub) {
        if (const auto callee = node.get_subnode_graph()) {
          const auto sink = callee->get_output_node().try_get_sink_pin(pin.get_port_id());
          if (!sink.is_invalid()) {
            mark(sink.get_driver_pin(), levels);
          }
        }
      }
    }
    pending.clear();
  };
  spread();
  source = 0;
  for (const auto& [pin, level] : named) {
    mark(pin, level);
  }
  spread();
}

bool Control_nets::is_reset(const Pin& pin) const { return contains(pin) || (gu::signal_roles_of(pin) & livehd::attrs::signal_reset) != 0; }

bool Control_nets::is_active_reset(const Pin& pin) const {
  if (const auto it = nets.find(Pin_key{pin.get_graph(), pin}); it != nets.end() && (it->second & (reset_high | reset_low)) != 0) {
    return (it->second & reset_high) != 0;
  }
  return (gu::signal_roles_of(pin) & livehd::attrs::signal_reset) != 0;
}
}  // namespace lhd
