// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backrequest.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string>

#include "truth.hpp"

namespace livehd::bsyn {
namespace {
constexpr float inf = std::numeric_limits<float>::infinity();

uint64_t compose(uint64_t function, std::span<const unsigned> pins, std::span<const uint64_t> values) {
  uint64_t out = 0;
  for (unsigned row = 0; row < 64; ++row) {
    unsigned index = 0;
    for (unsigned i = 0; i < pins.size(); ++i) {
      index |= unsigned((values[pins[i]] >> row) & 1) << i;
    }
    out |= ((function >> index) & 1) << row;
  }
  return out;
}

uint64_t cofactor(uint64_t truth, unsigned i, bool high) {
  const auto lo = high ? (truth >> (1u << i)) & ~tmap::kVar[i] : truth & ~tmap::kVar[i];
  return lo | (lo << (1u << i));
}

// A final cell requests the function of each input in its physical phase.
// A shared subplan is materialized once. Recompute its actual loads before
// comparing completions, including both paths of a Shannon expansion.
class Search {
  const Request& r;
  const tmap::Match_library& lib;
  xag::Budget& work;
  std::map<uint64_t, std::vector<Plan>> memo;
  const unsigned base;
  const size_t limit;

public:
  void price(Plan& plan, bool propagate = false) const {
    const size_t n = base + plan.steps.size();
    std::vector<float> slews(n, lib.reference_slew_ps()), loads(n);
    loads[plan.output] = r.load;
    for (unsigned i = 0; i < base; ++i) {
      slews[i] = r.available[i].slew;
    }
    for (const auto& step : plan.steps) {
      const auto& g = lib.gate(step.gate);
      plan.area += g.area;
      for (unsigned k = 0; k < g.pins; ++k) {
        loads[step.inputs[k]] += g.cap[k];
      }
    }
    if (propagate && plan.steps.size() == 2) {
      const auto& first = plan.steps.front();
      const auto& gate = lib.gate(first.gate);
      float slew = 0;
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        liberty::timing::Query query;
        query.input_slew_ps = slews[first.inputs[pin]];
        query.output_load_ff = loads[base];
        for (const auto& table : gate.arcs[pin].slew) {
          slew = std::max(slew, static_cast<float>(table.lookup(query)));
        }
      }
      if (slew > 0) {
        slews[base] = slew;
      }
    }
    std::vector<unsigned> stages(n, 1);
    plan.deadlines.assign(n, inf);
    plan.deadlines[plan.output] = r.deadline;
    for (size_t i = plan.steps.size(); i--;) {
      const auto& step = plan.steps[i];
      const auto& g = lib.gate(step.gate);
      for (unsigned k = 0; k < g.pins; ++k) {
        const auto a = step.inputs[k];
        stages[a] = std::max(stages[a], stages[base + i] + 1);
        float wire = 0;
        if (a < base) {
          const auto& v = r.available[a];
          wire = v.path.distance >= 0 ? v.path.predict(stages[a], g.cap[k]) : v.wire;
        }
        plan.deadlines[a] = std::min(plan.deadlines[a], plan.deadlines[base + i] - g.loaded_delay(k, slews[a], loads[base + i]) - wire);
      }
    }
    float margin = inf;
    for (unsigned i = 0; i < base; ++i) {
      margin = std::min(margin, plan.deadlines[i] - r.available[i].arrival);
    }
    plan.arrival = r.deadline - margin;
    plan.deadlines.resize(base);
  }

private:
  unsigned append(Plan& plan, const Step& step) const {
    const auto it = std::ranges::find(plan.steps, step);
    const auto ref = base + static_cast<unsigned>(it - plan.steps.begin());
    if (it == plan.steps.end()) {
      plan.steps.push_back(step);
    }
    return ref;
  }

