// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backpath.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <deque>
#include <functional>
#include <map>
#include <numeric>
#include <stdexcept>

namespace livehd::bsyn {
namespace {
constexpr float inf = std::numeric_limits<float>::infinity();
constexpr size_t front_limit = 24;
constexpr size_t alone_limit = 8;  // single changes of one window offered to the timer

constexpr size_t max_steps = 9;
constexpr size_t all_strengths = 24;  // combinations of strengths up to which a form is priced with each of them
using Gates = std::array<uint32_t, max_steps>;

struct Output {
  Edges arrival{-inf, -inf}, slew{};
  [[nodiscard]] float late() const { return std::max(arrival[0], arrival[1]); }
  [[nodiscard]] Output after(float ps) const {
    return {
        {arrival[0] + ps, arrival[1] + ps},
        slew
    };
  }
};

struct Solution {
  int before = -1;  // the solution in front of the window
  uint32_t window = 0;
  const std::vector<Step>* form = nullptr;
  Gates gates{};
  double area = 0;
  // The root, whose delay waits for the load of the next window: its output at both ends of the load range.
  Output low, high;
  [[nodiscard]] bool timed() const { return std::isfinite(low.late()) && std::isfinite(high.late()); }
};

// A capacitance or a transition rounded to one part in sixty-four, far below what the tables resolve, so that the
// stages of every path of a design meet the same points of the tables again.
float rounded(float value) { return std::bit_cast<float>(std::bit_cast<uint32_t>(value) & ~uint32_t{0x1FFFF}); }
}  // namespace

// One arc at one load. An edge of the output waits for the edge of the input that causes it: the slow edges of two inverting
// stages in a row are not on the same path. A selection asks for millions of arcs at points that seldom repeat, so the tables
// of a pin (each `when`) are folded once into one grid on their own axes, the worst value at every point, and a query is one
// interpolation in it. Between grid points this is at or above the worst of the tables, never below.
class Path_arcs {
  const tmap::Match_library& cells;

public:
  using Lanes = std::array<float, 4>;  // of an output: the delays of its rise and fall, and their transitions
  struct Arc {
    std::array<Lanes, 2> behind;  // the same edge of the input, and the opposite one
    std::array<bool, 2> has{};
  };
  using Groups = Pin_groups;

private:
  struct Grid {
    std::vector<float> slews, loads;           // the axes
    std::array<std::vector<Lanes>, 2> values;  // row-major by input transition, empty where there is no such arc
    bool built = false;
  };
  std::vector<Grid> grids;  // per cell and pin
  std::vector<Groups> grouped;
  std::vector<uint8_t> has_groups;

