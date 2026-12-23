// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "xag_lnet.hpp"

#include <functional>

namespace livehd::xag {

Xag_region import_lnet(const synth::Lnet& net, Budget& work, uint32_t max_nodes) {
  Xag_region out;
  if (max_nodes == 0) {
    out.reason = "invalid XAG node budget";
    return out;
  }
  if (net.size() > max_nodes) {
    out.status = Status::search_exhausted;
    out.reason = "source node budget";
    return out;
  }
  out.original_nodes.resize(net.size());
  std::vector<bool> assigned(net.size());
  const auto source = [&](synth::Lid id, const std::string& name) {
    if (id >= net.size() || assigned[id] || net.kind(id) != synth::Lnet::Kind::source) {
      return false;
    }
    out.original_nodes[id] = out.graph.input(name);
    assigned[id] = true;
    return true;
  };
  for (const auto& pi : net.inputs()) {
    if (!work.spend()) {
      out.status = Status::search_exhausted;
      out.reason = "source import budget";
      return out;
    }
    if (!source(pi.node, pi.name)) {
      out.reason = "invalid Lnet input";
      return out;
    }
    out.inputs.push_back(out.original_nodes[pi.node]);
  }
  for (const auto& latch : net.latches()) {
    if (!work.spend()) {
      out.status = Status::search_exhausted;
      out.reason = "state import budget";
      return out;
    }
    if (!source(latch.q, latch.name) || latch.d >= net.size()) {
      out.reason = "invalid Lnet state boundary";
      return out;
    }
    out.state.push_back({latch.name, latch.init, out.original_nodes[latch.q], {}});
  }
  for (synth::Lid id = 0; id < net.size(); ++id) {
    if (!work.spend() || out.graph.size() > max_nodes) {
      out.status = Status::search_exhausted;
      out.reason = "XAG construction budget";
      return out;
    }
    if (net.kind(id) == synth::Lnet::Kind::constant) {
      out.original_nodes[id] = out.graph.constant(net.eval(id, 0));
    } else if (net.kind(id) == synth::Lnet::Kind::source) {
      if (!assigned[id]) {
        out.reason = "Lnet source has no boundary identity";
        return out;
      }
    } else {
      for (auto in : net.fanins(id)) {
        if (in >= id || !assigned[in]) {
          out.reason = "Lnet is not topologically ordered";
          return out;
        }
      }
      // Local Shannon construction is bounded by Lnet's eight-input table,
      // never by the potentially huge support of the surrounding cone.
      bool admitted = true;
      const auto build = [&](auto&& self, uint32_t variable, uint32_t assignment) -> Xsignal {
        if (!work.spend() || out.graph.size() >= max_nodes) {
          admitted = false;
          return {};
        }
        if (variable == net.fanin_count(id)) {
          return out.graph.constant(net.eval(id, assignment));
        }
        const auto lo = self(self, variable + 1, assignment);
        if (!admitted) {
          return {};
        }
        const auto hi = self(self, variable + 1, assignment | (1U << variable));
        if (!admitted) {
          return {};
        }
        return out.graph.mux(out.original_nodes[net.fanin(id, variable)], hi, lo);
      };
      out.original_nodes[id] = build(build, 0, 0);
      if (!admitted || out.graph.size() > max_nodes) {
        out.status = Status::search_exhausted;
        out.reason = "XAG construction budget";
        return out;
      }
    }
    assigned[id] = true;
  }
  for (size_t i = 0; i < out.state.size(); ++i) {
    out.state[i].d = out.original_nodes[net.latches()[i].d];
  }
  for (const auto& po : net.outputs()) {
    if (po.node >= net.size()) {
      out.reason = "invalid Lnet output";
      return out;
    }
    out.outputs.push_back({po.name, out.original_nodes[po.node]});
  }
  out.status = Status::feasible;
  return out;
}

}  // namespace livehd::xag
