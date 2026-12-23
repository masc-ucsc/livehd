// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "custom_cells.hpp"

#include <algorithm>
#include <format>
#include <memory>
#include <stdexcept>

namespace livehd::placement {
namespace {
bool same_pins(const hhds::GraphIO& a, const hhds::GraphIO& b) {
  const auto same = [](const auto& x, const auto& y) {
    return x.size() == y.size() && std::equal(x.begin(), x.end(), y.begin(), [](const auto& p, const auto& q) {
             return p.name == q.name && p.port_id == q.port_id && p.loop_break == q.loop_break && p.bits == q.bits && p.unsign == q.unsign;
           });
  };
  return same(a.get_input_pin_decls(), b.get_input_pin_decls()) && same(a.get_output_pin_decls(), b.get_output_pin_decls());
}
// The body-less declaration `name` with like's pins, existing or new.
std::shared_ptr<hhds::GraphIO> clone_declaration(hhds::GraphLibrary& library, const hhds::GraphIO& like, const std::string& name) {
  if (const auto existing = library.find_io(name)) {
    if (existing->has_graph() || !same_pins(*existing, like)) {
      throw std::invalid_argument("a different declaration already owns custom cell " + name);
    }
    return existing;
  }
  auto io = library.create_io(name);
  for (const auto& pin : like.get_input_pin_decls()) {
    io->add_input(pin.name, pin.port_id, pin.loop_break);
  }
  for (const auto& pin : like.get_output_pin_decls()) {
    io->add_output(pin.name, pin.port_id, pin.loop_break);
  }
  for (const auto* decls : {&like.get_input_pin_decls(), &like.get_output_pin_decls()}) {
    for (const auto& pin : *decls) {
      if (pin.bits != 0) {
        io->set_bits(pin.name, pin.bits);
      }
      io->set_unsign(pin.name, pin.unsign);
    }
  }
  return io;
}
}  // namespace

void change_custom_declaration(hhds::Node_class node, const std::string& name) {
  const auto io = node.get_subnode_io();
  if (!io || io->has_graph() || name.empty()) {
    throw std::invalid_argument(std::format("instance {} is not of a body-less custom cell", node.get_name()));
  }
  if (io->get_name() != name) {
    node.set_subnode(clone_declaration(*node.get_graph()->get_io()->get_library(), *io, name));
  }
}
}  // namespace livehd::placement
