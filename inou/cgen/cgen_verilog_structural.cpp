// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <algorithm>
#include <optional>
#include <vector>

#include "absl/strings/str_cat.h"
#include "cgen_verilog.hpp"
#include "iassert.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;

std::optional<int64_t> Cgen_verilog::structural_shift_amount(const hhds::Node_class& node) {
  // One driver per operand (a multi-driver `b` is a sum of shifts, not wiring).
  for (std::string_view name : {"a", "b"}) {
    const auto sink = gu::find_sink_pin(node, name);
    if (sink.is_invalid() || sink.get_driver_pins().size() != 1) {
      return std::nullopt;
    }
  }
  const auto b = gu::get_driver_of_sink_name(node, "b");
  if (!b.is_const()) {
    return std::nullopt;
  }
  const auto& value = gu::const_of(b);
  if (!value.is_numeric() || !value.is_just_i64() || value.has_unknowns() || value.to_just_i64() < 0 || value.to_just_i64() > (int64_t{1} << 20)) {
    return std::nullopt;
  }
  return value.to_just_i64();
}

bool Cgen_verilog::structural_wiring_graph(hhds::Graph* graph) {
  for (auto node : graph->body().nodes()) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub) {
      const auto io = node.get_subnode_io();
      if (!io || node.is_loop_subnode() || io->get_name() == gu::lgassert_module_name || io->get_name() == gu::fproperty_module_name
          || io->get_name() == gu::lgundef_module_name) {
        return false;
      }
    } else if (op == Ntype_op::Memory) {
      // Array-state emission needs procedural variables. Ordinary native RAM
      // wrappers can coexist with declarative wiring around their ports.
      const auto type = gu::get_driver_of_sink_name(node, "type");
      if (type.is_invalid() || !type.is_const() || !gu::const_of(type).is_just_i64() || gu::const_of(type).to_just_i64() == 2) {
        return false;
      }
    } else if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
      if (!gu::bit_range(node).has_value()) {
        return false;
      }
    } else if (op == Ntype_op::Sext) {
      const auto keep = gu::get_driver_of_sink_name(node, "b");
      if (keep.is_invalid() || !keep.is_const() || !gu::const_of(keep).is_just_i64()) {
        return false;
      }
    } else if (op == Ntype_op::Concat) {
      if (gu::concat_lanes(node).empty()) {
        return false;
      }
    } else if (op == Ntype_op::SHL || op == Ntype_op::SRA) {
      // A constant shift is wiring (pass.abc's single-shift rewrite emits it as a typed node): one assign per bit.
      if (!structural_shift_amount(node).has_value()) {
        return false;
      }
    } else {
      return false;
    }
  }
  return true;
}

std::string Cgen_verilog::structural_bit(const hhds::Pin_class& pin, int64_t bit) const {
  I(!pin.is_invalid() && bit >= 0);
  if (pin.is_const()) {
    const auto& value = gu::const_of(pin);
    if (value.unknown_bit_test(bit)) {
      return "1'bx";
    }
    if (bit >= value.get_signed_bits()) {
      return value.is_negative() ? "1'b1" : "1'b0";
    }
    return value.bit_test(bit) ? "1'b1" : "1'b0";
  }
  const auto width = std::max(1, decl_bits_of(pin));
  if (bit >= width) {
    if (gu::is_unsign(pin)) {
      return "1'b0";
    }
    bit = width - 1;
  }
  const auto& name = pin2var.at(pin.get_class_index());
  return width == 1 ? name : absl::StrCat(name, "[", bit, "]");
}

std::string Cgen_verilog::structural_range(const hhds::Pin_class& pin, int width, int64_t low, bool sized_hex) const {
  width = std::max(width, 1);
  I(low >= 0);
  if (sized_hex && pin.is_const() && width <= 64) {
    // An instance pin connection keeps the sized-hex literal the procedural
    // emitter prints for a fully known constant (`1'h1`), not a bit concatenation.
    uint64_t value = 0;
    bool known = true;
    for (int bit = 0; bit < width && known; ++bit) {
      const auto text = structural_bit(pin, low + bit);
      known = text != "1'bx";
      value |= (text == "1'b1" ? uint64_t{1} : uint64_t{0}) << bit;
    }
    if (known) {
      return absl::StrCat(width, "'h", absl::Hex(value));
    }
  }
  if (!pin.is_const() && low == 0 && width == std::max(1, decl_bits_of(pin))) {
    return pin2var.at(pin.get_class_index());
  }
  if (width == 1) {
    return structural_bit(pin, low);
  }
  if (!pin.is_const()) {
    // Make extension explicit, including instance inputs. OpenSTA rejects a
    // short bus connected to a wider Liberty port instead of extending it,
    // leaving the entire port disconnected from timing.
    const auto declared = std::max(1, decl_bits_of(pin));
    if (low == 0 && width > declared && gu::is_unsign(pin)) {
      return absl::StrCat("{", width - declared, "'b0,", pin2var.at(pin.get_class_index()), "}");
    }
    if (declared > 1 && low + width <= declared) {
      return absl::StrCat(pin2var.at(pin.get_class_index()), "[", low + width - 1, ":", low, "]");
    }
  }
  std::string result = "{";
  for (int bit = width - 1; bit >= 0; --bit) {
    if (bit != width - 1) {
      result += ",";
    }
    result += structural_bit(pin, low + bit);
  }
  result += "}";
  return result;
}