  unsigned merge(Plan& dst, const Plan& src) const {
    std::vector<unsigned> remap;
    const auto ref = [&](unsigned id) { return id < base ? id : remap.at(id - base); };
    for (auto s : src.steps) {
      for (auto& id : s.inputs) {
        id = ref(id);
      }
      remap.push_back(append(dst, s));
    }
    return ref(src.output);
  }

  std::vector<Plan>& request(uint64_t truth) {
    auto [at, fresh] = memo.try_emplace(truth);
    auto& plans = at->second;
    if (!fresh || !work.spend()) {
      return plans;
    }
    const auto offer = [&](Plan p) {
      if (p.steps.size() > 16 || !work.spend(1 + p.steps.size())) {
        return;
      }
      price(p);
      if (!std::isfinite(p.arrival)) {
        return;
      }
      if (std::ranges::any_of(plans, [&](const auto& other) { return other.output == p.output && other.steps == p.steps; })) {
        return;
      }
      plans.push_back(std::move(p));
      std::stable_sort(plans.begin(), plans.end(), [](const Plan& a, const Plan& b) { return std::tie(a.arrival, a.area) < std::tie(b.arrival, b.area); });
      if (plans.size() > limit) {
        // Reserve a slot for the cheapest completion, even on a late path.
        auto cheap = std::min_element(plans.begin(), plans.end(), [](const auto& a, const auto& b) { return a.area < b.area; });
        if (limit > 1 && cheap == plans.end() - 1) {
          plans.erase(plans.end() - 2);
        } else {
          plans.pop_back();
        }
      }
    };
    for (unsigned i = 0; i < base; ++i) {
      if (r.available[i].truth == truth) {
        offer({{}, i});
      }
      if (r.available[i].truth == ~truth) {
        offer({{{lib.inverter(), {i}}}, base});
      }
    }
    std::vector<uint64_t> args;
    uint64_t compact = 0;
    for (unsigned i = 0; i < r.variables; ++i) {
      if (tmap::depends_on(truth, i)) {
        args.push_back(tmap::kVar[i]);
      }
    }
    if (args.size() < 2) {
      return plans;
    }
    for (unsigned i = 0; i < 64; ++i) {
      unsigned index = 0;
      for (unsigned k = 0; k < args.size(); ++k) {
        if (i & (1u << k)) {
          index |= static_cast<unsigned>(std::countr_zero(args[k]));
        }
      }
      compact |= ((truth >> index) & 1) << i;
    }
    const auto final_cell = [&](uint64_t function, const std::vector<uint64_t>& needs) {
      const auto leaves = static_cast<unsigned>(needs.size());
      for (bool invert : {false, true}) {
        // A cell with a pin pair on one operand and its complement covers a function with no cell of its own.
        // Both readers come from the same request, so the complement is built once and shared. The operand must
        // be a value at hand (a select): the complement of a function still to be built is a second request for
        // every cell tried, at every level below.
        for (const auto& match : lib.matches_or_tied(invert ? ~function : function, leaves)) {
          if (match.tied()
              && std::ranges::none_of(r.available, [&](const auto& value) { return value.truth == needs[match.tie] || value.truth == ~needs[match.tie]; })) {
            continue;
          }
          if (!work.spend()) {
            return;
          }
          std::vector<uint64_t> wanted(leaves + (match.tied() ? 1 : 0));
          for (unsigned i = 0; i < wanted.size(); ++i) {
            const auto need = needs[i < leaves ? i : match.tie];
            wanted[match.leaf_pin[i]] = (match.neg & (1u << i)) ? ~need : need;
          }
          Plan partial;
          std::vector<unsigned> pins;
          for (auto f : wanted) {
            auto& found = request(f);
            if (found.empty()) {
              break;
            }
            pins.push_back(merge(partial, found.front()));
          }
          if (pins.size() != wanted.size()) {
            continue;
          }
          // The NP index merges symmetric pin orders. Recover them for
          // asymmetric loaded arcs without changing the requested function.
          // A tied cell keeps the order of its match: it is one pin wider than the function, and its
          // orders would cost several times the request it completes.
          std::vector<unsigned> order(pins.size());
          std::iota(order.begin(), order.end(), 0);
          do {
            if (!work.spend(64)) {
              return;
            }
            if (compose(lib.gate(match.gate).truth, order, std::span(tmap::kVar).first(order.size())) != lib.gate(match.gate).truth) {
              continue;
            }
            for (auto id : lib.sizes(match.gate)) {
              Plan p = partial;
              Step gate{id, {}};
              for (auto i : order) {
                gate.inputs.push_back(pins[i]);
              }
              p.output = append(p, gate);
              if (invert) {
                p.output = append(p, {lib.inverter(), {p.output}});
              }
              offer(std::move(p));
            }
          } while (!match.tied() && std::next_permutation(order.begin(), order.end()));
        }
      }
    };
    final_cell(compact, args);
    // Each recursive request loses the selected variable. Cofactor pairs
    // give exact late-pin assignments for AND/OR/XOR and mux decompositions.
    for (unsigned n = 0; n < r.variables && work.available(); ++n) {
      const unsigned i = (n + r.late) % r.variables;
      if (!tmap::depends_on(truth, i)) {
        continue;
      }
      const auto x = tmap::kVar[i], lo = cofactor(truth, i, false), hi = cofactor(truth, i, true);
      if (!lo || !hi) {
        final_cell(tmap::kVar[0] & tmap::kVar[1], {lo ? ~x : x, lo ? lo : hi});
      } else if (!~lo || !~hi) {
        final_cell(tmap::kVar[0] | tmap::kVar[1], {!~lo ? ~x : x, !~lo ? hi : lo});
      } else if (lo == ~hi) {
        final_cell(tmap::kVar[0] ^ tmap::kVar[1], {x, lo});
      } else if (i == r.late && r.speculate) {
        final_cell((tmap::kVar[0] & tmap::kVar[1]) | (~tmap::kVar[0] & tmap::kVar[2]), {x, hi, lo});
        if (!(lo & ~hi)) {
          final_cell((tmap::kVar[0] & tmap::kVar[1]) | tmap::kVar[2], {x, hi, lo});
        }
        if (!(hi & ~lo)) {
          final_cell((tmap::kVar[0] & tmap::kVar[1]) | tmap::kVar[2], {~x, lo, hi});
        }
      }
    }
    // A select on any other operand is an ordinary decomposition of the requested function: both arms in
    // parallel, one cell after them. Only at the request itself, and only between small arms (a value, a gate
    // of two, a select of its own): every arm is a request, and wide arms on every operand would spend the
    // window's credits on forms that seldom win.
    const auto small = [&](uint64_t f) {
      unsigned support = 0;
      for (unsigned k = 0; k < r.variables; ++k) {
        support += tmap::depends_on(f, k);
      }
      return support <= 3;
    };
    for (unsigned i = 0; truth == r.truth && i < r.variables && work.available(); ++i) {
      if ((i == r.late && r.speculate) || !tmap::depends_on(truth, i)) {
        continue;
      }
      const auto lo = cofactor(truth, i, false), hi = cofactor(truth, i, true);
      if (lo && hi && ~lo && ~hi && lo != ~hi && small(lo) && small(hi)) {
        final_cell((tmap::kVar[0] & tmap::kVar[1]) | (~tmap::kVar[0] & tmap::kVar[2]), {tmap::kVar[i], hi, lo});
      }
    }
    return plans;
  }

public:
  Search(const Request& req, const tmap::Match_library& cells, xag::Budget& budget, size_t count)
      : r(req), lib(cells), work(budget), base(static_cast<unsigned>(r.available.size())), limit(count) {}
  std::vector<Plan> run() {
    if (r.variables <= tmap::kMaxLeaves) {
      return std::move(request(r.truth));
    }
    // Normalize unate input phases before looking up the disjoint groups.
    const unsigned rows = 1u << r.variables;
    if (!lib.has_grouped() || !work.spend(rows * r.variables)) {
      return {};
    }
    const auto bit = [&](unsigned x) { return ((x < 64 ? r.truth : r.high[x / 64 - 1]) >> (x % 64)) & 1u; };
    unsigned neg = 0;
    for (unsigned i = 0; i < r.variables; ++i) {
      for (unsigned x = 0; x < rows; ++x) {
        const auto other = x | (1u << i);
        if (bit(x) != bit(other)) {
          neg |= unsigned(bit(x)) << i;
          break;
        }
      }
    }
    std::vector<uint64_t> words(rows / 64);
    for (unsigned x = 0; x < rows; ++x) {
      words[x / 64] |= bit(x ^ neg) << (x % 64);
    }
    auto shape = tmap::grouped_shape(words, r.variables);
    if (!shape) {
      return {};
    }
    std::vector<Plan> plans;
    for (bool flip : {false, true}) {
      for (const auto& m : lib.matches(flip ? ~shape->truth : shape->truth, r.variables)) {
        for (auto id : lib.sizes(m.gate)) {
          if (!work.spend(rows)) {
            return plans;
          }
          Plan p;
          Step step{id, std::vector<unsigned>(r.variables)};
          for (unsigned i = 0; i < r.variables; ++i) {
            unsigned leaf = shape->match.leaf_pin[i];
            step.inputs[m.leaf_pin[i]] = (((m.neg ^ shape->match.neg) >> i) ^ (neg >> leaf)) & 1u ? append(p, {lib.inverter(), {leaf}}) : leaf;
          }
          p.output = append(p, step);
          if (flip) {
            p.output = append(p, {lib.inverter(), {p.output}});
          }
          price(p);
          plans.push_back(std::move(p));
          std::stable_sort(plans.begin(), plans.end(), [](const Plan& a, const Plan& b) { return std::tie(a.arrival, a.area) < std::tie(b.arrival, b.area); });
          if (plans.size() > limit) {
            plans.pop_back();
          }
        }
      }
    }
    return plans;
  }
};
}  // namespace

