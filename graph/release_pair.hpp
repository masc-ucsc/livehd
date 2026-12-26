// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "attrs.hpp"
#include "hhds/graph.hpp"

// A port that can release (high impedance) is two ordinary ports: the value and its companion, the drive mask
// (attrs::drive_port). No pass needs to know, except the ones that print, map to cells or rebuild a graph.
namespace livehd::graph_util {

struct Release_pair {
  std::string value;
  std::string drive;
  std::string pad{};  // the input that reads the same bidirectional pin ("" = none)
  bool input = false;
};

namespace release_pair_detail {
inline std::string_view port_name(const std::vector<hhds::GraphIO::DeclaredIoPin>& decls, uint32_t id) {
  for (const auto& d : decls) {
    if (d.port_id == id) {
      return d.name;
    }
  }
  return {};
}
}  // namespace release_pair_detail

// The release pairs of `graph`, inputs first, in declaration order.
[[nodiscard]] inline std::vector<Release_pair> release_pairs(const hhds::Graph& graph) {
  std::vector<Release_pair> out;
  const auto io = graph.get_io();
  if (!io) {
    return out;
  }
  const auto scan = [&](const auto& decls, bool input) {
    for (const auto& d : decls) {
      const auto pin = input ? graph.get_input_pin(d.name) : graph.get_output_pin(d.name);
      if (pin.is_invalid() || !pin.attr(attrs::drive_port).has()) {
        continue;
      }
      const auto drive = release_pair_detail::port_name(decls, pin.attr(attrs::drive_port).get());
      if (drive.empty()) {
        continue;
      }
      Release_pair pair{.value = d.name, .drive = std::string(drive), .input = input};
      if (pin.attr(attrs::pad_port).has()) {
        pair.pad = release_pair_detail::port_name(io->get_input_pin_decls(), pin.attr(attrs::pad_port).get());
      }
      out.push_back(std::move(pair));
    }
  };
  scan(io->get_input_pin_decls(), true);
  scan(io->get_output_pin_decls(), false);
  return out;
}

// Give `dst`, a rebuild of the same module, the release pairs of `src` and no others: port ids are stable. A port or a
// companion `dst` does not declare is skipped.
inline void carry_io_drive(const hhds::Graph& src, const hhds::Graph& dst) {
  const auto from = src.get_io();
  const auto to = dst.get_io();
  if (!from || !to) {
    return;
  }
  const auto carry = [&](const auto& decls, bool input) {
    for (const auto& d : decls) {
      const auto neo = input ? dst.get_input_pin(d.name) : dst.get_output_pin(d.name);
      if (neo.is_invalid()) {
        continue;
      }
      if (neo.attr(attrs::drive_port).has()) {
        neo.attr(attrs::drive_port).del();
      }
      if (neo.attr(attrs::pad_port).has()) {
        neo.attr(attrs::pad_port).del();
      }
      const auto name = release_pair_detail::port_name(input ? from->get_input_pin_decls() : from->get_output_pin_decls(), d.port_id);
      const auto pin = name.empty() ? hhds::Pin_class{} : input ? src.get_input_pin(name) : src.get_output_pin(name);
      if (pin.is_invalid() || !pin.attr(attrs::drive_port).has()) {
        continue;
      }
      const auto drive = pin.attr(attrs::drive_port).get();
      if (!(input ? to->has_input_with_port_id(drive) : to->has_output_with_port_id(drive))) {
        continue;
      }
      neo.attr(attrs::drive_port).set(drive);
      if (const auto pad = pin.attr(attrs::pad_port); pad.has() && to->has_input_with_port_id(pad.get())) {
        neo.attr(attrs::pad_port).set(pad.get());
      }
    }
  };
  carry(to->get_input_pin_decls(), true);
  carry(to->get_output_pin_decls(), false);
}

}  // namespace livehd::graph_util
