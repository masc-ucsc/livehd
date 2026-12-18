// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backpath.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <map>
#include <stdexcept>

#include "absl/container/flat_hash_map.h"

namespace livehd::bsyn {
namespace {
constexpr float inf = std::numeric_limits<float>::infinity();
constexpr size_t front_limit = 24;
constexpr size_t alone_limit = 8;  // single changes of one window offered to the timer

struct Solution {
  int before = -1;  // the solution in front of the window
  uint32_t window = 0;
  const std::vector<Step>* form = nullptr;
  std::array<uint32_t, 2> gates{};
  double area = 0;
  // The root, whose delay waits for the load of the next window.
  uint8_t pins = 0;
  std::array<float, tmap::kMaxGatePins> at{}, slew{};
  float low = 0, high = 0, low_slew = 0, high_slew = 0;  // output at both ends of the load range
};

struct Output {
  float arrival = -inf, slew = 0;
};

// A capacitance or a transition rounded to one part in sixty-four, far below what the tables resolve, so that the
// stages of every path of a design meet the same points of the tables again.
float rounded(float value) { return std::bit_cast<float>(std::bit_cast<uint32_t>(value) & ~uint32_t{0x1FFFF}); }
}  // namespace

// One arc at one input transition and load.
class Path_arcs {
  struct Key {
    uint32_t gate, pin, slew, load;
    bool operator==(const Key&) const = default;
  };
  struct Hash {
    size_t operator()(const Key& k) const {
      uint64_t h = (uint64_t{k.gate} << 32 | k.slew) * 0x9E3779B97F4A7C15ull;
      h ^= (uint64_t{k.load} << 8 | k.pin) * 0xC2B2AE3D27D4EB4Full;
      return h ^ (h >> 29);
    }
  };
  struct Arc {
    float arrival = 0, slew = 0;  // the delay and the output transition
  };
  const tmap::Match_library& cells;
  absl::flat_hash_map<Key, Arc, Hash> known;

public:
  explicit Path_arcs(const tmap::Match_library& lib) : cells(lib) {}
  bool of(const tmap::Match_library& lib) const { return &cells == &lib; }
  Arc operator()(uint32_t id, unsigned pin, float slew, float load) {
    slew = rounded(slew);
    const auto [it, fresh] = known.try_emplace(Key{id, pin, std::bit_cast<uint32_t>(slew), std::bit_cast<uint32_t>(load)});
    if (fresh) {
      const auto& gate = cells.gate(id);
      float out = 0;
      liberty::timing::Query query;
      query.input_slew_ps = slew;
      query.output_load_ff = load;
      for (const auto& table : gate.arcs[pin].slew) {
        out = std::max(out, static_cast<float>(table.lookup(query)));
      }
      it->second = {gate.loaded_delay(pin, slew, load), out > 0 ? out : slew};
    }
    return it->second;
  }
};
std::shared_ptr<Path_arcs> path_arcs(const tmap::Match_library& cells) { return std::make_shared<Path_arcs>(cells); }

namespace {
bool beats(const Solution& a, const Solution& b, float time, double area) {
  return a.area <= b.area + area && a.low <= b.low + time && a.high <= b.high + time && a.high_slew <= b.high_slew + 8 * time;
}
}  // namespace

Path_selection select_path(std::span<const Path_window> windows, const tmap::Match_library& cells, usyn::Budget& work, size_t limit, Path_arcs* shared) {
  Path_selection result;
  unsigned stages = 0;
  for (const auto& w : windows) {
    if (w.first > w.last || (w.first && (w.from < 0 || static_cast<size_t>(w.from) >= w.leaves.size()))) {
      throw std::invalid_argument("path window without its path input");
    }
    stages = std::max(stages, w.last + 1);
  }
  std::vector<const Path_window*> single(stages);
  for (const auto& w : windows) {
    if (w.first == w.last && w.kept.size() == 1) {
      single[w.last] = &w;
    }
  }
  if (!stages || std::ranges::find(single, nullptr) != single.end()) {
    throw std::invalid_argument("path stage without its present cell");
  }
  if (shared && !shared->of(cells)) {
    throw std::invalid_argument("path arcs of another library");
  }
  Path_arcs local(cells);
  auto& arcs = shared ? *shared : local;
  std::vector<Solution> arena;
  std::vector<std::vector<int>> front(stages);
  std::vector<int> present(stages, -1);  // the chain of the cells as they are
  // The load range a stage can see: its reader on the path gone, or three times as heavy.
  const auto range = [&](unsigned stage) {
    const float now = single[stage]->load;
    if (stage + 1 == stages) {
      return std::pair{rounded(now), rounded(now)};
    }
    const auto& next = *single[stage + 1];
    const float pin = next.leaves[next.from].own;
    return std::pair{rounded(std::max(0.f, now - pin)), rounded(now + 3 * pin)};
  };
  // One change of the present cells, for the plans that keep every other stage.
  struct Alone {
    float arrival;
    double area;
    Path_choice choice;
  };
  const auto choice_of = [&](const Solution& s) {
    const auto& w = windows[s.window];
    const unsigned leaves = static_cast<unsigned>(w.leaves.size());
    Path_choice choice{s.window, *s.form};
    for (size_t i = 0; i < choice.steps.size(); ++i) {
      choice.steps[i].gate = s.gates[i];
      if (i && s.form != &w.kept) {
        std::ranges::replace(choice.steps[i].inputs, 3u, leaves);
      }
    }
    return choice;
  };
  std::vector<std::vector<Alone>> alone(windows.size());
  // Between the two ends of its load range the output of a cell is close to a line, and a little beyond them too.
  const auto output_at = [&](const Solution& s, unsigned stage, float load) {
    const auto [low, high] = range(stage);
    if (!(high > low)) {
      return Output{s.high, s.high_slew};
    }
    const float t = (load - low) / (high - low);
    return Output{s.low + (s.high - s.low) * t, std::max(0.f, s.low_slew + (s.high_slew - s.low_slew) * t)};
  };
  for (unsigned stage = 0; stage < stages; ++stage) {
    const auto [low, high] = range(stage);
    // What no other solution of the stage beats. Near ties merge when it keeps more than it can pass on: the
    // tolerance starts far below a picosecond and doubles until the front fits.
    std::vector<Solution> kept;
    float merge_time = 1e-4f;
    double merge_area = 1e-9;
    const auto thin = [&] {
      for (bool first = merge_time<0.01f; kept.size()> front_limit; first = false) {
        result.thinned += first;
        merge_time = std::max(0.02f, merge_time * 2);
        merge_area = std::max(1e-4, merge_area * 2);
        std::ranges::sort(kept, [](const Solution& a, const Solution& b) { return std::tuple{a.high, a.area} < std::tuple{b.high, b.area}; });
        std::vector<Solution> fewer;
        for (auto& s : kept) {
          if (std::ranges::none_of(fewer, [&](const Solution& other) { return beats(other, s, merge_time, merge_area * std::max(1.0, std::abs(s.area))); })) {
            fewer.push_back(std::move(s));
          }
        }
        kept = std::move(fewer);
      }
    };
    const auto offer = [&](const Solution& s) {
      const double area = merge_area * std::max(1.0, std::abs(s.area));
      for (const auto& other : kept) {
        if (beats(other, s, merge_time, area)) {
          return;
        }
      }
      std::erase_if(kept, [&](const Solution& other) { return beats(s, other, 0, 0); });
      kept.push_back(s);
      if (kept.size() > 3 * front_limit) {
        thin();
      }
    };
    for (size_t index = 0; index < windows.size(); ++index) {
      const auto& w = windows[index];
      if (w.last != stage) {
        continue;
      }
      const unsigned leaves = static_cast<unsigned>(w.leaves.size());
      // One credit a window, whatever its forms: the work is a ceiling on the paths looked at, and a path is never
      // looked at in part.
      if (!work.spend()) {
        result.complete = false;
        result.plans.clear();
        return result;
      }
      // The solutions in front, at the load a candidate puts on the path input: the same few capacitances recur.
      // Cheapest first, and none that a cheaper one beats in arrival and transition.
      struct Before {
        int id;
        float arrival, slew;
        double area;
      };
      std::map<float, std::vector<Before>> before;
      const auto sources = [&](float cap) -> const std::vector<Before>& {
        auto [it, fresh] = before.try_emplace(cap);
        auto& list = it->second;
        if (!fresh) {
          return list;
        }
        if (!w.first) {
          list.push_back({-1, 0, 0, 0});
          return list;
        }
        const auto& leaf = w.leaves[w.from];
        const float load = std::max(0.f, leaf.load - leaf.own + cap);
        std::vector<Before> all;
        for (const auto id : front[w.first - 1]) {
          const auto out = output_at(arena[id], w.first - 1, load);
          all.push_back({id, out.arrival, out.slew, arena[id].area});
        }
        std::ranges::sort(all, [](const Before& x, const Before& y) { return std::tuple{x.area, x.arrival, x.id} < std::tuple{y.area, y.arrival, y.id}; });
        for (const auto& b : all) {
          if (std::ranges::none_of(list, [&](const Before& other) { return other.arrival <= b.arrival + 1e-4f && other.slew <= b.slew + 1e-3f; })) {
            list.push_back(b);
          }
        }
        return list;
      };
      // The arc from the path input of a root, for every solution in front at one capacitance.
      struct Term {
        float low, high, low_slew, slew;
      };
      std::map<std::tuple<uint32_t, unsigned, float>, std::vector<Term>> terms;
      const auto path_terms = [&](uint32_t id, unsigned pin, float cap) -> const std::vector<Term>& {
        auto [it, fresh] = terms.try_emplace(std::tuple{id, pin, cap});
        if (fresh) {
          for (const auto& b : sources(cap)) {
            const auto slow = arcs(id, pin, b.slew, high);
            const auto fast = low == high ? slow : arcs(id, pin, b.slew, low);
            it->second.push_back({fast.arrival, slow.arrival, fast.slew, slow.slew});
          }
        }
        return it->second;
      };
      // One sized form behind each solution in front that it can follow. `chain` is the present cell behind the
      // present chain, which stays a solution whatever the fronts keep.
      const auto evaluate = [&](const std::vector<Step>& form, std::array<uint32_t, 2> gates, bool chain) {
        const bool pair = form.size() == 2;
        const auto root_id = gates[form.size() - 1];
        const auto& root = cells.gate(root_id);
        std::array<float, tmap::kMaxGatePins> cap{};
        std::array<unsigned, tmap::kMaxGatePins> pins{};
        double area = -w.retired;
        float inner_load = 0;
        for (size_t i = 0; i < form.size(); ++i) {
          const auto& gate = cells.gate(gates[i]);
          area += gate.area;
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[i].inputs[k];
            if (pair && i == 1 && ref == 3) {
              inner_load += gate.cap[k];
            } else {
              cap[ref] += gate.cap[k];
              ++pins[ref];
            }
          }
        }
        // The limits of the netlist are not a matter of price. The present cells stand as they are.
        if (!chain) {
          if (root.max_fanout && *root.max_fanout < w.readers) {
            return;
          }
          for (unsigned ref = 0; ref < leaves; ++ref) {
            if (pins[ref] > w.leaves[ref].room) {
              return;
            }
          }
        }
        ++result.candidates;
        const auto on_path = [&](unsigned ref) { return w.first && static_cast<int>(ref) == w.from; };
        const auto side = [&](unsigned ref) {
          const auto& leaf = w.leaves[ref];
          return Output{leaf.arrival + leaf.wire + leaf.slope * (cap[ref] - leaf.own), leaf.slew};
        };
        // What does not depend on the solution in front: the inputs off the path.
        Output inner_side;
        bool inner_moves = false;
        if (pair) {
          const auto& gate = cells.gate(gates[0]);
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[0].inputs[k];
            if (on_path(ref)) {
              inner_moves = true;
              continue;
            }
            const auto in = side(ref);
            const auto arc = arcs(gates[0], k, in.slew, inner_load);
            inner_side.arrival = std::max(inner_side.arrival, in.arrival + arc.arrival);
            inner_side.slew = std::max(inner_side.slew, arc.slew);
          }
        }
        Solution s;
        s.window = static_cast<uint32_t>(index);
        s.form = &form;
        s.gates = gates;
        s.pins = root.pins;
        float side_low = -inf, side_high = -inf, side_slew = 0, side_low_slew = 0;
        std::array<uint8_t, tmap::kMaxGatePins> moving{};
        unsigned movers = 0;
        for (unsigned k = 0; k < root.pins; ++k) {
          const auto ref = form.back().inputs[k];
          const bool inner = pair && ref == 3;
          if (inner ? inner_moves : on_path(ref)) {
            moving[movers++] = static_cast<uint8_t>(k);
            continue;
          }
          const auto in = inner ? inner_side : side(ref);
          s.at[k] = in.arrival;
          s.slew[k] = in.slew;
          const auto slow = arcs(root_id, k, in.slew, high);
          const auto fast = low == high ? slow : arcs(root_id, k, in.slew, low);
          side_high = std::max(side_high, in.arrival + slow.arrival);
          side_slew = std::max(side_slew, slow.slew);
          side_low = std::max(side_low, in.arrival + fast.arrival);
          side_low_slew = std::max(side_low_slew, fast.slew);
        }
        const float path_cap = w.first ? cap[w.from] : 0.f;
        std::array<const std::vector<Term>*, tmap::kMaxGatePins> direct{};
        const auto behind = [&](const Before& b, size_t at = ~size_t{0}) {
          s.before = b.id;
          s.area = b.area + area;
          const Output path{b.arrival + (w.first ? w.leaves[w.from].wire : 0.f), b.slew};
          auto inner = inner_side;
          if (inner_moves) {
            for (unsigned k = 0; k < cells.gate(gates[0]).pins; ++k) {
              if (on_path(form[0].inputs[k])) {
                const auto arc = arcs(gates[0], k, path.slew, inner_load);
                inner.arrival = std::max(inner.arrival, path.arrival + arc.arrival);
                inner.slew = std::max(inner.slew, arc.slew);
              }
            }
          }
          s.low = side_low;
          s.high = side_high;
          s.high_slew = side_slew;
          s.low_slew = side_low_slew;
          for (unsigned m = 0; m < movers; ++m) {
            const auto k = moving[m];
            const auto in = pair && form.back().inputs[k] == 3 ? inner : path;
            s.at[k] = in.arrival;
            s.slew[k] = in.slew;
            if (direct[m] && at < direct[m]->size()) {
              const auto& term = (*direct[m])[at];
              s.high = std::max(s.high, in.arrival + term.high);
              s.high_slew = std::max(s.high_slew, term.slew);
              s.low = std::max(s.low, in.arrival + term.low);
              s.low_slew = std::max(s.low_slew, term.low_slew);
              continue;
            }
            const auto slow = arcs(root_id, k, in.slew, high);
            const auto fast = low == high ? slow : arcs(root_id, k, in.slew, low);
            s.high = std::max(s.high, in.arrival + slow.arrival);
            s.high_slew = std::max(s.high_slew, slow.slew);
            s.low = std::max(s.low, in.arrival + fast.arrival);
            s.low_slew = std::max(s.low_slew, fast.slew);
          }
        };
        if (chain) {
          Before own{-1, 0, 0, 0};
          if (w.first) {
            const auto id = present[w.first - 1];
            const auto out = output_at(arena[id], w.first - 1, w.leaves[w.from].load);
            own = {id, out.arrival, out.slew, arena[id].area};
          }
          behind(own);
          present[stage] = static_cast<int>(arena.size());
          arena.push_back(s);
          if (std::isfinite(s.high) && std::isfinite(s.low)) {
            offer(s);
          }
          return;
        }
        // Behind the present cells alone, at the load of the moment: what the timer is asked when a whole plan fails.
        if (present[stage] >= 0 && area <= 1e-9) {
          Before own{-1, 0, 0, 0};
          if (w.first) {
            const auto id = present[w.first - 1];
            const auto& leaf = w.leaves[w.from];
            const auto out = output_at(arena[id], w.first - 1, std::max(0.f, leaf.load - leaf.own + cap[w.from]));
            own = {id, out.arrival, out.slew, arena[id].area};
          }
          behind(own);
          // Between the two ends of the load range the delay of a cell is close to a line.
          const auto at = output_at(s, stage, w.load).arrival;
          auto& list = alone[index];
          const auto pos = std::ranges::upper_bound(list, std::pair{at, area}, {}, [](const Alone& a) { return std::pair{a.arrival, a.area}; });
          if (std::isfinite(at) && (list.size() < alone_limit || pos != list.end())) {
            auto choice = choice_of(s);
            if (choice.steps != w.kept) {
              list.insert(pos, {at, area, std::move(choice)});
              if (list.size() > alone_limit) {
                list.pop_back();
              }
            }
          }
        }
        // A dearer solution in front is worth keeping only where it makes this output better.
        float best_low = inf, best_high = inf, best_slew = inf;
        const auto& list = sources(path_cap);
        for (unsigned m = 0; w.first && m < movers; ++m) {
          if (!(pair && form.back().inputs[moving[m]] == 3)) {
            direct[m] = &path_terms(root_id, moving[m], path_cap);
          }
        }
        for (size_t at = 0; at < list.size(); ++at) {
          const auto& b = list[at];
          behind(b, at);
          if (!std::isfinite(s.high) || !std::isfinite(s.low)
              || (s.low >= best_low - 1e-4f && s.high >= best_high - 1e-4f && s.high_slew >= best_slew - 1e-3f)) {
            continue;
          }
          best_low = std::min(best_low, s.low);
          best_high = std::min(best_high, s.high);
          best_slew = std::min(best_slew, s.high_slew);
          offer(s);
          if (!movers) {
            break;  // nothing of the path reaches the root: the cheapest solution in front is the only one
          }
        }
      };
      if (!w.kept.empty()) {
        if (w.first != w.last || w.kept.size() != 1 || w.kept.front().inputs.size() != cells.gate(w.kept.front().gate).pins
            || std::ranges::any_of(w.kept.front().inputs, [&](auto ref) { return ref >= leaves || ref >= tmap::kMaxGatePins; })) {
          throw std::invalid_argument("present path cell does not fit its window");
        }
        const auto now = w.kept.front().gate;
        evaluate(w.kept, {now, 0}, true);
        for (const auto size : cells.sizes(now)) {
          if (size == now && !w.first) {
            continue;  // the present chain already is this solution
          }
          if (size != now && !w.sized) {
            continue;
          }
          evaluate(w.kept, {size, 0}, false);
        }
      }
      for (const auto& form : w.forms) {
        if (form.empty() || form.size() > 2 || leaves > 3 || form.back().inputs.size() != cells.gate(form.back().gate).pins
            || std::ranges::any_of(form,
                                   [&](const Step& step) { return std::ranges::any_of(step.inputs, [&](auto ref) { return ref != 3 && ref >= leaves; }); })) {
          continue;
        }
        const auto roots = cells.sizes(form.back().gate);
        const auto inners = form.size() == 2 ? cells.sizes(form.front().gate) : roots.first(1);
        for (const auto inner : inners) {
          for (const auto last : roots) {
            evaluate(form, form.size() == 2 ? std::array{inner, last} : std::array<uint32_t, 2>{last, 0}, false);
          }
        }
      }
    }
    thin();
    for (auto& s : kept) {
      front[stage].push_back(static_cast<int>(arena.size()));
      arena.push_back(std::move(s));
    }
  }
  result.arrival = arena[present[stages - 1]].high;  // the last stage has one load
  struct Final {
    float arrival;
    double area;
    int id;
  };
  std::vector<Final> finals;
  for (const auto id : front[stages - 1]) {
    const Final f{arena[id].high, arena[id].area, id};
    if (f.area <= 1e-9 && f.arrival <= result.arrival + 1e-4f && (f.arrival < result.arrival - 1e-3f || f.area < -1e-9)) {
      finals.push_back(f);
    }
  }
  std::ranges::sort(finals, [](const Final& a, const Final& b) { return std::tuple{a.arrival, a.area, a.id} < std::tuple{b.arrival, b.area, b.id}; });
  std::vector<Final> pareto;
  for (const auto& f : finals) {
    if (pareto.empty() || f.area < pareto.back().area - 1e-9) {
      pareto.push_back(f);
    }
  }
  // The fastest, the smallest and an even spread between them.
  std::vector<Final> chosen;
  for (size_t i = 0; i < pareto.size() && chosen.size() < limit; ++i) {
    const size_t pick = limit > 1 && pareto.size() > limit ? i * (pareto.size() - 1) / (limit - 1) : i;
    chosen.push_back(pareto[pick]);
  }
  for (const auto& f : chosen) {
    Path_plan plan;
    plan.arrival = f.arrival;
    plan.area = f.area;
    for (int id = f.id; id >= 0; id = arena[id].before) {
      auto choice = choice_of(arena[id]);
      if (choice.steps != windows[choice.window].kept) {
        plan.choices.push_back(std::move(choice));
      }
    }
    std::ranges::reverse(plan.choices);
    if (!plan.choices.empty()) {
      result.plans.push_back(std::move(plan));
    }
  }
  // One window changed and the rest as it is. The model of a single cell is no finer than a few percent of its
  // delay: a change it calls even is the timer's to decide.
  for (size_t index = 0; index < windows.size(); ++index) {
    const auto& w = windows[index];
    auto& list = alone[index];
    if (list.empty()) {
      continue;
    }
    const float now = output_at(arena[present[w.last]], w.last, w.load).arrival;
    const float span = now - (w.first ? output_at(arena[present[w.first - 1]], w.first - 1, w.leaves[w.from].load).arrival : now - 20);
    std::erase_if(list, [&](const Alone& a) { return a.arrival > now + 0.1f * std::max(span, 1.f); });
    for (auto& a : list) {
      result.singles.push_back({{std::move(a.choice)}, result.arrival + a.arrival - now, a.area});
    }
  }
  return result;
}
}  // namespace livehd::bsyn