bool verify(const Request& request, const tmap::Match_library& cells, const Plan& plan) {
  const unsigned n = request.variables;
  if (!n || n > tmap::kMaxGatePins || request.available.size() < n || plan.steps.size() > 16 || request.high.size() != std::max(1u, (1u << n) / 64) - 1) {
    return false;
  }
  if (n > tmap::kMaxLeaves
      || std::ranges::any_of(plan.steps, [&](const auto& s) { return s.gate < cells.size() && cells.gate(s.gate).pins > tmap::kMaxLeaves; })) {
    if (request.available.size() != n || plan.output >= n + plan.steps.size()) {
      return false;
    }
    for (unsigned x = 0; x < (1u << n); ++x) {
      unsigned row = x, next = n;
      for (const auto& s : plan.steps) {
        if (s.gate >= cells.size() || s.inputs.size() != cells.gate(s.gate).pins) {
          return false;
        }
        unsigned pattern = 0, k = 0;
        for (auto ref : s.inputs) {
          if (ref >= next) {
            return false;
          }
          pattern |= ((row >> ref) & 1u) << k++;
        }
        row |= unsigned(cells.cells().type(s.gate).evaluate(pattern)) << next++;
      }
      if (((row >> plan.output) & 1u) != (((x < 64 ? request.truth : request.high[x / 64 - 1]) >> (x % 64)) & 1u)) {
        return false;
      }
    }
    return true;
  }
  std::vector<uint64_t> values;
  for (auto v : request.available) {
    values.push_back(v.truth);
  }
  for (const auto& step : plan.steps) {
    if (step.gate >= cells.size() || step.inputs.size() > 6 || step.inputs.size() != cells.gate(step.gate).pins
        || std::ranges::any_of(step.inputs, [&](auto i) { return i >= values.size(); })) {
      return false;
    }
    values.push_back(compose(cells.gate(step.gate).truth, step.inputs, values));
  }
  return plan.output < values.size() && values[plan.output] == request.truth;
}

