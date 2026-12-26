// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "gate_view.hpp"
#include "hhds/graph.hpp"

namespace livehd::bsyn {

// The wires that edits across the children of a module made in it.
//
// Such an edit moves logic from one child to another. It can add ports to both, connect a port to another net, and send another
// signal through a port that only the two use. All of it follows from the two children and the nets that they read. So when the
// module itself comes out differently in a later run, the same edits hold in it if these children read the same nets as before,
// and if no other reader came to a net that they had for themselves.
class Cross_wires {
public:
  using Names = std::set<std::string, std::less<>>;
  // `mapped` and `finished` are the module of the last run, without the edits and with them. `children`: all that the edits
  // changed. None: the edits do not hold in `now`.
  static std::optional<Cross_wires> find(hhds::Graph& now, hhds::Graph& mapped, hhds::Graph& finished, const Names& children, const Cell_functions& functions);
  // Changes the graph of `now`, whose children have the ports of the edits by then.
  void connect() const;

private:
  struct Wire {
    hhds::Node_class to;
    std::string port;
    hhds::Pin_class from;  // or, when invalid, a port of a child
    hhds::Node_class child;
    std::string child_port;
    uint32_t bits = 1;
  };
  std::vector<Wire> wires_;
};

}  // namespace livehd::bsyn