  const Grid& grid(uint32_t id, unsigned pin) {
    if (grids.empty()) {
      grids.resize(cells.size() * tmap::kMaxGatePins);
    }
    auto& g = grids[id * tmap::kMaxGatePins + pin];
    if (g.built) {
      return g;
    }
    g.built = true;
    const auto& gate = cells.gate(id);
    const auto& arc = gate.arcs[pin];
    using liberty::timing::Variable;
    for (const auto* tables : {&arc.delay, &arc.slew}) {
      for (const auto& table : *tables) {
        for (const auto& [variable, axis] : {
                 std::pair{table.x_variable, &table.x},
                 std::pair{table.y_variable, &table.y}
        }) {
          if (variable == Variable::input_slew || variable == Variable::output_load) {
            auto& mine = variable == Variable::input_slew ? g.slews : g.loads;
            mine.insert(mine.end(), axis->begin(), axis->end());
          }
        }
      }
    }
    for (auto* axis : {&g.slews, &g.loads}) {
      std::ranges::sort(*axis);
      axis->erase(std::unique(axis->begin(), axis->end()), axis->end());
      if (axis->empty()) {
        axis->push_back(0);
      }
    }
    for (unsigned opposite = 0; opposite < 2; ++opposite) {
      const auto times = [&](const tmap::Gate::Arc::Kind& kind) { return opposite ? kind.opposite : kind.same; };
      if (!arc.delay.empty() && std::ranges::none_of(arc.delay_kind, times)) {
        continue;
      }
      for (const auto slew : g.slews) {
        for (const auto load : g.loads) {
          liberty::timing::Query query;
          query.input_slew_ps = slew;
          query.output_load_ff = load;
          Lanes at{-inf, -inf, 0, 0};
          for (size_t i = 0; i < arc.delay.size(); ++i) {
            if (const auto kind = arc.delay_kind[i]; times(kind)) {
              at[kind.edge] = std::max(at[kind.edge], static_cast<float>(arc.delay[i].lookup(query)));
            }
          }
          for (size_t i = 0; i < arc.slew.size(); ++i) {
            if (const auto kind = arc.slew_kind[i]; times(kind)) {
              at[2 + kind.edge] = std::max(at[2 + kind.edge], static_cast<float>(arc.slew[i].lookup(query)));
            }
          }
          for (unsigned edge = 0; edge < 2; ++edge) {
            if (!std::isfinite(at[edge])) {  // no table of its own
              at[edge] = gate.loaded_delay(pin, slew, load);
              at[2 + edge] = std::max(at[2], at[3]);
            }
          }
          g.values[opposite].push_back(at);
        }
      }
    }
    return g;
  }
  // The segment of an axis a value falls in, the end segments reaching beyond the axis, and where in it.
  static std::pair<size_t, float> segment(const std::vector<float>& axis, float value) {
    if (axis.size() < 2) {
      return {0, 0.f};
    }
    size_t at = 0;
    while (at + 2 < axis.size() && axis[at + 1] <= value) {
      ++at;
    }
    return {at, (value - axis[at]) / (axis[at + 1] - axis[at])};
  }

public:
  explicit Path_arcs(const tmap::Match_library& lib) : cells(lib) {}
  bool of(const tmap::Match_library& lib) const { return &cells == &lib; }
  // The pin groups of a cell (pin_groups), read once.
  const Groups& groups(uint32_t id) {
    if (grouped.empty()) {
      grouped.resize(cells.size());
      has_groups.resize(cells.size());
    }
    if (!has_groups[id]) {
      grouped[id] = pin_groups(cells.cells().type(id));
      has_groups[id] = 1;
    }
    return grouped[id];
  }
  Arc operator()(uint32_t id, unsigned pin, const Edges& slew, float load) {
    const auto& g = grid(id, pin);
    const auto [column, l] = segment(g.loads, load);
    const auto rise = segment(g.slews, slew[0]), fall = slew[0] == slew[1] ? rise : segment(g.slews, slew[1]);
    const size_t width = g.loads.size(), right = width > 1, down = g.slews.size() > 1 ? width : 0;
    Arc arc;
    for (unsigned opposite = 0; opposite < 2; ++opposite) {
      if (g.values[opposite].empty()) {
        continue;
      }
      const auto* row = g.values[opposite].data() + column;
      const auto at = [&, across = l](const std::pair<size_t, float>& in) {
        const auto* p = row + in.first * width;
        Lanes out;
        for (unsigned k = 0; k < 4; ++k) {
          const float low = p[0][k] + (p[right][k] - p[0][k]) * across, high = p[down][k] + (p[down + right][k] - p[down][k]) * across;
          out[k] = low + (high - low) * in.second;
        }
        return out;
      };
      // Behind the opposite edge the rise of the output sees the transition of the fall.
      const auto first = at(opposite ? fall : rise);
      const auto second = slew[0] == slew[1] ? first : at(opposite ? rise : fall);
      arc.has[opposite] = true;
      arc.behind[opposite] = {first[0], second[1], first[2], second[3]};
    }
    return arc;
  }
};
std::shared_ptr<Path_arcs> path_arcs(const tmap::Match_library& cells) { return std::make_shared<Path_arcs>(cells); }

namespace {
// One more input of a cell: an edge of its output is as late as the latest edge behind it.
void join(Output& out, const Output& in, const Path_arcs::Arc& arc) {
  for (unsigned opposite = 0; opposite < 2; ++opposite) {
    for (unsigned edge = 0; edge < 2 && arc.has[opposite]; ++edge) {
      const auto from = edge ^ opposite;
      if (in.arrival[from] == -inf) {
        continue;
      }
      const float slew = arc.behind[opposite][2 + edge];
      out.arrival[edge] = std::max(out.arrival[edge], in.arrival[from] + arc.behind[opposite][edge]);
      out.slew[edge] = std::max(out.slew[edge], slew > 0 ? slew : in.slew[from]);
    }
  }
}
bool within(const Edges& a, const Edges& b, float more) { return a[0] <= b[0] + more && a[1] <= b[1] + more; }
bool beats(const Solution& a, const Solution& b, float time, double area) {
  return a.area <= b.area + area && within(a.low.arrival, b.low.arrival, time) && within(a.high.arrival, b.high.arrival, time)
         && within(a.low.slew, b.low.slew, 8 * time) && within(a.high.slew, b.high.slew, 8 * time);
}
}  // namespace

double Path_price::operator()(double more, double later) const {
  return std::max(0., area + more) * std::pow(std::max(0., 1 + later / delay), exponent) - area;
}

Path_selection select_path(std::span<const Path_window> windows, const tmap::Match_library& cells, xag::Budget& work, size_t limit, Path_arcs* shared,
                           const Path_price& exchange, float spare) {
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
  std::deque<std::vector<Step>> ordered;  // forms in the pin order a window gave them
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
    Path_choice choice{s.window, *s.form};
    for (size_t i = 0; i < choice.steps.size(); ++i) {
      choice.steps[i].gate = s.gates[i];
    }
    return choice;
  };
  std::vector<std::vector<Alone>> alone(windows.size());
  // Between the two ends of its load range the output of a cell is close to a line, and a little beyond them too.
  const auto output_at = [&](const Solution& s, unsigned stage, float load) {
    const auto [low, high] = range(stage);
    if (!(high > low)) {
      return s.high;
    }
    const float t = (load - low) / (high - low);
    Output out;
    for (unsigned edge = 0; edge < 2; ++edge) {
      // An unlaunched data edge is absent at both load bounds.
      if (s.low.arrival[edge] == -inf) {
        continue;
      }
      out.arrival[edge] = s.low.arrival[edge] + (s.high.arrival[edge] - s.low.arrival[edge]) * t;
      out.slew[edge] = std::max(0.f, s.low.slew[edge] + (s.high.slew[edge] - s.low.slew[edge]) * t);
    }
    return out;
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
        std::ranges::sort(kept, [](const Solution& a, const Solution& b) { return std::tuple{a.high.late(), a.area} < std::tuple{b.high.late(), b.area}; });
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
        int id = -1;
        Output out{};
        double area = 0;
      };
      std::map<float, std::vector<Before>> before;
      const auto sources = [&](float cap) -> const std::vector<Before>& {
        auto [it, fresh] = before.try_emplace(cap);
        auto& list = it->second;
        if (!fresh) {
          return list;
        }
        if (!w.first) {
          list.emplace_back();
          return list;
        }
        const auto& leaf = w.leaves[w.from];
        const float load = std::max(0.f, leaf.load - leaf.own + cap);
        std::vector<Before> all;
        for (const auto id : front[w.first - 1]) {
          all.push_back({id, output_at(arena[id], w.first - 1, load), arena[id].area});
        }
        std::ranges::sort(all,
                          [](const Before& x, const Before& y) { return std::tuple{x.area, x.out.late(), x.id} < std::tuple{y.area, y.out.late(), y.id}; });
        for (const auto& b : all) {
          if (std::ranges::none_of(
                  list, [&](const Before& other) { return within(other.out.arrival, b.out.arrival, 1e-4f) && within(other.out.slew, b.out.slew, 1e-3f); })) {
            list.push_back(b);
          }
        }
        return list;
      };
      // The arc from the path input of a root, for every solution in front at one capacitance.
      struct Term {
        Path_arcs::Arc low, high;
      };
      std::map<std::tuple<uint32_t, unsigned, float>, std::vector<Term>> terms;
      const auto path_terms = [&](uint32_t id, unsigned pin, float cap) -> const std::vector<Term>& {
        auto [it, fresh] = terms.try_emplace(std::tuple{id, pin, cap});
        if (fresh) {
          for (const auto& b : sources(cap)) {
            const auto slow = arcs(id, pin, b.out.slew, high);
            it->second.push_back({low == high ? slow : arcs(id, pin, b.out.slew, low), slow});
          }
        }
        return it->second;
      };
      // The path input as a candidate can meet it at one capacitance: the latest solution in front, the earliest and
      // the present chain.
      const auto path_fronts = [&](float cap) {
        std::pair<std::array<Before, 3>, unsigned> met{};
        auto& [fronts, count] = met;
        if (!w.first) {
          fronts[count++] = {};
          return met;
        }
        const auto& list = sources(cap);
        if (list.empty()) {
          return met;
        }
        const auto [early, late] = std::ranges::minmax_element(list, {}, [](const Before& b) { return b.out.late(); });
        fronts[count++] = *late;
        if (early != late) {
          fronts[count++] = *early;
        }
        const auto& leaf = w.leaves[w.from];
        const auto id = present[w.first - 1];
        fronts[count++] = {id, output_at(arena[id], w.first - 1, std::max(0.f, leaf.load - leaf.own + cap)), 0};
        return met;
      };
      // One sized form behind each solution in front that it can follow. `chain` is the present cell behind the
      // present chain, which stays a solution whatever the fronts keep.
      float reached = inf;  // the earliest output of the sized forms priced since it was reset
      const auto evaluate = [&](const std::vector<Step>& form, const Gates& gates, bool chain) {
        const size_t steps = form.size();
        const auto root_id = gates[steps - 1];
        const auto& root = cells.gate(root_id);
        std::array<float, tmap::kMaxGatePins> cap{};
        std::array<unsigned, tmap::kMaxGatePins> pins{};
        std::array<float, max_steps> inner_load{};  // on the output of a step in front of the root
        double area = -w.retired;
        for (size_t i = 0; i < steps; ++i) {
          const auto& gate = cells.gate(gates[i]);
          area += gate.area;
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[i].inputs[k];
            if (ref >= leaves) {
              inner_load[ref - leaves] += gate.cap[k];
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
          return Output{leaf.arrival, leaf.slew}.after(leaf.wire + leaf.slope * (cap[ref] - leaf.own));
        };
        // What does not depend on the solution in front: the inputs off the path, and the steps only they reach.
        // A step `moves` when the path reaches it, through its own pins or through a step in front.
        std::array<Output, max_steps> inner{};
        std::array<bool, max_steps> moves{};
        for (size_t i = 0; i + 1 < steps; ++i) {
          const auto& gate = cells.gate(gates[i]);
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[i].inputs[k];
            if (ref >= leaves ? moves[ref - leaves] : on_path(ref)) {
              moves[i] = true;
              continue;
            }
            const auto in = ref >= leaves ? inner[ref - leaves] : side(ref);
            join(inner[i], in, arcs(gates[i], k, in.slew, inner_load[i]));
          }
        }
        Solution s;
        s.window = static_cast<uint32_t>(index);
        s.form = &form;
        s.gates = gates;
        Output side_low, side_high;
        std::array<uint8_t, tmap::kMaxGatePins> moving{};
        unsigned movers = 0;
        for (unsigned k = 0; k < root.pins; ++k) {
          const auto ref = form.back().inputs[k];
          if (ref >= leaves ? moves[ref - leaves] : on_path(ref)) {
            moving[movers++] = static_cast<uint8_t>(k);
            continue;
          }
          const auto in = ref >= leaves ? inner[ref - leaves] : side(ref);
          const auto slow = arcs(root_id, k, in.slew, high);
          join(side_high, in, slow);
          join(side_low, in, low == high ? slow : arcs(root_id, k, in.slew, low));
        }
        const float path_cap = w.first ? cap[w.from] : 0.f;
        std::array<const std::vector<Term>*, tmap::kMaxGatePins> direct{};
        const auto behind = [&](const Before& b, size_t at = ~size_t{0}) {
          s.before = b.id;
          s.area = b.area + area;
          const auto path = b.out.after(w.first ? w.leaves[w.from].wire : 0.f);
          auto out = inner;
          for (size_t i = 0; i + 1 < steps; ++i) {
            if (!moves[i]) {
              continue;
            }
            const auto& gate = cells.gate(gates[i]);
            for (unsigned k = 0; k < gate.pins; ++k) {
              const auto ref = form[i].inputs[k];
              if (ref >= leaves ? moves[ref - leaves] : on_path(ref)) {
                const auto in = ref >= leaves ? out[ref - leaves] : path;
                join(out[i], in, arcs(gates[i], k, in.slew, inner_load[i]));
              }
            }
          }
          s.low = side_low;
          s.high = side_high;
          for (unsigned m = 0; m < movers; ++m) {
            const auto k = moving[m];
            const auto ref = form.back().inputs[k];
            const auto in = ref >= leaves ? out[ref - leaves] : path;
            if (direct[m] && at < direct[m]->size()) {
              const auto& term = (*direct[m])[at];
              join(s.high, in, term.high);
              join(s.low, in, term.low);
              continue;
            }
            const auto slow = arcs(root_id, k, in.slew, high);
            join(s.high, in, slow);
            join(s.low, in, low == high ? slow : arcs(root_id, k, in.slew, low));
          }
        };
        if (chain) {
          Before own;
          if (w.first) {
            const auto id = present[w.first - 1];
            own = {id, output_at(arena[id], w.first - 1, w.leaves[w.from].load), arena[id].area};
          }
          behind(own);
          present[stage] = static_cast<int>(arena.size());
          arena.push_back(s);
          if (s.timed()) {
            offer(s);
          }
          return;
        }
        // Behind the present cells alone, at the load of the moment: what the timer is asked when a whole plan fails.
        if (present[stage] >= 0 && (area <= 1e-9 || exchange)) {
          Before own;
          if (w.first) {
            const auto id = present[w.first - 1];
            const auto& leaf = w.leaves[w.from];
            own = {id, output_at(arena[id], w.first - 1, std::max(0.f, leaf.load - leaf.own + cap[w.from])), arena[id].area};
          }
          behind(own);
          // Between the two ends of the load range the delay of a cell is close to a line.
          const auto at = output_at(s, stage, w.load).late();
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
        const auto& list = sources(path_cap);
        for (unsigned m = 0; w.first && m < movers; ++m) {
          if (form.back().inputs[moving[m]] < leaves) {
            direct[m] = &path_terms(root_id, moving[m], path_cap);
          }
        }
        for (size_t at = 0; at < list.size(); ++at) {
          const auto& b = list[at];
          behind(b, at);
          if (std::isfinite(s.high.late())) {
            reached = std::min(reached, s.high.late());
          }
          if (!s.timed()) {
            continue;
          }
          // Only a single competing solution can dominate both edges. The
          // fastest rise and fall may come from different cells.
          offer(s);
          if (!movers) {
            break;  // nothing of the path reaches the root: the cheapest solution in front is the only one
          }
        }
      };
      // The pin order of a form is solved, not enumerated. Its signals arrive at known times but for the one of the
      // path, so each group of pins takes them in the order whose latest output contribution is the earliest: a
      // bottleneck assignment on a matrix of at most six by six. It is solved with the path early, late and as it
      // is now, the cells in front first, and each order found is priced like any other form.
      std::vector<std::pair<uint64_t, const std::vector<Step>*>> seen;  // per form: the orders its strengths have asked for
      const auto price = [&](const std::vector<Step>& form, const Gates& gates) {
        const size_t steps = form.size();
        // A path with time to spare looks for area alone.
        if (spare > 0
            && std::transform_reduce(gates.begin(), gates.begin() + steps, 0.0, std::plus{}, [&](auto id) { return cells.gate(id).area; }) > w.retired - 1e-9) {
          return;
        }
        std::array<const Path_arcs::Groups*, max_steps> groups{};
        bool choice = false;
        for (size_t i = 0; i < steps; ++i) {
          groups[i] = &arcs.groups(gates[i]);
          for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
            choice |= (*groups[i])[k] != k;
          }
        }
        if (!choice) {
          evaluate(form, gates, false);
          return;
        }
        std::array<float, tmap::kMaxGatePins> cap{};
        std::array<float, max_steps> inner_load{};
        for (size_t i = 0; i < steps; ++i) {
          const auto& gate = cells.gate(gates[i]);
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[i].inputs[k];
            (ref >= leaves ? inner_load[ref - leaves] : cap[ref]) += gate.cap[k];
          }
        }
        const auto [fronts, count] = path_fronts(w.first ? cap[w.from] : 0.f);
        if (!count) {
          return;
        }
        // The arcs of the signals off the path do not depend on the front: read once for all three.
        static thread_local std::array<std::array<std::array<Path_arcs::Arc, tmap::kMaxGatePins>, tmap::kMaxGatePins>, max_steps> side_arc;
        std::array<std::array<uint16_t, tmap::kMaxGatePins>, max_steps> side_known{};
        std::array<uint64_t, 3> codes{};
        for (unsigned f = 0; f < count; ++f) {
          std::array<Output, max_steps> out{};
          std::array<std::array<uint8_t, tmap::kMaxGatePins>, max_steps> order{};  // per pin, the input of the form it reads
          for (size_t i = 0; i < steps; ++i) {
            const auto& gate = cells.gate(gates[i]);
            const float load = i + 1 == steps ? high : inner_load[i];
            // Input `j` of the form on pin `pin`: its arrival there and what the output is after it.
            const auto through = [&](unsigned j, unsigned pin) {
              const auto ref = form[i].inputs[j];
              Output in;
              bool fixed = false;
              if (ref >= leaves) {
                in = out[ref - leaves];
              } else if (w.first && static_cast<int>(ref) == w.from) {
                in = fronts[f].out.after(w.leaves[ref].wire);
              } else {
                const auto& leaf = w.leaves[ref];
                in = Output{leaf.arrival, leaf.slew}.after(leaf.wire + leaf.slope * (cap[ref] - gate.cap[j] + gate.cap[pin] - leaf.own));
                fixed = true;
              }
              Path_arcs::Arc arc;
              if (fixed && (side_known[i][j] >> pin) & 1) {
                arc = side_arc[i][j][pin];
              } else {
                arc = arcs(gates[i], pin, in.slew, load);
                if (fixed) {
                  side_arc[i][j][pin] = arc;
                  side_known[i][j] |= static_cast<uint16_t>(1u << pin);
                }
              }
              Output output;
              join(output, in, arc);
              return output;
            };
            for (unsigned k = 0; k < gate.pins; ++k) {
              order[i][k] = static_cast<uint8_t>(k);
            }
            for (unsigned lead = 0; lead < gate.pins; ++lead) {
              std::array<uint8_t, tmap::kMaxGatePins> pins{};
              unsigned n = 0;
              for (unsigned k = lead; k < gate.pins && (*groups[i])[lead] == lead; ++k) {
                if ((*groups[i])[k] == lead) {
                  pins[n++] = static_cast<uint8_t>(k);
                }
              }
              if (n < 2) {
                continue;
              }
              std::array<std::array<float, tmap::kMaxGatePins>, tmap::kMaxGatePins> cost{};  // signal a on pin b of the group
              for (unsigned a = 0; a < n; ++a) {
                for (unsigned d = 0; d < n; ++d) {
                  cost[a][d] = through(pins[a], pins[d]).late();
                }
              }
              // The latest contribution as early as it can be, then the next latest, and so on down.
              std::array<uint8_t, tmap::kMaxGatePins> now{}, best{};
              std::array<float, tmap::kMaxGatePins> held{}, best_held{};
              float best_worst = inf;
              unsigned used = 0;
              const auto place = [&](auto&& self, unsigned slot, float worst) -> void {
                if (worst > best_worst) {
                  return;
                }
                if (slot == n) {
                  auto sorted = held;
                  std::ranges::sort(sorted.begin(), sorted.begin() + n, std::greater{});
                  if (best_worst == inf || std::lexicographical_compare(sorted.begin(), sorted.begin() + n, best_held.begin(), best_held.begin() + n)) {
                    best = now;
                    best_held = sorted;
                    best_worst = worst;
                  }
                  return;
                }
                for (unsigned a = 0; a < n; ++a) {
                  if (!(used & (1u << a))) {
                    used |= 1u << a;
                    now[slot] = static_cast<uint8_t>(a);
                    held[slot] = cost[a][slot];
                    self(self, slot + 1, std::max(worst, cost[a][slot]));
                    used &= ~(1u << a);
                  }
                }
              };
              if (n <= tmap::kMaxLeaves) {
                place(place, 0, -inf);
              } else {
                // Too many orders to visit: the latest signal takes the fastest pin left, and so on.
                std::array<uint8_t, tmap::kMaxGatePins> signals{}, slots{};
                std::iota(signals.begin(), signals.begin() + n, uint8_t{0});
                std::iota(slots.begin(), slots.begin() + n, uint8_t{0});
                std::stable_sort(signals.begin(), signals.begin() + n, [&](auto x, auto y) { return cost[x][0] > cost[y][0]; });
                std::stable_sort(slots.begin(), slots.begin() + n, [&](auto x, auto y) { return cost[signals[0]][x] < cost[signals[0]][y]; });
                best_worst = 0;
                for (unsigned d = 0; d < n; ++d) {
                  best[slots[d]] = signals[d];
                }
              }
              for (unsigned d = 0; d < n && std::isfinite(best_worst); ++d) {
                order[i][pins[d]] = pins[best[d]];
              }
            }
            for (unsigned k = 0; i + 1 < steps && k < gate.pins; ++k) {
              const auto at = through(order[i][k], k);
              for (unsigned edge = 0; edge < 2; ++edge) {
                out[i].arrival[edge] = std::max(out[i].arrival[edge], at.arrival[edge]);
                out[i].slew[edge] = std::max(out[i].slew[edge], at.slew[edge]);
              }
            }
            for (unsigned k = 0; k < gate.pins; ++k) {
              codes[f] = (codes[f] ^ (order[i][k] + 1u)) * 0x100000001B3ULL;
            }
          }
          if (std::ranges::find(codes.begin(), codes.begin() + f, codes[f]) != codes.begin() + f) {
            continue;
          }
          auto at = std::ranges::find(seen, codes[f], [](const auto& known) { return known.first; });
          if (at == seen.end()) {
            auto& steps_in_order = ordered.emplace_back(form);
            for (size_t i = 0; i < steps; ++i) {
              for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
                steps_in_order[i].inputs[k] = form[i].inputs[order[i][k]];
              }
            }
            seen.emplace_back(codes[f], &steps_in_order);
            at = seen.end() - 1;
          }
          evaluate(*at->second, gates, false);
        }
      };
      if (!w.kept.empty()) {
        if (w.first != w.last || w.kept.size() != 1 || w.kept.front().inputs.size() != cells.gate(w.kept.front().gate).pins
            || std::ranges::any_of(w.kept.front().inputs, [&](auto ref) { return ref >= leaves || ref >= tmap::kMaxGatePins; })) {
          throw std::invalid_argument("present path cell does not fit its window");
        }
        const auto now = w.kept.front().gate;
        evaluate(w.kept, {now}, true);
        for (const auto size : cells.sizes(now)) {
          if (size == now && !w.first) {
            continue;  // the present chain already is this solution
          }
          if (size != now && !w.sized) {
            continue;
          }
          evaluate(w.kept, {size}, false);
        }
      }
      for (const auto& form : w.forms) {
        bool fits = !form.empty() && form.size() <= max_steps && leaves <= tmap::kMaxGatePins;
        for (size_t i = 0; fits && i < form.size(); ++i) {
          // A step reads leaves and steps in front of it, and every step in front of the root is read.
          fits = form[i].inputs.size() == cells.gate(form[i].gate).pins && std::ranges::all_of(form[i].inputs, [&](auto ref) { return ref < leaves + i; })
                 && (i + 1 == form.size() || std::ranges::any_of(form, [&](const Step& later) { return std::ranges::contains(later.inputs, leaves + i); }));
        }
        if (!fits) {
          continue;
        }
        // Every strength of every step.
        seen.clear();
        std::array<std::span<const uint32_t>, max_steps> sizes;
        std::array<size_t, max_steps> at{};
        Gates gates{};
        size_t combinations = 1;  // no more than just above the limit
        for (size_t i = 0; i < form.size(); ++i) {
          sizes[i] = cells.sizes(form[i].gate);
          combinations = std::min(all_strengths + 1, combinations * sizes[i].size());
        }
        if (combinations > all_strengths) {
          // From the smallest strengths, the one step up that helps the output most per area, while one helps.
          for (size_t i = 0; i < form.size(); ++i) {
            gates[i] = sizes[i][0];
          }
          reached = inf;
          price(form, gates);
          for (float now = reached; std::isfinite(now);) {
            size_t up = form.size();
            float best = now, rate = 0;
            for (size_t i = 0; i < form.size(); ++i) {
              if (at[i] + 1 == sizes[i].size()) {
                continue;
              }
              auto larger = gates;
              larger[i] = sizes[i][at[i] + 1];
              reached = inf;
              price(form, larger);
              const float gain = (now - reached) / static_cast<float>(std::max(1e-6, cells.gate(larger[i]).area - cells.gate(gates[i]).area));
              if (reached < now - 1e-3f && gain > rate) {
                up = i;
                rate = gain;
                best = reached;
              }
            }
            if (up == form.size()) {
              break;
            }
            gates[up] = sizes[up][++at[up]];
            now = best;
          }
          continue;
        }
        for (bool more = true; more;) {
          for (size_t i = 0; i < form.size(); ++i) {
            gates[i] = sizes[i][at[i]];
          }
          price(form, gates);
          more = false;
          for (size_t i = form.size(); i-- && !more;) {
            more = ++at[i] < sizes[i].size();
            if (!more) {
              at[i] = 0;
            }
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
  result.arrival = arena[present[stages - 1]].high.late();  // the last stage has one load
  struct Final {
    float arrival;
    double area;
    int id;
  };
  const auto cost = [&](double area, float later) { return exchange(area, spare > 0 ? std::max(0.F, later - spare) : later); };
  std::vector<Final> finals;
  for (const auto id : front[stages - 1]) {
    const Final f{arena[id].high.late(), arena[id].area, id};
    const bool pays = exchange ? cost(f.area, f.arrival - result.arrival) < -1e-6 : spare > 0 && f.area < -1e-9 && f.arrival <= result.arrival + spare;
    if (pays || (f.area <= 1e-9 && f.arrival <= result.arrival + 1e-4f && (f.arrival < result.arrival - 1e-3f || f.area < -1e-9))) {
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
    const float now = output_at(arena[present[w.last]], w.last, w.load).late();
    const float span = now - (w.first ? output_at(arena[present[w.first - 1]], w.first - 1, w.leaves[w.from].load).late() : now - 20);
    std::erase_if(list, [&](const Alone& a) {
      const bool pays = exchange && cost(a.area, a.arrival - now) < 0;
      return !pays && (a.area > 1e-9 || a.arrival > now + 0.1f * std::max(span, 1.f));
    });
    // By arrival, then area: one that is no smaller than an earlier one of its window gains nothing over it.
    double smallest = std::numeric_limits<double>::infinity();
    for (auto& a : list) {
      if (a.area < smallest - 1e-9) {
        smallest = a.area;
        result.singles.push_back({{std::move(a.choice)}, result.arrival + a.arrival - now, a.area});
      }
    }
  }
  return result;
}
}  // namespace livehd::bsyn