std::vector<Plan> solve(const Request& r, const tmap::Match_library& cells, xag::Budget& work, size_t limit) {
  if (!limit || !r.variables || r.variables > tmap::kMaxGatePins || r.high.size() != std::max(1u, (1u << r.variables) / 64) - 1
      || (r.variables > tmap::kMaxLeaves && r.available.size() != r.variables) || r.available.size() < r.variables || r.late >= r.variables) {
    return {};
  }
  auto plans = Search(r, cells, work, limit).run();
  for (const auto& p : plans) {
    if (!verify(r, cells, p)) {
      throw std::logic_error("backward request failed cut verification");
    }
  }
  return plans;
}

Pin_groups pin_groups(const synth::Cell_type& type) {
  const auto pins = static_cast<unsigned>(type.inputs.size());
  Pin_groups group{};
  for (unsigned pin = 0; pin < group.size(); ++pin) {
    group[pin] = static_cast<uint8_t>(pin);
  }
  // Trading two pins is a symmetry or not, and the pins it holds for form classes.
  for (unsigned high = 1; high < pins; ++high) {
    for (unsigned low = 0; low < high && group[high] == high; ++low) {
      if (group[low] != low) {
        continue;
      }
      bool same = true;
      for (unsigned row = 0; same && row < (1u << pins); ++row) {
        const unsigned a = (row >> low) & 1, d = (row >> high) & 1;
        const unsigned traded = (row & ~((1u << low) | (1u << high))) | (d << low) | (a << high);
        same = type.evaluate(row) == type.evaluate(traded);
      }
      if (same) {
        group[high] = static_cast<uint8_t>(low);
      }
    }
  }
  return group;
}

