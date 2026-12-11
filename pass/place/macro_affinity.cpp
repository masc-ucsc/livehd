// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_affinity.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>

namespace livehd::placement {
namespace dp = DreamPlace::native;

void validate_macro_affinity_options(const Macro_affinity_options& o) {
  const auto finite = [](double v) { return std::isfinite(v); };
  if (!finite(o.weight) || o.weight < 0 || o.weight > 1000) {
    throw std::invalid_argument("synth.place.macro.affinity.weight must be in [0,1000]");
  }
  if (!finite(o.max_share) || o.max_share < 0 || o.max_share > 1000) {
    throw std::invalid_argument("synth.place.macro.affinity.max_share must be in [0,1000] (0: no cap)");
  }
  if (o.max_stages < 0 || o.max_stages > 8) {
    throw std::invalid_argument("synth.place.macro.affinity.max_stages must be in [0,8]");
  }
  if (o.max_hops < 1 || o.max_hops > 256) {
    throw std::invalid_argument("synth.place.macro.affinity.max_hops must be in [1,256]");
  }
  if (!finite(o.stage_decay) || o.stage_decay <= 0 || o.stage_decay > 1) {
    throw std::invalid_argument("synth.place.macro.affinity.stage_decay must be in (0,1]");
  }
  if (o.max_fanout < 2 || o.max_fanout > 1024) {
    throw std::invalid_argument("synth.place.macro.affinity.max_fanout must be in [2,1024]");
  }
  if (!finite(o.bit_cap) || o.bit_cap <= 0 || o.bit_cap > 1e6) {
    throw std::invalid_argument("synth.place.macro.affinity.bit_cap must be in (0,1e6]");
  }
  if (o.max_visits < 1) {
    throw std::invalid_argument("synth.place.macro.affinity.max_visits must be positive");
  }
}

namespace {
struct Arrival {
  int    nets   = 0;
  double bits   = 0;
  int    stages = 0, hops = 0;
};
}  // namespace

Macro_affinity_report macro_affinity(const dp::Design& d, const std::vector<Affinity_kind>& kind, const std::vector<std::uint8_t>& undirected,
                                     const Macro_affinity_options& options) {
  validate_macro_affinity_options(options);
  const int nodes = static_cast<int>(kind.size());
  const int nets  = static_cast<int>(d.flat_net2pin_start.size()) - 1;
  if (nodes != static_cast<int>(d.node_x.size()) || nets < 0) {
    throw std::invalid_argument("macro affinity: node roles do not match the design");
  }
  if (!undirected.empty() && static_cast<int>(undirected.size()) != nets) {
    throw std::invalid_argument("macro affinity: undirected flags do not match the design nets");
  }
  Macro_affinity_report report;
  std::vector<int> macro_index(nodes, -1), macros;
  for (int i = 0; i < nodes; ++i) {
    if (kind[i] == Affinity_kind::macro) {
      macro_index[i] = static_cast<int>(macros.size());
      macros.push_back(i);
    }
  }
  report.macros = static_cast<int>(macros.size());
  const auto active = [&](int n) { return d.net_mask.empty() || d.net_mask[n]; };
  const auto pin_node = [&](int p) { return d.pin2node[d.flat_net2pin[p]]; };
  // Followable nets and, per node, the followable nets it drives (CSR).
  std::vector<std::uint8_t> follow(std::max(nets, 0), 0);
  std::vector<int>          out_start(nodes + 1, 0), out_nets;
  for (int n = 0; n < nets; ++n) {
    const int begin = d.flat_net2pin_start[n], end = d.flat_net2pin_start[n + 1];
    if (!active(n) || end - begin < 2) {
      continue;
    }
    bool io = false, touches_macro = false;
    for (int p = begin; p < end; ++p) {
      io |= kind[pin_node(p)] == Affinity_kind::io;
      touches_macro |= kind[pin_node(p)] == Affinity_kind::macro;
    }
    report.real_nets += touches_macro;
    follow[n] = !io && end - begin <= options.max_fanout;
  }
  const auto drives = [&](int n, auto&& visit) {
    const int begin = d.flat_net2pin_start[n], end = d.flat_net2pin_start[n + 1];
    if (undirected.empty() || !undirected[n]) {
      visit(pin_node(begin));
      return;
    }
    for (int p = begin; p < end; ++p) {
      const int node = pin_node(p);
      bool      repeated = false;  // a node with two pins on the net drives it once
      for (int q = begin; q < p && !repeated; ++q) {
        repeated = pin_node(q) == node;
      }
      if (!repeated) {
        visit(node);
      }
    }
  };
  for (int n = 0; n < nets; ++n) {
    if (follow[n]) {
      drives(n, [&](int node) { ++out_start[node + 1]; });
    }
  }
  for (int i = 0; i < nodes; ++i) {
    out_start[i + 1] += out_start[i];
  }
  out_nets.resize(out_start[nodes]);
  {
    auto cursor = out_start;
    for (int n = 0; n < nets; ++n) {
      if (follow[n]) {
        drives(n, [&](int node) { out_nets[cursor[node]++] = n; });
      }
    }
  }
  // One forward trace per source macro. Each stage is a breadth-first search over at most max_hops nets; a register it
  // reaches seeds the next stage. A node is claimed once per source, at the first stage and hop that reach it.
  struct Item {
    int node, hops, total;
  };
  std::vector<std::uint32_t> seen(nodes, 0);
  std::uint32_t              epoch = 0;
  std::vector<Arrival>       arrival(macros.size());
  std::vector<int>           touched;
  std::map<std::pair<int, int>, Macro_affinity_pair> pairs;
  std::vector<Item>          current, next_stage;
  for (const int source : macros) {
    ++epoch;
    seen[source] = epoch;
    touched.clear();
    current.assign(1, Item{source, 0, 0});
    int64_t visits = 0;
    bool    stop   = false;
    for (int stage = 0; stage <= options.max_stages && !current.empty() && !stop; ++stage) {
      const double stage_factor = std::pow(options.stage_decay, stage);
      next_stage.clear();
      for (size_t head = 0; head < current.size() && !stop; ++head) {
        const Item u = current[head];
        for (int k = out_start[u.node]; k < out_start[u.node + 1] && !stop; ++k) {
          const int n = out_nets[k];
          for (int p = d.flat_net2pin_start[n]; p < d.flat_net2pin_start[n + 1]; ++p) {
            const int v = pin_node(p);
            if (v == u.node || v == source) {
              continue;
            }
            const auto role = kind[v];
            if (role == Affinity_kind::macro) {
              auto& a = arrival[macro_index[v]];
              if (a.nets == 0) {
                touched.push_back(macro_index[v]);
                a.stages = stage;
                a.hops   = u.total + 1;
              }
              ++a.nets;
              a.bits += stage_factor * 4. / (3. + u.total + 1);
              continue;
            }
            if ((role != Affinity_kind::logic && role != Affinity_kind::reg) || seen[v] == epoch) {
              continue;
            }
            seen[v] = epoch;
            if (++visits > options.max_visits) {
              stop = true;
              break;
            }
            if (role == Affinity_kind::reg) {
              if (stage < options.max_stages) {
                next_stage.push_back(Item{v, 0, u.total + 1});
              }
            } else if (u.hops + 1 < options.max_hops) {
              current.push_back(Item{v, u.hops + 1, u.total + 1});
            }
          }
        }
      }
      std::swap(current, next_stage);
    }
    report.visits += std::min(visits, options.max_visits);
    report.truncated += stop;
    for (const int t : touched) {
      auto&       a      = arrival[t];
      const int   target = macros[t];
      const auto  key    = std::minmax(source, target);
      auto&       pair   = pairs[{key.first, key.second}];
      if (pair.nets == 0 || std::pair{a.stages, a.hops} < std::pair{pair.stages, pair.hops}) {
        pair.stages = a.stages;
        pair.hops   = a.hops;
      }
      pair.first  = key.first;
      pair.second = key.second;
      pair.nets += a.nets;
      pair.bits += a.bits;
      a = Arrival{};
    }
  }
  for (auto& [key, pair] : pairs) {
    pair.bits   = std::min(pair.bits, options.bit_cap);
    pair.weight = options.weight * pair.bits;
    report.total_weight += pair.weight;
    report.pairs.push_back(pair);
  }
  if (options.max_share > 0 && report.total_weight > options.max_share * report.real_nets) {
    report.scale = report.total_weight > 0 ? options.max_share * report.real_nets / report.total_weight : 1;
    report.total_weight = 0;
    for (auto& pair : report.pairs) {
      pair.weight *= report.scale;
      report.total_weight += pair.weight;
    }
  }
  return report;
}

std::vector<dp::PairAnchor> macro_affinity_anchors(const Macro_affinity_report& report) {
  std::vector<dp::PairAnchor> anchors;
  anchors.reserve(report.pairs.size());
  for (const auto& pair : report.pairs) {
    if (pair.weight > 0) {
      anchors.push_back(dp::PairAnchor{pair.first, pair.second, pair.weight});
    }
  }
  return anchors;
}
}  // namespace livehd::placement
