// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "backedit.hpp"

namespace livehd::bsyn {

// One scalar link between two sibling definitions. No live graph handles
// survive the trial or enter the workdir.
struct Link {
  Node producer, consumer;
  Pin out, driver, sink, in;
  bool shared;
};
std::optional<Link> trace_link(Node producer, Node consumer, Pin output, Pin input);
std::optional<Link> bind_link(hhds::GraphLibrary& library, const Crossing& cross, std::string_view module, Pin output);
bool route_link(const Link& link, std::vector<Pin>& leaves, unsigned revision);
std::vector<std::string> crossing_support(const Cut& cut, const Edit& edit, const Backseed& source, const Backseed& target, const tmap::Match_library& cells,
                                          Pin input);
}  // namespace livehd::bsyn