void Cgen_verilog::create_structural_wiring(std::shared_ptr<File_output> fout, hhds::Graph* graph) {
  for (auto node : graph->body().nodes(hhds::Node_order::forward)) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub || op == Ntype_op::Memory || !node.has_out_edges()) {
      continue;
    }
    const auto pin = node.get_driver_pin(0);
    const int width = std::max(1, decl_bits_of(pin));
    std::vector<std::string> bits(static_cast<size_t>(width));  // least significant first
    if (op == Ntype_op::Get_mask) {
      const auto source = gu::get_driver_of_sink_name(node, "a");
      const auto [low, high] = *gu::bit_range(node);
      for (int bit = 0; bit < width; ++bit) {
        bits[bit] = bit < high - low ? structural_bit(source, low + bit) : "1'b0";
      }
    } else if (op == Ntype_op::Set_mask) {
      // Updates of a bus that only the next one reads share its name (create_locals). The last one assigns the bits of all.
      const auto shares_name = [&](const hhds::Node_class& other) {
        return gu::type_op_of(other) == Ntype_op::Set_mask && other.has_out_edges()
               && pin2var.at(other.get_driver_pin(0).get_class_index()) == pin2var.at(pin.get_class_index());
      };
      if (std::ranges::any_of(pin.out_edges(), [&](const auto& edge) { return shares_name(edge.sink.get_master_node()); })) {
        continue;
      }
      for (auto update = node;;) {  // from the last one back, so a bit keeps its latest value
        const auto [low, high] = *gu::bit_range(update);
        const auto value = gu::get_driver_of_sink_name(update, "value"), bus = gu::get_driver_of_sink_name(update, "a");
        for (int bit = low; bit < std::min(high, width); ++bit) {
          if (bits[bit].empty()) {
            bits[bit] = structural_bit(value, bit - low);
          }
        }
        const bool more = !bus.is_const() && shares_name(bus.get_master_node());
        for (int bit = more ? decl_bits_of(bus) : 0; bit < width; ++bit) {
          if (bits[bit].empty()) {
            bits[bit] = more ? "1'b0" : structural_bit(bus, bit);  // only unsigned updates grow
          }
        }
        if (!more) {
          break;
        }
        update = bus.get_master_node();
      }
    } else if (op == Ntype_op::Sext) {
      const auto source = gu::get_driver_of_sink_name(node, "a");
      const auto keep = gu::const_of(gu::get_driver_of_sink_name(node, "b")).to_just_i64();
      for (int bit = 0; bit < width; ++bit) {
        bits[bit] = structural_bit(source, keep > 0 ? std::min<int64_t>(bit, keep - 1) : bit);
      }
    } else if (op == Ntype_op::SHL || op == Ntype_op::SRA) {
      const auto source = gu::get_driver_of_sink_name(node, "a");
      const auto amount = *structural_shift_amount(node);
      for (int bit = 0; bit < width; ++bit) {
        if (op == Ntype_op::SHL) {
          bits[bit] = bit < amount ? "1'b0" : structural_bit(source, bit - amount);
        } else {
          // structural_bit extends past the declared width: the sign bit of a signed source, 0 of an unsigned one.
          bits[bit] = structural_bit(source, bit + amount);
        }
      }
    } else {
      I(op == Ntype_op::Concat);
      // concat_lanes returns most-significant lane first, as in Verilog.
      const auto lanes = gu::concat_lanes(node);
      I(!lanes.empty());
      int offset = 0;
      for (auto lane = lanes.rbegin(); lane != lanes.rend(); ++lane) {
        for (int bit = 0; bit < lane->width && offset < width; ++bit, ++offset) {
          bits[offset] = structural_bit(lane->value, bit);
        }
      }
      while (offset < width) {
        bits[offset++] = "1'b0";
      }
    }
    std::string expression;
    for (auto it = bits.rbegin(); it != bits.rend(); ++it) {
      if (!expression.empty()) {
        expression += ",";
      }
      expression += *it;
    }
    if (width > 1) {
      expression = "{" + expression + "}";
    }
    note_src(fout, node);
    fout->append("assign ", pin2var.at(pin.get_class_index()), " = ", expression, ";\n");
  }
  const auto io = graph->get_io();
  for (const auto& decl : io->get_output_pin_decls()) {
    const auto sink = graph->get_output_pin(decl.name);
    const auto driver = sink.is_invalid() ? hhds::Pin_class{} : get_driver(sink);
    if (driver.is_invalid()) {
      continue;
    }
    const auto& name = pin2var.at(sink.get_class_index());  // the port, or its variable (declare_pads)
    const int width = gu::bits_of(sink, *io, decl.name);
    const auto expression = structural_range(driver, width);
    if (name != expression) {
      note_src(fout, driver.get_master_node());
      fout->append("assign ", name, " = ", expression, ";\n");
    }
  }
}