// The table of every cell on every choice of leaves. Signals on pins of one group are listed once, in ascending
// order: which of them is best on which pin is a matter of the arrivals at a window (backpath.hpp).
Cell_choices::Cell_choices(const tmap::Match_library& cells) : lib(cells) {
  constexpr unsigned inner = tmap::kMaxLeaves;
  std::array<uint64_t, tmap::kMaxLeaves + 1> values{};
  std::copy_n(tmap::kVar.begin(), tmap::kMaxLeaves, values.begin());
  for (uint32_t id = 0; id < lib.size(); ++id) {
    const auto& g = lib.gate(id);
    if (!g.pins || g.pins > tmap::kMaxLeaves || lib.sizes(id).front() != id || lib.cells().is_identity(id)) {
      continue;  // a buffer is a matter of the load on a net, not a form of a function
    }
    // Pins take distinct leaves; `with` puts the cell in front on one pin.
    const auto groups = pin_groups(lib.cells().type(id));
    Step step{id, std::vector<unsigned>(g.pins)};
    const auto assign = [&](auto&& self, unsigned pin, unsigned used, bool with) -> void {
      if (pin == g.pins) {
        if (with && !(used & (1u << inner))) {
          return;  // the cell in front always feeds the root
        }
        if (with) {
          values[inner] = 0;
          const auto low = compose(g.truth, step.inputs, values);
          values[inner] = ~uint64_t{0};
          const auto high = compose(g.truth, step.inputs, values);
          if (low != high) {
            roots_.push_back({step, low, high, static_cast<uint8_t>(used & ((1u << inner) - 1))});
          }
        } else {
          by_mask_[used].push_back(static_cast<uint32_t>(cells_.size()));
          cells_.push_back({step, compose(g.truth, step.inputs, values), static_cast<uint8_t>(used)});
        }
        return;
      }
      unsigned least = 0;  // above the signal on the pin before it in its group
      for (unsigned other = 0; other < pin; ++other) {
        if (groups[other] == groups[pin]) {
          least = step.inputs[other] + 1;
        }
      }
      for (unsigned leaf = least; leaf <= (with ? inner : inner - 1); ++leaf) {
        if (!(used & (1u << leaf))) {
          step.inputs[pin] = leaf;
          self(self, pin + 1, used | (1u << leaf), with);
        }
      }
    };
    assign(assign, 0, 0, false);
    assign(assign, 0, 0, true);
  }
}

