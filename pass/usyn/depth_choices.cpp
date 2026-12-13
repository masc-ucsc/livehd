// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "depth_choices.hpp"

#include <algorithm>
#include <numeric>

#include "function.hpp"
#include "npn4.hpp"
#include "xag_choice.hpp"
#include "xag_lnet.hpp"
#include "xag_representations.hpp"

namespace livehd::usyn {
namespace {
// Make the select the last operation, with the two cofactors available in
// parallel. Folding constant branches here leaves unate gates visible to tmap.
Xsignal split(Xag& g, Xsignal select, Xsignal hi, Xsignal lo) {
  if (hi == lo) {
    return hi;
  }
  if (hi == ~lo) {
    return g.lxor(select, lo);
  }
  if (!hi.id) {
    return hi.inverted ? g.lor(select, lo) : g.land(~select, lo);
  }
  if (!lo.id) {
    return lo.inverted ? g.lor(~select, hi) : g.land(select, hi);
  }
  return g.lor(g.land(select, hi), g.land(~select, lo));
}
}  // namespace

std::optional<synth::Lnet> depth_choices(const synth::Cut_choices::Truth& truth, std::span<const float> arrivals, uint64_t& credits) {
  const auto k = static_cast<unsigned>(arrivals.size());
  if (k < 3 || k > 8) {
    return {};
  }
  Budget work{std::min<uint64_t>(credits, 65536)};
  const auto build = [&]() -> std::optional<synth::Lnet> {
    if (!work.spend((1u << k) * k)) {
      return {};
    }
    Xag_region r;
    auto& g = r.graph;
    std::vector<Id> basis;
    for (unsigned i = 0; i < k; ++i) {
      r.inputs.push_back(g.input(std::to_string(i)));
      basis.push_back(r.inputs.back().id);
    }
    Truth_table fn(k);
    for (uint32_t x = 0; x < (1u << k); ++x) {
      fn.set(x, truth[x]);
    }
    std::vector<unsigned> order(k);
    std::iota(order.begin(), order.end(), 0);
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return arrivals[a] > arrivals[b]; });
    auto shannon = [&](auto&& self, unsigned at, unsigned x) -> Xsignal {
      if (at == k) {
        return g.constant(fn.get(x));
      }
      const unsigned var = order[at];
      const auto low = self(self, at + 1, x);
      const auto high = self(self, at + 1, x | (1u << var));
      return split(g, r.inputs[var], high, low);
    };
    const auto anchor = shannon(shannon, 0, 0);
    auto choice = make_choice(g, anchor, basis, work);
    if (!choice) {
      return {};
    }
    const auto anchor_check = basis_function(g, anchor, basis, {8, 256}, work);
    if (anchor_check.status != Status::feasible || anchor_check.table != fn) {
      return {};
    }
    r.outputs.push_back({"late", anchor});
    const auto offer = [&](Xsignal signal, const std::string& name) {
      if (std::ranges::any_of(r.outputs, [&](const auto& o) { return o.signal == signal; })) {
        return;
      }
      // Verify every member against the same independent input basis. The
      // bounded Xag_choice has room for one pair of alternatives at a time.
      auto pair = *choice;
      if (retain_choice(g, pair, signal, work) == Status::feasible) {
        r.outputs.push_back({name, signal});
      }
    };
    std::swap(order[0], order[1]);
    offer(shannon(shannon, 0, 0), "other");
    std::swap(order[0], order[1]);
    // Huffman and balanced trees for reductions (including negative phases).
    for (const auto op : {0, 1, 2}) {
      for (const bool early : {true, false}) {
        std::vector<std::pair<float, Xsignal>> queue;
        for (unsigned i = 0; i < k; ++i) {
          queue.emplace_back(early ? arrivals[i] : 0, r.inputs[i]);
        }
        while (queue.size() > 1) {
          std::ranges::sort(queue);
          const auto [a, x] = queue[0];
          const auto [b, y] = queue[1];
          queue.erase(queue.begin(), queue.begin() + 2);
          queue.emplace_back(std::max(a, b) + 1, op == 0 ? g.land(x, y) : op == 1 ? g.lor(x, y) : g.lxor(x, y));
        }
        const auto z = queue.front().second;
        offer(z, "tree");
        offer(~z, "tree_n");
      }
    }
    // Pair early literals within each product, then early products within
    // the sum. Both phases are useful when a NAND or NOR saves a level.
    if (k >= 6 && work.remaining > 24000) {
      using Term = std::pair<float, Xsignal>;
      const auto reduce = [&](std::vector<Term> terms, bool product) -> Term {
        if (terms.empty()) {
          return {0, g.constant(product)};
        }
        while (terms.size() > 1) {
          std::ranges::sort(terms);
          const auto [a, x] = terms[0];
          const auto [b, y] = terms[1];
          terms.erase(terms.begin(), terms.begin() + 2);
          terms.emplace_back(std::max(a, b) + 1, product ? g.land(x, y) : g.lor(x, y));
        }
        return terms.front();
      };
      for (bool negated : {false, true}) {
        auto effort = work.slice(8000);
        const auto form = exact_form(negated ? fn.complement() : fn, 32, 8, false, effort);
        work.absorb(effort);
        if (form.status != Status::feasible || work.remaining < 4096 || !work.spend(form.cubes.size() * (k + 1))) {
          continue;
        }
        std::vector<Term> terms;
        for (const auto& cube : form.cubes) {
          std::vector<Term> literals;
          for (unsigned i = 0; i < k; ++i) {
            if ((cube.care >> i) & 1) {
              literals.emplace_back(arrivals[i], (cube.ones >> i) & 1 ? r.inputs[i] : ~r.inputs[i]);
            }
          }
          terms.push_back(reduce(std::move(literals), true));
        }
        const auto sum = reduce(std::move(terms), false).second;
        offer(negated ? ~sum : sum, "arrival_sop");
      }
    }
    if (k == 4) {
      const std::array leaves{r.inputs[0], r.inputs[1], r.inputs[2], r.inputs[3]};
      for (const auto z : npn4_candidates(g, static_cast<uint16_t>((truth & synth::Cut_choices::Truth(65535)).to_ulong()), leaves, work).signals) {
        offer(z, "npn4");
      }
    }
    // A fixed-order BDD, factored DSD and both signed SOPs also cover the
    // original mux placements. Leave work for exporting the verified set.
    auto search = work.slice(std::min<uint64_t>(32768, work.remaining / 2));
    const auto forms = represent_function(g, fn, r.inputs, search, 2048);
    work.absorb(search);
    for (const auto& c : forms.candidates) {
      offer(c.signal, c.representation);
    }
    r.status = Status::feasible;
    return export_lnet(r, work, 2048).net;
  };
  auto result = build();
  credits -= std::min(credits, work.consumed);
  return result;
}
}  // namespace livehd::usyn
