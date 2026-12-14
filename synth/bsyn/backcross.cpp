// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backcross.hpp"

#include <algorithm>
#include <format>
#include <limits>

#include "node_util.hpp"

namespace livehd::bsyn {
namespace gu = graph_util;
namespace {
bool plain(Pin p) { return !p.is_invalid() && !p.is_const() && !gu::signal_roles_of(p) && !gu::preroute_net_excluded(p); }

std::optional<std::string> port(hhds::GraphIO& io, bool input, unsigned revision, size_t index) {
  const auto name = std::format("bsx_{}_{}", revision, index);
  if (io.has_input(name) || io.has_output(name)) {
    return {};
  }
  hhds::Port_id next = 1;
  for (auto pins : {&io.get_input_pin_decls(), &io.get_output_pin_decls()}) {
    for (const auto& p : *pins) {
      if (p.port_id == std::numeric_limits<hhds::Port_id>::max()) {
        return {};
      }
      next = std::max<hhds::Port_id>(next, p.port_id + 1);
    }
  }
  if (input) {
    io.add_input(name, next);
  } else {
    io.add_output(name, next);
  }
  io.set_bits(name, 1);
  io.set_unsign(name, true);
  return name;
}
}  // namespace

std::optional<Link> trace_link(Node producer, Node consumer, Pin output, Pin input) {
  if (producer.is_invalid() || consumer.is_invalid() || producer.get_graph() != consumer.get_graph() || producer.is_loop_subnode() || consumer.is_loop_subnode()
      || !plain(output) || !plain(input) || !gu::is_graph_input_pin(input) || input.out_edges().size() != 1
      || producer.get_subnode_graph().get() != output.get_graph() || consumer.get_subnode_graph().get() != input.get_graph()
      || input.get_graph() == output.get_graph()) {
    return {};
  }
  const auto name = input.get_pin_name();
  for (const auto& decl : consumer.get_subnode_io()->get_input_pin_decls()) {
    if (decl.port_id == input.get_port_id() && decl.loop_break) {
      return {};
    }
  }
  auto sink = consumer.try_get_sink_pin(input.get_port_id());
  if (consumer.get_subnode_io()->get_bits(name) != 1 || sink.is_invalid() || sink.get_driver_pins().size() != 1) {
    return {};
  }
  auto driver = sink.get_driver_pin();
  if (!plain(driver) || driver.get_master_node() != producer || gu::bits_of(driver) != 1) {
    return {};
  }
  for (const auto& decl : producer.get_subnode_io()->get_output_pin_decls()) {
    if (decl.port_id != driver.get_port_id() || decl.bits != 1 || decl.loop_break) {
      continue;
    }
    auto out = output.get_graph()->get_output_pin(decl.name);
    if (out.is_invalid() || out.get_driver_pins().size() != 1 || out.get_driver_pin() != output) {
      return {};
    }
    return Link{producer, consumer, out, driver, sink, input, driver.out_edges().size() != 1 || output.out_edges().size() != 1};
  }
  return {};
}

std::optional<Link> bind_link(hhds::GraphLibrary& library, const Crossing& cross, std::string_view module, Pin output) {
  auto a = library.find_io(cross.source), b = library.find_io(module);
  if (!a || !b || !b->get_graph() || !b->has_input(cross.input) || !a->has_output(cross.output)) {
    return {};
  }
  // A new use elsewhere since recording makes a port change unsafe.
  Node source, target;
  for (auto gid : library.all_gids()) {
    if (!library.has_graph(gid)) {
      continue;
    }
    for (auto n : library.get_graph(gid)->body().nodes()) {
      if (gu::type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      auto child = n.get_subnode_gid();
      if (child != a->get_gid() && child != b->get_gid()) {
        continue;
      }
      auto& site = child == a->get_gid() ? source : target;
      if (!site.is_invalid() || n.get_graph()->get_name() != cross.parent) {
        return {};
      }
      site = n;
    }
  }
  auto link = trace_link(source, target, output, b->get_graph()->get_input_pin(cross.input));
  if (!link || link->shared == cross.writes_source || link->out.get_pin_name() != cross.output) {
    return {};
  }
  return link;
}

// Deliver the source gate's operands to the downstream cover. For a private
// edge, reuse the old wire for operand zero and add scalar ports for the rest.
// For a shared edge, tap the parent's existing input drivers. Never change
// the shared definition or disconnect its other readers.
bool route_link(const Link& link, std::vector<Pin>& leaves, unsigned revision) {
  auto a = link.producer.get_subnode_io(), b = link.consumer.get_subnode_io();
  size_t index = 0;
  for (auto& leaf : leaves) {
    if (leaf.get_graph() != link.out.get_graph()) {
      continue;
    }
    Pin wire;
    if (link.shared) {
      if (!gu::is_graph_input_pin(leaf) || a->get_bits(leaf.get_pin_name()) != 1) {
        return false;
      }
      auto incoming = link.producer.try_get_sink_pin(leaf.get_port_id());
      if (incoming.is_invalid() || incoming.get_driver_pins().size() != 1 || !plain(incoming.get_driver_pin())) {
        return false;
      }
      wire = incoming.get_driver_pin();
    } else if (!index) {
      link.out.del_sink(link.out.get_driver_pin());
      leaf.connect_sink(link.out);
      wire = link.driver;
    } else {
      auto name = port(*a, false, revision, index);
      if (!name) {
        return false;
      }
      leaf.connect_sink(a->get_graph()->get_output_pin(*name));
      wire = link.producer.create_driver_pin(*name);
      gu::set_ubits(wire, 1);
    }
    if (!index) {
      if (link.shared) {
        link.sink.del_sink(link.driver);
        wire.connect_sink(link.sink);
      }
      leaf = link.in;
    } else {
      auto name = port(*b, true, revision, index);
      if (!name) {
        return false;
      }
      wire.connect_sink(link.consumer.create_sink_pin(*name));
      leaf = b->get_graph()->get_input_pin(*name);
      gu::set_ubits(leaf, 1);
    }
    ++index;
  }
  return index > 0;
}

// Each half uses its own subject and port namespace. The intermediate
// value is verified by trace_link and replaced by its complete function.
std::vector<std::string> crossing_support(const Cut& cut, const Edit& edit, const Backseed& source, const Backseed& target, const tmap::Match_library& cells,
                                          Pin input) {
  std::vector<std::string> result;
  for (unsigned i = 0; i < 2; ++i) {
    Edit part;
    part.cone.push_back(edit.cone[i]);
    auto sub = read_cut({cut.outputs[i].get_master_node()}, part.cone, cells);
    if (!sub) {
      return {};
    }
    auto keys = support_keys(*sub, part, i ? target : source, cells);
    if (keys.size() != sub->leaves.size()) {
      return {};
    }
    for (unsigned j = 0; j < keys.size(); ++j) {
      if (!i || sub->leaves[j] != input) {
        result.push_back(std::move(keys[j]));
      }
    }
  }
  return result;
}
}  // namespace livehd::bsyn