std::span<const std::vector<Step>> Cell_choices::forms(uint64_t truth, unsigned leaves) const {
  constexpr unsigned inner = tmap::kMaxLeaves;
  auto [found, fresh] = bindings.try_emplace(std::pair{truth, leaves});
  auto& list = found->second;
  if (!fresh || leaves < 2 || leaves > tmap::kMaxLeaves) {
    return list;
  }
  const unsigned all = (1u << leaves) - 1;
  for (unsigned leaf = 0; leaf < leaves; ++leaf) {
    if (!tmap::depends_on(truth, leaf)) {
      return list;
    }
  }
  for (const auto at : by_mask_[all]) {
    if (cells_[at].truth == truth) {
      list.push_back({cells_[at].step});
    }
  }
  for (const auto& root : roots_) {
    // Where the cell in front does not reach the output, the root alone must already be the function. Elsewhere
    // the function says what the cell in front has to be.
    const auto care = root.low ^ root.high;
    if ((root.mask & ~all) || ((truth ^ root.low) & ~care)) {
      continue;
    }
    const auto want = truth ^ root.low;
    const unsigned need = all & ~root.mask;
    // A root that is the function with a leaf on that pin needs no cell in front: whatever stands there only
    // repeats the leaf where it matters, and the root on the leaf is listed as one cell.
    bool plain = false;
    for (unsigned leaf = 0; leaf < leaves; ++leaf) {
      plain |= !(root.mask & (1u << leaf)) && !((tmap::kVar[leaf] ^ want) & care);
    }
    if (plain) {
      continue;
    }
    for (unsigned mask = need; mask <= all; mask = (mask + 1) | need) {
      for (const auto at : by_mask_[mask]) {
        const auto& first = cells_[at];
        // A cell in front that is the function already leaves the root nothing to do but repeat it.
        if (((first.truth ^ want) & care) || first.truth == truth) {
          continue;
        }
        auto last = root.step;
        std::ranges::replace(last.inputs, inner, leaves);
        list.push_back({first.step, std::move(last)});
      }
    }
  }
  return list;
}

std::vector<Pair_binding> bind_pair(const tmap::Paired_cell& cell, std::array<uint64_t, 2> functions, unsigned leaves, xag::Budget& work) {
  std::vector<Pair_binding> result;
  if (leaves != cell.inputs.size() || leaves > 6) {
    return result;
  }
  for (unsigned negated = 0; negated < (1U << leaves); ++negated) {
    auto values = tmap::kVar;
    for (unsigned leaf = 0; leaf < leaves; ++leaf) {
      values[leaf] ^= ((negated >> leaf) & 1U) ? ~uint64_t{0} : 0;
    }
    std::vector<unsigned> pins(leaves);
    std::iota(pins.begin(), pins.end(), 0);
    do {
      if (!work.spend(128)) {
        return result;
      }
      const auto a = compose(cell.lanes[0].truth, pins, values), b = compose(cell.lanes[1].truth, pins, values);
      for (unsigned l = 0; l < 2; ++l) {
        if ((a == functions[l] || a == ~functions[l]) && (b == functions[1 - l] || b == ~functions[1 - l])) {
          Pair_binding found{pins, l, unsigned(a != functions[l]) | (unsigned(b != functions[1 - l]) << 1U)};
          for (unsigned pin = 0; pin < leaves; ++pin) {
            found.negated |= ((negated >> pins[pin]) & 1U) << pin;
          }
          result.push_back(std::move(found));
        }
      }
    } while (std::next_permutation(pins.begin(), pins.end()));
  }
  return result;
}
}  // namespace livehd::bsyn
