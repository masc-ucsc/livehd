// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backcross.hpp"

#include <algorithm>
#include <format>
#include <iomanip>
#include <limits>
#include <ranges>
#include <sstream>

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

Pin driver(Pin sink) { return !sink.is_invalid() && sink.get_driver_pins().size() == 1 ? sink.get_driver_pin() : Pin{}; }

// Read the existing parent net only if the operand is already available
// there. An internal operand needs a fresh output on the producer.
Pin tap(Node site, Pin leaf) {
  if (!gu::is_graph_input_pin(leaf)) {
    return {};
  }
  for (const auto& p : site.get_subnode_io()->get_input_pin_decls()) {
    if (p.port_id == leaf.get_port_id() && !p.loop_break && p.bits == 1) {
      auto pin = driver(site.try_get_sink_pin(p.port_id));
      if (plain(pin) && (gu::is_graph_input_pin(pin) ? pin.get_graph()->get_io()->get_bits(pin.get_pin_name()) == 1 : gu::bits_of(pin) == 1)) {
        return pin;
      }
    }
  }
  return {};
}

bool unique(const Sites& sites, Node n) {
  const auto it = sites.find(n.get_subnode_gid());
  return it != sites.end() && !it->second.is_invalid() && it->second.get_graph() == n.get_graph() && it->second == n;
}

// Each modified child needs one binding in the parent definition. A
// repeated parent is fine because every occurrence has that same wiring.
bool plan_ports(Link& link, const Sites& sites, Pin output, bool exclusive, bool& repeated) {
  auto& x = link.record;
  const auto input = link.in;
  const auto parent = link.up.empty() ? input.get_graph() : link.up.back().get_graph();
  x.parent = parent->get_name();

  // Reuse a private, entirely scalar chain. If any reader other
  // than the chosen sink exists, leave the original chain intact.
  link.reuse = exclusive && !link.packed && !link.up.empty() && !link.down.empty() && unique(sites, link.down.back());
  x.writes_source = link.reuse || link.down.empty();
  std::vector<Pin> operands;
  for (auto sink : output.get_master_node().inp_sorted_pins()) {
    auto operand_pin = driver(sink);
    if (!plain(operand_pin)) {
      return false;
    }
    if (std::ranges::find(operands, operand_pin) == operands.end()) {
      operands.push_back(operand_pin);
      if (!link.down.empty() && tap(link.down.back(), operand_pin).is_invalid()) {
        x.writes_source = true;
      }
    }
  }
  if (operands.empty()) {
    return false;
  }
  auto written = std::span(link.down).first(link.down.size() - unsigned(!x.writes_source));
  for (auto n : written) {
    if (!unique(sites, n)) {
      repeated = true;
      return false;
    }
  }
  for (auto side : {&link.up, &link.down}) {
    for (auto n : *side) {
      const auto name = std::string(n.get_graph()->get_name());
      if (name != x.parent) {
        x.wrappers.push_back(name);
      }
    }
  }
  // Even with a shared producer, the private consumer input can
  // take the tapped operand directly. Its other readers must stay put.
  link.reuse |= !x.writes_source && !link.packed && link.up.size() == 1 && link.down.size() == 1 && input.out_edges().size() == 1;
  x.ports = (operands.size() - unsigned(link.reuse)) * (link.up.size() + written.size());
  return true;
}
}  // namespace

Sites child_sites(hhds::GraphLibrary& library) {
  Sites sites;
  for (auto gid : library.all_gids()) {
    if (!library.has_graph(gid)) {
      continue;
    }
    for (auto n : library.get_graph(gid)->body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Sub && n.get_subnode_graph()) {
        auto [it, inserted] = sites.try_emplace(n.get_subnode_gid(), n);
        if (!inserted) {
          it->second = Node{};
        }
      }
    }
  }
  return sites;
}

