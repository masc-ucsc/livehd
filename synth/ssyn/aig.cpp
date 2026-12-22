// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "aig.hpp"

#include <algorithm>
#include <compare>

namespace livehd::ssyn {
namespace {
using tmap::Cut;

// Keep both phases available. Rank supports by the depth and shared
// logic they leave below the cut, independent of pin order or strength.
// Even an unmatched cut can merge into a matched cut at its parent.
class Frontier {
  struct Cost {
    float depth = 0;  // cell levels, on top of the arrival of a late source
    float flow = 0;
    unsigned uses = 0;
  };
  struct Rank {
    bool unmatched;
    float depth;
    float flow;
    size_t index;
    auto operator<=>(const Rank&) const = default;
  };
  const tmap::Match_library& lib;
  const unsigned limit;
  std::vector<Cost> costs;
  std::vector<Rank> order;
  std::vector<Cut> kept;

public:
  Frontier(const tmap::Subject& aig, const tmap::Match_library& library, const tmap::Map_options& options)
      : lib(library), limit(options.cut_limit), costs(aig.nodes.size()) {
    const double unit = library.timed() ? library.gate(library.inverter()).delay[0] : 0;
    for (size_t i = 0; unit > 0 && i < options.arrival.size() && i < aig.sources.size(); ++i) {
      costs[aig.sources[i]].depth = static_cast<float>(options.arrival[i] / unit);
    }
    for (const auto& n : aig.nodes) {
      if (n.kind == tmap::Subject::Kind::and2) {
        for (auto lit : n.in) {
          ++costs[lit / 2].uses;
        }
      }
    }
    for (auto lit : aig.outputs) {
      if (lit != tmap::Subject::kUndriven) {
        ++costs[lit / 2].uses;
      }
    }
  }

  void select(uint32_t node, std::vector<Cut>& cuts) {
    order.clear();
    for (size_t i = 0; i < cuts.size(); ++i) {
      const auto& cut = cuts[i];
      Rank rank{lib.matches_or_tied(cut.truth, cut.k).empty() && lib.matches_or_tied(~cut.truth, cut.k).empty(), 1, 1, i};
      for (unsigned k = 0; k < cut.k; ++k) {
        const auto& input = costs[cut.leaves[k]];
        rank.depth = std::max(rank.depth, input.depth + 1);
        rank.flow += input.flow;
      }
      order.push_back(rank);
    }
    std::ranges::sort(order);
    auto& cost = costs[node];
    cost.depth = order.front().depth;
    cost.flow = order.front().flow / std::max(cost.uses, 1u);
    kept.clear();
    kept.push_back(cuts.front());  // AND is always realizable in at least one phase.
    for (auto rank : order) {
      if (kept.size() > limit) {
        break;
      }
      const auto& cut = cuts[rank.index];
      if (rank.index && !std::ranges::any_of(kept, [&](const Cut& other) {
            return other.k == cut.k && std::equal(other.leaves.begin(), other.leaves.begin() + cut.k, cut.leaves.begin());
          })) {
        kept.push_back(cut);
      }
    }
    cuts.swap(kept);
  }
};
}  // namespace

tmap::Map_result map_aig(const tmap::Subject& aig, const tmap::Match_library& library, const tmap::Map_options& options) {
  if (!aig.choices.empty() || std::ranges::any_of(aig.nodes, [](const auto& n) { return n.kind == tmap::Subject::Kind::xor2; })) {
    tmap::Map_result error;
    error.reason = "SSyn requires an optimized AND/inverter graph";
    return error;
  }
  Frontier frontier(aig, library, options);
  auto binding = options;
  binding.select_cuts = [&](uint32_t node, std::vector<Cut>& cuts) { frontier.select(node, cuts); };
  return tmap::map(aig, library, binding);
}
}  // namespace livehd::ssyn
