// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>

#include "backedit.hpp"

namespace livehd::bsyn {

// One editable site per child definition, even when the common parent
// itself is instantiated many times. A null entry means multiple sites.
using Sites = std::map<hhds::Gid, Node>;
Sites child_sites(hhds::GraphLibrary& library);

struct Link {
  Crossing record;
  std::vector<Node> up, down;  // consumer to common parent, then parent to producer
  Pin in, out, sink;
  bool packed = false;
  bool reuse = false;
};
std::optional<Link> trace_link(const Sites& sites, Pin output, Pin input, std::string_view operand, bool& repeated);
std::optional<Link> bind_link(hhds::GraphLibrary& library, const Crossing& cross, Pin output, Pin input);
bool route_link(const Link& link, std::vector<Pin>& leaves, unsigned revision);
std::vector<std::string> crossing_support(const Cut& cut, const Edit& edit, const Backseed& source, const Backseed& target, const tmap::Match_library& cells,
                                          Pin input);
}  // namespace livehd::bsyn
