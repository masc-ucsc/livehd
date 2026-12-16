// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// HDL readers can name even a temporary register. Build the actual anonymous
// source once and call it twice, keeping the original definition for LEC.
#include <iostream>
#include <string_view>

#include "graph_library_singleton.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;

int main(int argc, char** argv) {
  const bool drop_hold = argc == 3 && std::string_view(argv[2]) == "--drop-hold";
  if (argc != 2 && !drop_hold) {
    return 1;
  }
  auto& library = livehd::Hhds_graph_library::instance(argv[1]);
  const auto make = [&](const char* name, bool parent) {
    auto io = library.create_io(name);
    io->add_input("clk", 1);
    io->add_input("rst", 2);
    io->add_input("advance", 3);
    io->add_input("d", 4);
    io->add_output("q", 5);
    for (std::string_view port : {"clk", "rst", "advance", "d", "q"}) {
      io->set_bits(port, port == "d" || port == "q" ? 8 : 1);
      io->set_unsign(port, true);
    }
    if (parent) {
      io->add_output("other", 6);
      io->set_bits("other", 8);
      io->set_unsign("other", true);
    }
    return io->create_graph();
  };
  auto child = make("bank", false);
  auto reg = gu::create_typed_node(*child, Ntype_op::Flop);
  auto q = reg.create_driver_pin(0);
  gu::set_ubits(q, 8);
  child->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(reg, "clock_pin"));
  child->get_input_pin("rst").connect_sink(gu::setup_sink_by_name(reg, "reset_pin"));
  child->get_input_pin("advance").connect_sink(gu::setup_sink_by_name(reg, "enable"));
  child->get_input_pin("d").connect_sink(gu::setup_sink_by_name(reg, "din"));
  gu::create_const(*child, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(reg, "initial"));
  q.connect_sink(child->get_output_pin("q"));

  auto top = make("top", true);
  for (bool right : {false, true}) {
    auto call = gu::create_typed_node(*top, Ntype_op::Sub);
    call.set_name(right ? "right" : "left");
    call.set_subnode(child->get_io());
    for (std::string_view port : {"clk", "rst", "advance", "d"}) {
      auto input = top->get_input_pin(port);
      auto driver = drop_hold && right && port == "advance" ? gu::create_const(*top, *Dlop::create_integer(1)) : input;
      driver.connect_sink(call.create_sink_pin(input.get_port_id()));
    }
    auto output = call.create_driver_pin(5);
    gu::set_ubits(output, 8);
    output.connect_sink(top->get_output_pin(right ? "other" : "q"));
  }
  livehd::Hhds_graph_library::save(argv[1]);
  std::cout << gu::wire_name(q) << ' ' << reg.get_debug_nid() << '\n';
}
