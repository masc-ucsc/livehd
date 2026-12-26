// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "register_lanes.hpp"

#include "attr_carry.hpp"
#include "bus_name.hpp"
#include "inline_sub.hpp"
#include "node_util.hpp"

namespace livehd::graph_util {

static void carry_color(const hhds::Node_class& from, const hhds::Node_class& to) {
  if (has_color(from)) {
    set_color(to, color_of(from));
  }
}

bool split_register_lanes(hhds::Graph& graph, const hhds::Node_class& node, int64_t hi, const std::function<bool(int64_t)>& keep,
                          std::vector<hhds::Pin_class>* pins, std::span<const Register_write> writes) {
  if (type_op_of(node) != Ntype_op::Flop || hi <= 0) {
    return false;
  }
  const auto width = bits_of(node.get_driver_pin(0));
  if (hi > width || (!writes.empty() && writes.size() != static_cast<size_t>(hi))) {
    return false;
  }
  const auto observed = [&](int64_t bit) { return bit < hi && (!keep || keep(bit)); };
  auto q = node.create_driver_pin(0);
  const bool sign = !is_unsign(q) && observed(width - 1);
  if (sign && keep) {
    return false;
  }
  for (auto name : {"pipe_min", "pipe_max"}) {
    const auto depth = get_driver_of_sink_name(node, name);
    if (!depth.is_invalid() && (!depth.is_const() || const_of(depth).has_unknowns() || !const_of(depth).is_just_i64() || const_of(depth).to_just_i64() != 1)) {
      return false;
    }
  }
  const auto din = get_driver_of_sink_name(node, "din");
  const auto initial = get_driver_of_sink_name(node, "initial");
  if (din.is_invalid() || (!initial.is_invalid() && (!initial.is_const() || const_of(initial).has_unknowns()))
      || (din.is_const() && const_of(din).has_unknowns())) {
    return false;
  }
  const std::string base = wire_name(q);
  const auto lsb = node.attr(attrs::packed_lsb).get_or(0);
  const auto din_pid = static_cast<hhds::Port_id>(Ntype::get_sink_pid(Ntype_op::Flop, "din"));
  const auto enable_pid = static_cast<hhds::Port_id>(Ntype::get_sink_pid(Ntype_op::Flop, "enable"));
  const auto initial_pid = static_cast<hhds::Port_id>(Ntype::get_sink_pid(Ntype_op::Flop, "initial"));
  std::vector<hhds::Pin_class> bit_q(static_cast<size_t>(hi));
  for (int64_t i = 0; i < hi; ++i) {
    if (!observed(i)) {
      continue;
    }
    auto bit = create_typed_node(graph, Ntype_op::Flop);
    carry_node_attrs(node, bit);
    carry_srcid(node, bit);
    if (lsb != 0) {
      bit.attr(attrs::packed_lsb).del();  // the scalar name already includes the index
    }
    const auto name = livehd::bus_name::bit(base, livehd::bus_name::declared_index(lsb, i));
    bit.attr(hhds::attrs::name).set(name);
    for (auto sink : node.inp_pins_snapshot()) {
      if (sink.get_port_id() == din_pid || sink.get_port_id() == initial_pid || (!writes.empty() && sink.get_port_id() == enable_pid)) {
        continue;
      }
      for (auto drv : sink.get_driver_pins()) {
        setup_sink_pid(bit, sink.get_port_id()).connect_driver(drv);
      }
    }
    auto source = din;
    int offset = static_cast<int>(i);
    if (!writes.empty()) {
      const auto& write = writes[i];
      source = write.data;
      offset = write.offset;
      if (!write.enable.is_invalid()) {
        setup_sink_pid(bit, enable_pid).connect_driver(write.enable);
      }
    }
    hhds::Pin_class d;
    if (source.is_const()) {
      d = create_const(graph, *const_of(source).get_mask_op_opt(offset, offset + 1));
    } else {
      auto get = create_get_mask(graph, source, offset);
      carry_color(node, get);
      d = get.create_driver_pin(0);
      set_ubits(d, 1);
    }
    setup_sink_pid(bit, din_pid).connect_driver(d);
    if (!initial.is_invalid()) {
      setup_sink_pid(bit, initial_pid).connect_driver(create_const(graph, *Dlop::create_integer(const_of(initial).bit_test(static_cast<int>(i)) ? 1 : 0)));
    }
    auto bq = bit.create_driver_pin(0);
    carry_pin_attrs(q, bq);
    set_ubits(bq, 1);
    set_pin_name(bq, name);
    bit_q[static_cast<size_t>(i)] = bq;
  }
  // MSB-first lanes: a run of unobserved bits is one constant-zero lane.
  auto concat = create_typed_node(graph, Ntype_op::Concat);
  carry_color(node, concat);
  size_t lane = 0;
  auto put = [&](const hhds::Pin_class& value, int64_t w) {
    setup_sink_pid(concat, static_cast<hhds::Port_id>(2 * lane)).connect_driver(value);
    setup_sink_pid(concat, static_cast<hhds::Port_id>(2 * lane + 1)).connect_driver(create_const(graph, *Dlop::create_integer(w)));
    ++lane;
  };
  for (int64_t i = hi - 1; i >= 0;) {
    if (observed(i)) {
      put(bit_q[static_cast<size_t>(i)], 1);
      --i;
      continue;
    }
    int64_t run = 0;
    while (i - run >= 0 && !observed(i - run)) {
      ++run;
    }
    put(create_const(graph, *Dlop::create_integer(0)), run);
    i -= run;
  }
  auto whole = concat.create_driver_pin(0);
  set_ubits(whole, static_cast<int32_t>(hi));
  // The scalar flops and concat are unsigned. Restore the original Q
  // interpretation for comparisons and readers wider than the word.
  if (sign) {
    whole = fit_to_port(graph, whole, static_cast<int>(width), true);
    carry_color(node, whole.get_master_node());
  }
  std::vector<hhds::Pin_class> readers;
  for (auto edge : q.out_edges()) {
    readers.push_back(edge.sink);
  }
  for (const auto& sink : readers) {
    sink.del_sink(q);
    whole.connect_sink(sink);
  }
  drop_drivers(node);
  node.del_node();
  if (pins) {
    *pins = std::move(bit_q);
  }
  return true;
}

std::vector<hhds::Pin_class> split_register_bits(hhds::Graph& graph, const hhds::Node_class& node) {
  std::vector<hhds::Pin_class> pins;
  if (type_op_of(node) == Ntype_op::Flop) {
    const auto width = bits_of(node.get_driver_pin(0));
    if (width > 1 && width <= 1024) {
      split_register_lanes(graph, node, width, {}, &pins);
    }
  }
  return pins;
}

}  // namespace livehd::graph_util
