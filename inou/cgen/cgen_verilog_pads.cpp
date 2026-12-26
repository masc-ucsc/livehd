// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// One Verilog port per release pair (attrs::drive_port): the module's logic keeps the value and the drive mask as
// variables, and only the port itself carries a Z.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "cgen_verilog.hpp"
#include "mask_tracer.hpp"
#include "node_util.hpp"
#include "release_pair.hpp"

namespace gu = livehd::graph_util;

namespace {

std::string select(const std::string& name, int32_t bits, int32_t high, int32_t low) {
  if (high - low + 1 == bits) {
    return name;
  }
  return high == low ? absl::StrCat(name, "[", low, "]") : absl::StrCat(name, "[", high, ":", low, "]");
}

// Whether something may copy the bits of an input unchanged: every other operator turns a Z into an X.
bool is_copied(const hhds::Pin_class& input) {
  for (const auto& edge : input.out_edges()) {
    switch (gu::type_op_of(edge.sink.get_master_node())) {
      case Ntype_op::Sum :
      case Ntype_op::Mult:
      case Ntype_op::Div :
      case Ntype_op::Rem :
      case Ntype_op::And :
      case Ntype_op::Or  :
      case Ntype_op::Xor :
      case Ntype_op::Ror :
      case Ntype_op::Not :
      case Ntype_op::LT  :
      case Ntype_op::GT  :
      case Ntype_op::EQ  : break;
      default            : return true;
    }
  }
  return false;
}

std::string high_impedance(int32_t bits) { return bits == 1 ? "1'bz" : absl::StrCat("{", bits, "{1'bz}}"); }

}  // namespace

// The variables behind the printed ports, and what the module reads from a port that can be released.
void Cgen_verilog::declare_pads(const std::shared_ptr<File_output>& fout, hhds::Graph* graph) {
  const auto gio = graph->get_io();
  const auto declare = [&](const std::string& port, bool is_input, bool is_net) {
    const auto pin = is_input ? graph->get_input_pin(port) : graph->get_output_pin(port);
    const auto bits = std::max(1, gu::bits_of(pin, *gio, port));
    const bool unsign = gio->is_unsign(port);
    const auto name = get_unique_decl_name(get_scaped_name(port));
    note_module(fout);
    fout->append(is_net || structural_wiring_ ? "wire " : "reg ", unsign || structural_wiring_ ? "" : "signed ");
    if (bits > 1) {
      fout->append("[", std::to_string(bits - 1), ":0] ");
    }
    fout->append(name, ";\n");
    pin2var.insert_or_assign(pin.get_class_index(), name);
    io_decl_bits_[pin.get_class_index()] = bits;
    if (unsign) {
      pin2var_unsigned_.insert(pin.get_class_index());
    }
    return name;
  };

  absl::flat_hash_map<std::string, std::string> pad_drive;  // the input side of an inout -> the mask of its output side
  const auto pairs = gu::release_pairs(*graph);
  for (const auto& pair : pairs) {
    if (pair.input) {
      continue;
    }
    const auto port = get_scaped_name(pair.value);
    Pad pad{.port = port, .value = declare(pair.value, false, false), .drive = declare(pair.drive, false, false)};
    pad.drive_sink = graph->get_output_pin(pair.drive);
    pad.bits = io_decl_bits_.at(pad.drive_sink.get_class_index());
    if (!pair.pad.empty()) {
      const auto in = declare(pair.pad, true, true);
      note_module(fout);
      fout->append("assign ", in, " = ", port, ";\n");
      pad_drive.emplace(pair.pad, pad.drive);
    }
    pad_outputs_.push_back(std::move(pad));
  }
  for (const auto& pair : pairs) {
    if (!pair.input) {
      continue;
    }
    const auto mask = declare(pair.drive, true, true);
    note_module(fout);
    if (const auto it = pad_drive.find(pair.value); it != pad_drive.end()) {
      // The pin of an inout has no mask: it counts as driven when the module does not drive it.
      fout->append("assign ", mask, " = ~", it->second, ";\n");
      continue;
    }
    const auto port = get_scaped_name(pair.value);
    const auto bits = io_decl_bits_.at(graph->get_input_pin(pair.drive).get_class_index());
    fout->append("assign ", mask, " = ");
    if (bits > 1) {
      fout->append("{");
    }
    for (int32_t bit = bits - 1; bit >= 0; --bit) {
      fout->append(select(port, bits, bit, bit), " !== 1'bz", bit > 0 ? ", " : "");
    }
    fout->append(bits > 1 ? "};\n" : ";\n");
    if (is_copied(graph->get_input_pin(pair.value))) {
      // To the logic, a released bit is unknown. Only the mask knows that it is released.
      const auto value = declare(pair.value, true, true);
      note_module(fout);
      fout->append("assign ", value, " = ", port, absl::StrCat(" | ", bits, "'b0;\n"));
    }
  }
}

// One assign for each run of bits that share a mask bit.
void Cgen_verilog::create_pads(const std::shared_ptr<File_output>& fout) {
  gu::Mask_tracer tracer;
  for (const auto& pad : pad_outputs_) {
    const auto driver = get_driver(pad.drive_sink);
    std::vector<int> bits;
    bits.reserve(static_cast<size_t>(pad.bits));
    for (int32_t bit = 0; bit < pad.bits; ++bit) {
      bits.push_back(tracer.trace(driver, bit));
    }
    for (int32_t low = 0; low < pad.bits;) {
      auto high = low;
      while (high + 1 < pad.bits && bits[high + 1] == bits[low]) {
        ++high;
      }
      const auto value = select(pad.value, pad.bits, high, low);
      const auto released = high_impedance(high - low + 1);
      note_module(fout);
      fout->append("assign ", select(pad.port, pad.bits, high, low), " = ");
      if (bits[low] == 1) {
        fout->append(value);
      } else if (bits[low] == 0) {
        fout->append(released);
      } else {
        fout->append(select(pad.drive, pad.bits, low, low), " ? ", value, " : ", released);
      }
      fout->append(";\n");
      low = high + 1;
    }
  }
}
