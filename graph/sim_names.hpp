// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The names `lhd sim` gives the state of a module: one place for the rules, so a tool that sees
// the same graph names a register or a memory exactly as the simulator does.
//
// `pass/lg2lnast` declares every register and memory of a module under these names (it numbers
// an element they leave unnamed itself: `__reg<n>`, `__mem<n>`, `__inst<n>`, counters of its own
// lowering that no other tool can know). `pass/lnast_llvm` gives each instance a frame and names
// each field `<instance>.<name>` (nested instances: `<a>.<b>.<name>`); `write_dut` writes that as
// the field's `name` in `<stem>.dut.json` (sim/formats/dut.md), and `lhd sim --list-signals`
// prints it after the testbench's instance (`<var>.<name>`).
//
// The Lean exporter (pass/lean, `scan_design`) calls the same functions on the graph it exports
// and records the result as `sim` in `<top>_io.json`, so a native checkpoint and a Lean one are
// matched element by element (`lhd_ckpt import-lhd`). The exporter sees a flattened graph: a
// flatten (`graph_util::inline_sub_instance`) names spliced state `<instance>.<name>`, which is
// the name lhd sim gives the state of an instance it keeps, for every instance whose name is not
// empty and has no `\` or backquote (`logical_instance_prefix`).
//
// Changing a rule here renames what `lhd sim` shows users and what old `_io.json` files record.

#include <cstddef>
#include <format>
#include <string>
#include <string_view>

#include "cell.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"

namespace livehd::sim_names {

// A state element of its module: a Flop or Latch by its Q pin's name, else by its node's name; a
// Memory by its node's name. "" when it has none (lg2lnast then numbers it).
[[nodiscard]] inline std::string state(const hhds::Node_class& node) {
  const auto op = graph_util::type_op_of(node);
  if (op == Ntype_op::Memory) {
    return std::string(graph_util::node_name_of(node));
  }
  if (op != Ntype_op::Flop && op != Ntype_op::Latch) {
    return {};
  }
  auto name = std::string(graph_util::pin_name_of(node.try_get_driver_pin(0)));
  if (name.empty()) {
    name = std::string(graph_util::node_name_of(node));
  }
  return name;
}

// A Flop of pipeline depth d is d registers: Q, and the d - 1 hidden stages ahead of it, stage 0
// taking `din`.
[[nodiscard]] inline std::string pipe_stage(std::string_view q, int stage) { return std::format("{}__p{}", q, stage); }

// The register a memory's synchronous read port loads, by the port's slot (memory_port_slot).
[[nodiscard]] inline std::string sync_read(std::string_view memory, size_t slot) { return std::format("{}__rd{}", memory, slot); }

// A memory port block's slot: how many of the memory's port blocks before `port` have an address.
// lg2lnast lists a memory's ports in block order and skips a block with no address (a gap, or a
// clock-only block), so this is the block's index in its list.
[[nodiscard]] inline size_t memory_port_slot(const hhds::Node_class& memory, size_t port) {
  const auto addr = Ntype::get_sink_pid(Ntype_op::Memory, "addr");
  size_t slot = 0;
  for (size_t p = 0; p < port; ++p) {
    const auto sink = p == 0 ? std::string("addr") : std::format("{}addr", p * Ntype::Memory_port_stride + addr);
    slot += graph_util::get_driver_of_sink_name(memory, sink).is_invalid() ? 0 : 1;
  }
  return slot;
}

// A module instance: its node's name. "" when it has none (lg2lnast then numbers it).
[[nodiscard]] inline std::string instance(const hhds::Node_class& sub) { return std::string(graph_util::node_name_of(sub)); }

}  // namespace livehd::sim_names
