// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>

#include "cell.hpp"
#include "node_util.hpp"

namespace livehd::graph_util {

// The DRIVEN sink pin of `node` at port `pid`, or an invalid pin when that port
// carries no driver.
//
// ONE DRIVER PER SINK PIN, so "the edge into pid" and "the pin at pid" are the
// same thing and the answer is a pin, not an edge. inp_sorted_pins() is a
// read-only view over live storage, so a mutating caller re-drives AFTER the
// walk has ended.
[[nodiscard]] inline hhds::Pin_class driven_sink_at(const hhds::Node_class& node, uint64_t pid) {
  for (auto sink : node.inp_sorted_pins()) {
    if (static_cast<uint64_t>(sink.get_port_id()) == pid) {
      return sink;
    }
  }
  return hhds::Pin_class{};
}

// TRUE when `a` and `b` compute the same value: one driver, equal constants,
// the same combinational cell over pairwise-equal operands, or (`reads_agree`)
// two reads of one memory at equal addresses. A re-evaluated expression is two
// cells, not one pin: prp2lnast lowers the index of `mem[a + 1]#[..] = v` once
// for the element read and again for the store, with no write in between, which
// is what makes two reads of one memory equal there. A caller that cannot rule
// out a write between the two reads clears `reads_agree`.
[[nodiscard]] inline bool same_value(const hhds::Pin_class& a, const hhds::Pin_class& b, int depth = 8, bool reads_agree = true) {
  if (a == b) {
    return true;
  }
  if (a.is_invalid() || b.is_invalid() || depth == 0) {
    return false;
  }
  if (a.is_const() || b.is_const()) {
    return a.is_const() && b.is_const() && const_of(a).same_repr(const_of(b));
  }
  const auto na = a.get_master_node();
  const auto nb = b.get_master_node();
  const auto op = type_op_of(na);
  if (reads_agree && op == Ntype_op::Memory && na == nb) {
    // Read port k drives dout pid k and takes its address at pid k * stride.
    const auto stride = static_cast<uint64_t>(Ntype::Memory_port_stride);
    const auto sa = driven_sink_at(na, static_cast<uint64_t>(a.get_port_id()) * stride);
    const auto sb = driven_sink_at(nb, static_cast<uint64_t>(b.get_port_id()) * stride);
    return !sa.is_invalid() && !sb.is_invalid() && same_value(sa.get_driver_pin(), sb.get_driver_pin(), depth - 1, reads_agree);
  }
  if (!Ntype::is_comb(op) || op != type_op_of(nb) || a.get_port_id() != b.get_port_id() || bits_of(a) != bits_of(b) || is_unsign(a) != is_unsign(b)) {
    return false;
  }
  const auto sa = na.inp_pins_snapshot();
  const auto sb = nb.inp_pins_snapshot();
  if (sa.size() != sb.size()) {
    return false;
  }
  for (size_t p = 0; p < sa.size(); ++p) {
    const auto da = sa[p].get_driver_pins();
    const auto db = sb[p].get_driver_pins();
    if (sa[p].get_port_id() != sb[p].get_port_id() || da.size() != db.size()) {
      return false;
    }
    for (size_t i = 0; i < da.size(); ++i) {
      if (!same_value(da[i], db[i], depth - 1, reads_agree)) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace livehd::graph_util