// Follow exactly one bit in the same direction as timing's terminal
// resolver. Reject extensions, combinational logic, ambiguous drivers
// and any path that would leave and reenter the common parent.
std::optional<Link> trace_link(const Sites& sites, Pin output, Pin input, std::string_view operand, bool& repeated) {
  if (!plain(output) || !plain(input) || input.get_graph() == output.get_graph()) {
    return {};
  }
  Link link;
  link.in = input;
  auto& x = link.record;
  x.input = operand;
  x.source = output.get_graph()->get_name();
  auto pin = input;
  int bit = 0;
  bool exclusive = true;
  std::ostringstream path;
  for (unsigned depth = 0; depth < 128; ++depth) {
    if (!plain(pin)) {
      return {};
    }
    exclusive &= pin.out_edges().size() == 1;
    if (pin.get_graph() == output.get_graph() && pin == output && bit == 0) {
      if (!plan_ports(link, sites, output, exclusive, repeated)) {
        return {};
      }
      x.route = path.str();
      return link;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (gu::is_graph_input_pin(pin)) {
      if (!link.down.empty()) {
        return {};
      }
      const auto it = sites.find(pin.get_graph()->get_gid());
      if (it == sites.end() || it->second.is_invalid()) {
        repeated |= it != sites.end();
        return {};
      }
      auto n = it->second;
      const auto& decls = n.get_subnode_io()->get_input_pin_decls();
      auto d = std::ranges::find_if(decls, [&](const auto& p) { return p.port_id == pin.get_port_id(); });
      if (n.is_loop_subnode() || d == decls.end() || d->loop_break || bit >= int(d->bits)) {
        return {};
      }
      path << " i " << std::quoted(std::string(n.get_name())) << ' ' << std::quoted(d->name) << ' ' << d->bits << ' ' << bit;
      link.packed |= d->bits != 1;
      link.up.push_back(n);
      link.sink = n.try_get_sink_pin(d->port_id);
      pin = driver(link.sink);
    } else if (op == Ntype_op::Sub) {
      auto child = node.get_subnode_graph();
      if (!child || node.is_loop_subnode()) {
        return {};
      }
      const auto& decls = child->get_io()->get_output_pin_decls();
      auto d = std::ranges::find_if(decls, [&](const auto& p) { return p.port_id == pin.get_port_id(); });
      if (d == decls.end() || d->loop_break || bit >= int(d->bits)) {
        return {};
      }
      path << " o " << std::quoted(std::string(node.get_name())) << ' ' << std::quoted(d->name) << ' ' << d->bits << ' ' << bit;
      link.packed |= d->bits != 1;
      link.down.push_back(node);
      link.out = child->get_output_pin(d->name);
      pin = driver(link.out);
    } else {
      if (bit >= gu::bits_of(pin)) {
        return {};
      }
      link.packed = true;
      if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
        auto range = gu::bit_range(node);
        if (!range) {
          return {};
        }
        auto [lo, hi] = *range;
        const bool get = op == Ntype_op::Get_mask;
        const bool value = !get && bit >= lo && bit < hi;
        if (get && bit >= hi - lo) {
          return {};
        }
        path << (get ? " g " : " s ") << lo << ' ' << hi << ' ' << bit;
        pin = driver(gu::find_sink_pin(node, value ? "value" : "a"));
        bit = get ? bit + lo : value ? bit - lo : bit;
      } else if (op == Ntype_op::SRA || op == Ntype_op::SHL) {
        auto amount = driver(gu::find_sink_pin(node, "b"));
        if (amount.is_invalid() || !amount.is_const() || !gu::const_of(amount).is_just_i64() || gu::const_of(amount).has_unknowns()) {
          return {};
        }
        const auto shift = gu::const_of(amount).to_just_i64();
        const bool left = op == Ntype_op::SHL;
        if (shift < 0 || shift > (left ? bit : std::numeric_limits<int>::max() - bit)) {
          return {};
        }
        path << (left ? " l " : " r ") << shift << ' ' << bit;
        bit += static_cast<int>(left ? -shift : shift);
        pin = driver(gu::find_sink_pin(node, "a"));
      } else if (op == Ntype_op::Concat) {
        const auto lanes = gu::concat_lanes(node);
        auto lane = std::ranges::find_if(lanes, [&](const auto& l) { return bit >= l.offset && bit - l.offset < l.width; });
        if (lane == lanes.end()) {
          return {};
        }
        path << " c " << lane->offset << ' ' << lane->width << ' ' << bit;
        const auto pid = static_cast<hhds::Port_id>(2 * std::distance(lanes.begin(), lane));
        if (driver(node.try_get_sink_pin(pid)).is_invalid() || driver(node.try_get_sink_pin(pid + 1)).is_invalid()) {
          return {};
        }
        bit -= lane->offset;
        pin = lane->value;
      } else {
        return {};
      }
    }
  }
  return {};
}

std::optional<Link> bind_link(hhds::GraphLibrary& library, const Crossing& cross, Pin output, Pin input) {
  bool repeated = false;
  auto link = trace_link(child_sites(library), output, input, cross.input, repeated);
  if (!link) {
    return {};
  }
  link->record.structure = cross.structure;
  if (link->record != cross) {
    return {};
  }
  return link;
}

// Deliver scalar operands through new ports without unpacking, rewriting
// or severing any shared bus. Only a proven private route can be reused.
bool route_link(const Link& link, std::vector<Pin>& leaves, unsigned revision) {
  size_t index = 0;
  for (auto& leaf : leaves) {
    if (leaf.get_graph()->get_name() != link.record.source) {
      continue;
    }
    if (!index && link.reuse) {
      if (link.record.writes_source) {
        link.out.del_sink(driver(link.out));
        leaf.connect_sink(link.out);
      } else {
        link.sink.del_sink(driver(link.sink));
        tap(link.down.back(), leaf).connect_sink(link.sink);
      }
      leaf = link.in;
      ++index;
      continue;
    }
    auto wire = leaf;
    for (auto site : link.down | std::views::reverse) {
      if (!link.record.writes_source && wire.get_graph() == leaf.get_graph()) {
        wire = tap(site, leaf);
        if (wire.is_invalid()) {
          return false;
        }
        continue;
      }
      auto io = site.get_subnode_io();
      auto name = port(*io, false, revision, index);
      if (!name) {
        return false;
      }
      wire.connect_sink(io->get_graph()->get_output_pin(*name));
      wire = site.create_driver_pin(*name);
      gu::set_ubits(wire, 1);
    }
    for (auto site : link.up | std::views::reverse) {
      auto io = site.get_subnode_io();
      auto name = port(*io, true, revision, index);
      if (!name) {
        return false;
      }
      wire.connect_sink(site.create_sink_pin(*name));
      wire = io->get_graph()->get_input_pin(*name);
      gu::set_ubits(wire, 1);
    }
    leaf = wire;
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
    auto keys = support_keys(*sub, part, i ? target : source, cells, i ? input : Pin{});
    if (keys.size() + i != sub->leaves.size()) {
      return {};
    }
    result.insert(result.end(), keys.begin(), keys.end());
  }
  return result;
}
}  // namespace livehd::bsyn
