// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backpath.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <deque>
#include <functional>
#include <numeric>
#include <stdexcept>

#include "absl/container/flat_hash_map.h"
#include "debug_env.hpp"

namespace livehd::bsyn {
namespace {
constexpr float inf = std::numeric_limits<float>::infinity();
// What rounding can add to a bound or take from a price: some sixty times that of one operation on the largest number in them.
constexpr float rounding = 4e-6f;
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
// interpolation in it. Between grid points this is at or above the worst of the tables, never below. The loads do repeat: a
// stage has two, and those inside a form are sums of a few pins. So the grids of a cell are kept with a load solved, and what
// is left of a query is an interpolation over the transition.
class Path_arcs {
  const tmap::Match_library& cells;

public:
  using Lanes = std::array<float, 4>;  // of an output: the delays of its rise and fall, and their transitions
  struct Segment {
    uint32_t at;  // the point in front
    float along;  // from it to the next one
  };
  // The input transitions of a grid, at least two.
  struct Axis {
    static constexpr size_t block = 8;
    std::vector<float> points;
    std::vector<float> inside;  // those between the first and the last, filled up to whole blocks with NaN, which no value reaches
    explicit Axis(std::vector<float> slews) : points(std::move(slews)) {
      if (points.size() < 2) {
        points.push_back(points.front() + 1);
      }
      inside.assign(points.begin() + 1, points.end() - 1);
      inside.resize((inside.size() + block - 1) / block * block, std::numeric_limits<float>::quiet_NaN());
    }
    // Where a value falls. The end segments reach beyond the axis.
    [[nodiscard]] Segment segment(float value) const {
      uint32_t at = 0;
      for (const auto* p = inside.data(); p != inside.data() + inside.size(); p += block) {
        for (size_t i = 0; i < block; ++i) {
          at += p[i] <= value;
        }
      }
      return {at, (value - points[at]) / (points[at + 1] - points[at])};
    }
  };
  // A pin of a cell at one load.
  struct Curve {
    const Axis* axis = nullptr;
    std::array<const Lanes*, 2> values{};  // behind the same edge of the input and the opposite one, null without such an arc
  };
  using Curves = std::array<Curve, tmap::kMaxGatePins>;
  // A cell whose signals may trade places within the groups of its pins.
  struct Pins {
    Pin_groups groups{};
    std::array<float, tmap::kMaxGatePins> least{}, most{};  // the capacitances in the group of each pin
  };
  // No signal on any pin of a group gets a smaller delay or output transition than this at its transition or a slower one, up to
  // the end of the axis, and at the load asked for or a larger one. Per pin, that of its group.
  struct Floors {
    Curves curves;
    float slowest = 0;  // the output transition, for inputs within the axes and up to twice the load
  };

private:
  struct Grid {
    const Axis* axis = nullptr;
    std::vector<float> loads;
    std::array<std::vector<Lanes>, 2> values;  // row-major by input transition, empty where there is no such arc
  };
  template <typename Kept>
  struct Solved {
    Kept curves;
    std::vector<Lanes> lines;  // what they point at
  };
  template <typename Kept>
  using By_load = absl::flat_hash_map<uint64_t, std::unique_ptr<const Solved<Kept>>>;  // per cell and load
  static constexpr size_t limit = 1 << 12;
  std::deque<Axis> axes;
  std::vector<Grid> grids, floor_grids;  // per cell and pin
  By_load<Curves> solved;
  By_load<Floors> solved_floors;
  std::vector<std::unique_ptr<const Pins>> pins_of;

  const Axis* axis_of(std::vector<float> points) {
    Axis made(std::move(points));
    const auto at = std::ranges::find(axes, made.points, &Axis::points);
    return at != axes.end() ? &*at : &axes.emplace_back(std::move(made));
  }
  static void sort_axis(std::vector<float>& axis) {
    std::ranges::sort(axis);
    axis.erase(std::unique(axis.begin(), axis.end()), axis.end());
    if (axis.empty()) {
      axis.push_back(0);
    }
  }
  const Grid& grid(uint32_t id, unsigned pin) {
    if (grids.empty()) {
      grids.resize(cells.size() * tmap::kMaxGatePins);
    }
    auto& g = grids[id * tmap::kMaxGatePins + pin];
    if (g.axis) {
      return g;
    }
    const auto& gate = cells.gate(id);
    const auto& arc = gate.arcs[pin];
    std::vector<float> slews;
    using liberty::timing::Variable;
    for (const auto* tables : {&arc.delay, &arc.slew}) {
      for (const auto& table : *tables) {
        for (const auto& [variable, axis] : {
                 std::pair{table.x_variable, &table.x},
                 std::pair{table.y_variable, &table.y}
        }) {
          if (variable == Variable::input_slew || variable == Variable::output_load) {
            auto& mine = variable == Variable::input_slew ? slews : g.loads;
            mine.insert(mine.end(), axis->begin(), axis->end());
          }
        }
      }
    }
    sort_axis(slews);
    sort_axis(g.loads);
    for (unsigned opposite = 0; opposite < 2; ++opposite) {
      const auto times = [&](const tmap::Gate::Arc::Kind& kind) { return opposite ? kind.opposite : kind.same; };
      if (!arc.delay.empty() && std::ranges::none_of(arc.delay_kind, times)) {
        continue;
      }
      for (const auto slew : slews) {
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
      if (slews.size() < 2) {  // the second point of the axis
        g.values[opposite].resize(2 * g.loads.size());
        std::copy_n(g.values[opposite].begin(), g.loads.size(), g.values[opposite].begin() + static_cast<ptrdiff_t>(g.loads.size()));
      }
    }
    g.axis = axis_of(std::move(slews));
    return g;
  }
  // What rounding can do to a value read far beyond a short segment: it grows with the distance in lengths of the segment.
  static float stretched(float a, float b, float along) { return rounding * std::abs(along) * (std::abs(a) + std::abs(b)); }
  // The grid at a load, one entry per input transition. The end segments of the loads reach beyond them. For a bound every value
  // moves by what rounding can do to it, up or down (`side`).
  static void solve(const Grid& g, unsigned opposite, float load, Lanes* line, float side = 0) {
    const size_t width = g.loads.size(), right = width > 1;
    size_t column = 0;
    while (column + 2 < width && g.loads[column + 1] <= load) {
      ++column;
    }
    const float across = right ? (load - g.loads[column]) / (g.loads[column + 1] - g.loads[column]) : 0.f;
    const auto& values = g.values[opposite];
    for (size_t row = 0; row < values.size(); row += width, ++line) {
      const auto* p = values.data() + row + column;
      for (unsigned k = 0; k < 4; ++k) {
        (*line)[k] = p[0][k] + (p[right][k] - p[0][k]) * across;
        if (side != 0) {
          (*line)[k] += side * stretched(p[0][k], p[right][k], across);
        }
      }
    }
  }
  static void solve(const Grid& g, float load, Curve& curve, std::vector<Lanes>& lines) {
    curve.axis = g.axis;
    for (unsigned opposite = 0; opposite < 2; ++opposite) {
      if (!g.values[opposite].empty()) {
        const auto at = lines.size();
        lines.resize(at + g.axis->points.size());
        solve(g, opposite, load, lines.data() + at);
        curve.values[opposite] = lines.data() + at;
      }
    }
  }
  // The least of the grids of a group of pins at every point, or at a slower transition or a larger load. Its axes start at
  // zero, where the end segments of the grids lead, and its loads end far beyond theirs.
  const Grid& floor_grid(uint32_t id, unsigned lead) {
    if (floor_grids.empty()) {
      floor_grids.resize(cells.size() * tmap::kMaxGatePins);
    }
    auto& g = floor_grids[id * tmap::kMaxGatePins + lead];
    if (g.axis) {
      return g;
    }
    const auto& groups = pins(id).groups;
    std::vector<const Grid*> parts;
    std::vector<float> slews{0};
    g.loads = {0};
    for (unsigned pin = lead; pin < cells.gate(id).pins; ++pin) {
      if (groups[pin] == lead) {
        const auto& part = *parts.emplace_back(&grid(id, pin));
        slews.insert(slews.end(), part.axis->points.begin(), part.axis->points.end());
        g.loads.insert(g.loads.end(), part.loads.begin(), part.loads.end());
      }
    }
    sort_axis(slews);
    sort_axis(g.loads);
    g.loads.push_back(16 * std::max(1.f, g.loads.back()));
    const size_t width = g.loads.size();
    for (unsigned opposite = 0; opposite < 2; ++opposite) {
      if (std::ranges::any_of(parts, [&](const Grid* part) { return part->values[opposite].empty(); })) {
        continue;
      }
      auto& values = g.values[opposite];
      values.assign(slews.size() * width, {inf, inf, inf, inf});
      std::vector<Lanes> line;
      for (const auto* part : parts) {
        line.resize(part->axis->points.size());
        for (size_t column = 0; column < width; ++column) {
          solve(*part, opposite, g.loads[column], line.data(), -1);
          for (size_t row = 0; row < slews.size(); ++row) {
            const auto [at, along] = part->axis->segment(slews[row]);
            for (unsigned k = 0; k < 4; ++k) {
              auto& least = values[row * width + column][k];
              const float a = line[at][k], b = line[at + 1][k];
              least = std::min(least, a + (b - a) * along - stretched(a, b, along));
            }
          }
        }
      }
      for (size_t row = slews.size(); row--;) {
        for (size_t column = width; column--;) {
          for (unsigned k = 0; k < 4; ++k) {
            auto& least = values[row * width + column][k];
            least = std::min(
                {least, row + 1 < slews.size() ? values[(row + 1) * width + column][k] : inf, column + 1 < width ? values[row * width + column + 1][k] : inf});
          }
        }
      }
      if (std::ranges::any_of(values, [](const Lanes& at) { return std::ranges::any_of(at, [](float x) { return !std::isfinite(x); }); })) {
        values.clear();
      }
    }
    g.axis = axis_of(std::move(slews));
    return g;
  }
  static uint64_t key(uint32_t id, float load) { return uint64_t{id} << 32 | std::bit_cast<uint32_t>(load); }

public:
  explicit Path_arcs(const tmap::Match_library& lib) : cells(lib) {}
  bool of(const tmap::Match_library& lib) const { return &cells == &lib; }
  const Pins& pins(uint32_t id) {
    pins_of.resize(cells.size());
    auto& known = pins_of[id];
    if (!known) {
      const auto& gate = cells.gate(id);
      Pins made{.groups = pin_groups(cells.cells().type(id)), .least = gate.cap, .most = gate.cap};
      for (unsigned pin = 0; pin < gate.pins; ++pin) {
        for (unsigned other = 0; other < gate.pins; ++other) {
          if (made.groups[other] == made.groups[pin]) {
            made.least[pin] = std::min(made.least[pin], gate.cap[other]);
            made.most[pin] = std::max(made.most[pin], gate.cap[other]);
          }
        }
      }
      known = std::make_unique<const Pins>(made);
    }
    return *known;
  }
  // The pins of a cell at a load, and the floors of their groups. They stay where they are until trim().
  const Curves& operator()(uint32_t id, float load) {
    auto& slot = solved[key(id, load)];
    if (!slot) {
      auto made = std::make_unique<Solved<Curves>>();
      size_t size = 0;
      for (unsigned pin = 0; pin < cells.gate(id).pins; ++pin) {
        size += 2 * grid(id, pin).axis->points.size();
      }
      made->lines.reserve(size);
      for (unsigned pin = 0; pin < cells.gate(id).pins; ++pin) {
        solve(grid(id, pin), load, made->curves[pin], made->lines);
      }
      slot = std::move(made);
    }
    return slot->curves;
  }
  const Floors& floors(uint32_t id, float load) {
    auto& slot = solved_floors[key(id, load)];
    if (!slot) {
      auto made = std::make_unique<Solved<Floors>>();
      const auto& groups = pins(id).groups;
      size_t size = 0;
      for (unsigned pin = 0; pin < cells.gate(id).pins; ++pin) {
        size += groups[pin] == pin ? 2 * floor_grid(id, pin).axis->points.size() : 0;
      }
      made->lines.reserve(size);
      auto& [curves, slowest] = made->curves;
      for (unsigned pin = 0; pin < cells.gate(id).pins; ++pin) {
        if (groups[pin] != pin) {
          curves[pin] = curves[groups[pin]];
        } else if (const auto& floor = floor_grid(id, pin); 2 * load <= floor.loads.back()) {
          solve(floor, load, curves[pin], made->lines);
        } else {
          curves[pin].axis = floor.axis;  // no floor known
        }
        // Between two points of the grid nothing is above the higher one. The other pins of the group can have a longer axis.
        const auto& g = grid(id, pin);
        const std::array ends{g.axis->segment(0), g.axis->segment(curves[pin].axis->points.back())};
        const auto points = g.axis->points.size();
        std::vector<Lanes> line(points + ends.size());
        for (size_t column = 0; column < g.loads.size() + 2; ++column) {
          const float at = column < g.loads.size() ? std::clamp(g.loads[column], load, 2 * load) : column == g.loads.size() ? load : 2 * load;
          for (unsigned opposite = 0; opposite < 2; ++opposite) {
            if (!g.values[opposite].empty()) {
              solve(g, opposite, at, line.data(), 1);
              for (size_t end = 0; end < ends.size(); ++end) {
                const auto [row, along] = ends[end];
                for (unsigned k = 2; k < 4; ++k) {
                  const float a = line[row][k], b = line[row + 1][k];
                  line[points + end][k] = a + (b - a) * along + stretched(a, b, along);
                }
              }
              for (const auto& lanes : line) {
                slowest = std::max({slowest, lanes[2], lanes[3]});
              }
            }
          }
        }
      }
      slot = std::move(made);
    }
    return slot->curves;
  }
  void trim() {
    if (solved.size() > limit) {
      solved.clear();
    }
    if (solved_floors.size() > limit) {
      solved_floors.clear();
    }
  }
};
std::shared_ptr<Path_arcs> path_arcs(const tmap::Match_library& cells) { return std::make_shared<Path_arcs>(cells); }

namespace {
// One more input of a cell: an edge of its output is as late as the latest edge behind it. The transitions of the input fall in
// the segments `rise` and `fall` of the curve.
void join(Output& out, const Output& in, const Path_arcs::Curve& curve, const Path_arcs::Segment& rise, const Path_arcs::Segment& fall) {
  for (unsigned opposite = 0; opposite < 2; ++opposite) {
    const auto* line = curve.values[opposite];
    for (unsigned edge = 0; edge < 2 && line; ++edge) {
      // Behind the opposite edge the rise of the output sees the transition of the fall.
      const auto from = edge ^ opposite;
      if (in.arrival[from] == -inf) {
        continue;
      }
      const auto& [at, along] = from ? fall : rise;
      const auto value = [&row = line[at], &next = line[at + 1], t = along](unsigned k) { return row[k] + (next[k] - row[k]) * t; };
      const float slew = value(2 + edge);
      out.arrival[edge] = std::max(out.arrival[edge], in.arrival[from] + value(edge));
      out.slew[edge] = std::max(out.slew[edge], slew > 0 ? slew : in.slew[from]);
    }
  }
}
void join(Output& out, const Output& in, const Path_arcs::Curve& curve) {
  const auto rise = curve.axis->segment(in.slew[0]);
  join(out, in, curve, rise, in.slew[0] == in.slew[1] ? rise : curve.axis->segment(in.slew[1]));
}
// The outputs of one cell at two loads.
void join(Output& low, Output& high, const Output& in, const Path_arcs::Curve& at_low, const Path_arcs::Curve& at_high) {
  const auto rise = at_high.axis->segment(in.slew[0]), fall = in.slew[0] == in.slew[1] ? rise : at_high.axis->segment(in.slew[1]);
  join(low, in, at_low, rise, fall);
  join(high, in, at_high, rise, fall);
}
// One more input, where the output behind it alone is known.
void join(Output& out, const Output& alone) {
  for (unsigned edge = 0; edge < 2; ++edge) {
    out.arrival[edge] = std::max(out.arrival[edge], alone.arrival[edge]);
    out.slew[edge] = std::max(out.slew[edge], alone.slew[edge]);
  }
}
bool within(const Edges& a, const Edges& b, float more) { return a[0] <= b[0] + more && a[1] <= b[1] + more; }
bool beats(const Solution& a, const Solution& b, float time, double area) {
  return a.area <= b.area + area && within(a.low.arrival, b.low.arrival, time) && within(a.high.arrival, b.high.arrival, time)
         && within(a.low.slew, b.low.slew, 8 * time) && within(a.high.slew, b.high.slew, 8 * time);
}
// A signal inside a form whose pin order is still open: nothing it can become is earlier or faster.
struct Bound {
  Edges fixed{-inf, -inf};  // the arrival behind the signals off the path
  std::array<Edges, 2> path{
      Edges{-inf, -inf},
      Edges{-inf, -inf}
  };  // per edge, the delay from each edge of the path input
  Edges slew{};
  std::array<bool, 2> launched{};  // the edge arrives, whatever solution is in front
  float slowest = 0;               // no transition is above it
};
// One more input of a cell. False: the floor does not hold for its transitions.
bool join(Bound& out, const Bound& in, const Path_arcs::Curve& floor) {
  if (in.slowest > floor.axis->points.back()) {
    return false;
  }
  const std::array segments{floor.axis->segment(in.slew[0]), floor.axis->segment(in.slew[1])};
  for (unsigned opposite = 0; opposite < 2; ++opposite) {
    const auto* line = floor.values[opposite];
    for (unsigned edge = 0; edge < 2 && line; ++edge) {
      const auto from = edge ^ opposite;
      const auto& [at, along] = segments[from];
      const auto value = [&row = line[at], &next = line[at + 1], t = along](unsigned k) { return row[k] + (next[k] - row[k]) * t; };
      const float delay = value(edge);
      out.fixed[edge] = std::max(out.fixed[edge], in.fixed[from] + delay);
      for (unsigned launch = 0; launch < 2; ++launch) {
        out.path[edge][launch] = std::max(out.path[edge][launch], in.path[from][launch] + delay);
      }
      if (in.launched[from]) {
        out.launched[edge] = true;
        out.slew[edge] = std::max(out.slew[edge], value(2 + edge));
      }
    }
  }
  out.slowest = std::max(out.slowest, in.slowest);
  return true;
}
float below(float value, float noise) { return value - (noise + rounding * std::abs(value)); }
// The noise of a sum with terms up to this size, however small the sum is.
float noise_of(float size) { return 4e-3f + rounding * size; }
float size_of(const Edges& arrival) {
  float most = 0;
  for (const float at : arrival) {
    most = std::isfinite(at) ? std::max(most, std::abs(at)) : most;
  }
  return most;
}
bool holds(const Output& bound, const Output& priced) { return within(bound.arrival, priced.arrival, 0) && within(bound.slew, priced.slew, 0); }
void require(bool good, const char* what) {
  if (!good) {
    throw std::logic_error(what);
  }
}
}  // namespace

double Path_price::operator()(double more, double later) const {
  return std::max(0., area + more) * std::pow(std::max(0., 1 + later / delay), exponent) - area;
}

Path_selection select_path(std::span<const Path_window> windows, const tmap::Match_library& cells, xag::Budget& work, size_t limit, Path_arcs* shared,
                           const Path_price& exchange, float spare, bool check) {
  check |= debug::env<"LHD_BSYN_CHECK">() != nullptr;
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
  arcs.trim();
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
    unsigned merges = 0;  // changes of the tolerance
    const auto thin = [&] {
      for (bool first = merge_time<0.01f; kept.size()> front_limit; first = false) {
        result.thinned += first;
        ++merges;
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
    const auto beaten = [&](const Solution& s) {
      const double area = merge_area * std::max(1.0, std::abs(s.area));
      return std::ranges::any_of(kept, [&](const Solution& other) { return beats(other, s, merge_time, area); });
    };
    const auto offer = [&](const Solution& s) {
      if (beaten(s)) {
        return;
      }
      std::erase_if(kept, [&](const Solution& other) { return beats(s, other, 0, 0); });
      kept.push_back(s);
      if (kept.size() > 3 * front_limit) {
        thin();
      }
    };
    // The arcs of a root at both loads of the stage.
    struct Root_curves {
      const Path_arcs::Curves *low = nullptr, *high = nullptr;
      const Path_arcs::Floors *low_floors = nullptr, *high_floors = nullptr;
    };
    std::vector<Root_curves> roots(cells.size());
    const auto root_curves = [&](uint32_t id) -> const Root_curves& {
      auto& at = roots[id];
      if (!at.low) {
        at = {&arcs(id, low), &arcs(id, high), &arcs.floors(id, low), &arcs.floors(id, high)};
      }
      return at;
    };
    size_t last_winner = 0;  // of the solutions kept, the one that settled the last question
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
      // The path input as a candidate can meet it: `list` holds the solutions, and `met` the latest of them, the earliest and the
      // present chain.
      struct Term {
        Output low, high;
      };
      struct Sources {
        std::vector<Before> list;
        std::array<Before, 3> met;
        unsigned count = 0;
        // The output of a root behind each of them through the path input alone, per cell and pin.
        absl::flat_hash_map<uint32_t, std::vector<Term>> terms;
      };
      absl::flat_hash_map<float, std::unique_ptr<Sources>> before;
      const auto sources = [&](float cap) -> Sources& {
        auto& known = before[cap];
        if (known) {
          return *known;
        }
        known = std::make_unique<Sources>();
        auto& [list, met, count, terms] = *known;
        if (!w.first) {
          list.emplace_back();
          met[count++] = {};
          return *known;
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
        if (!list.empty()) {
          const auto [early, late] = std::ranges::minmax_element(list, {}, [](const Before& b) { return b.out.late(); });
          met[count++] = *late;
          if (early != late) {
            met[count++] = *early;
          }
          const auto id = present[w.first - 1];
          met[count++] = {id, output_at(arena[id], w.first - 1, load), 0};
        }
        return *known;
      };
      const float path_wire = w.first ? w.leaves[w.from].wire : 0.f;
      const auto path_terms = [&](uint32_t id, unsigned pin, Sources& in_front) -> const std::vector<Term>& {
        auto [it, fresh] = in_front.terms.try_emplace(id * tmap::kMaxGatePins + pin);
        if (fresh) {
          const auto& curves = root_curves(id);
          it->second.resize(in_front.list.size());
          for (size_t i = 0; i < in_front.list.size(); ++i) {
            join(it->second[i].low, it->second[i].high, in_front.list[i].out.after(path_wire), (*curves.low)[pin], (*curves.high)[pin]);
          }
        }
        return it->second;
      };
      // One sized form behind each solution in front that it can follow. `chain` is the present cell behind the
      // present chain, which stays a solution whatever the fronts keep.
      float reached = inf;  // the earliest output of the sized forms priced since it was reset
      // For a check, the bounds of a form: of the single change, of the output at both loads behind each solution in front, and from
      // above of the transitions behind the steps in front of the root.
      struct Bounds {
        float alone = -inf;
        std::vector<std::array<Output, 2>> ahead;
        std::array<float, max_steps> slowest{};
      } bounds;
      // What pricing a form can still change: the single changes for the timer, and the solutions behind these solutions in front.
      struct Open {
        bool alone = true;
        uint32_t ahead = ~uint32_t{0};
        unsigned merges = ~0u;  // it says so of the solutions kept until they merge again
        float matters = -inf;   // no output passed over is earlier
        const Bounds* bounds = nullptr;
        [[nodiscard]] bool any() const { return alone || ahead; }
      };
      static_assert(front_limit <= 32);
      const auto evaluate = [&](const std::vector<Step>& form, const Gates& gates, bool chain, const Open& open = {}) {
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
        result.candidates += open.any();
        const auto on_path = [&](unsigned ref) { return w.first && static_cast<int>(ref) == w.from; };
        const auto side = [&](unsigned ref) {
          const auto& leaf = w.leaves[ref];
          return Output{leaf.arrival, leaf.slew}.after(leaf.wire + leaf.slope * (cap[ref] - leaf.own));
        };
        // What does not depend on the solution in front: the inputs off the path, and the steps only they reach.
        // A step `moves` when the path reaches it, through its own pins or through a step in front.
        std::array<Output, max_steps> inner{};
        std::array<bool, max_steps> moves{};
        // The pins the path does reach: of step `to`, behind step `from`, or behind the path input itself.
        constexpr uint8_t path_input = ~uint8_t{0};
        struct Link {
          uint8_t to = 0, from = path_input;
          const Path_arcs::Curve *low = nullptr, *high = nullptr;  // at the two loads of a root. An inner step has one.
          const Term* direct = nullptr;                            // per solution in front
        };
        std::array<Link, max_steps * tmap::kMaxGatePins> links;
        size_t inside = 0;  // of the links, those of the steps in front of the root
        for (size_t i = 0; i + 1 < steps; ++i) {
          const auto& gate = cells.gate(gates[i]);
          const auto& curves = arcs(gates[i], inner_load[i]);
          for (unsigned k = 0; k < gate.pins; ++k) {
            const auto ref = form[i].inputs[k];
            const auto& curve = curves[k];
            if (ref >= leaves ? moves[ref - leaves] : on_path(ref)) {
              moves[i] = true;
              links[inside++] = {static_cast<uint8_t>(i), ref >= leaves ? static_cast<uint8_t>(ref - leaves) : path_input, nullptr, &curve, nullptr};
              continue;
            }
            join(inner[i], ref >= leaves ? inner[ref - leaves] : side(ref), curve);
          }
        }
        Solution s;
        s.window = static_cast<uint32_t>(index);
        s.form = &form;
        s.gates = gates;
        Output side_low, side_high;
        const auto& root_at = root_curves(root_id);
        size_t reaching = inside;
        for (unsigned k = 0; k < root.pins; ++k) {
          const auto ref = form.back().inputs[k];
          const auto &at_low = (*root_at.low)[k], &at_high = (*root_at.high)[k];
          if (ref >= leaves ? moves[ref - leaves] : on_path(ref)) {
            links[reaching++] = {static_cast<uint8_t>(k), ref >= leaves ? static_cast<uint8_t>(ref - leaves) : path_input, &at_low, &at_high, nullptr};
            continue;
          }
          join(side_low, side_high, ref >= leaves ? inner[ref - leaves] : side(ref), at_low, at_high);
        }
        const size_t movers = reaching - inside;
        const float path_cap = w.first ? cap[w.from] : 0.f;
        auto out = inner;
        const auto behind = [&](const Before& b, size_t at = 0) {
          s.before = b.id;
          s.area = b.area + area;
          const auto path = b.out.after(path_wire);
          for (size_t i = 0; i < inside; ++i) {
            const auto& link = links[i];
            if (!i || links[i - 1].to != link.to) {
              out[link.to] = inner[link.to];
            }
            join(out[link.to], link.from == path_input ? path : out[link.from], *link.high);
          }
          s.low = side_low;
          s.high = side_high;
          for (size_t i = inside; i < reaching; ++i) {
            const auto& link = links[i];
            if (link.direct) {
              join(s.low, link.direct[at].low);
              join(s.high, link.direct[at].high);
            } else {
              join(s.low, s.high, link.from == path_input ? path : out[link.from], *link.low, *link.high);
            }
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
        if ((open.alone || check) && present[stage] >= 0 && (area <= 1e-9 || exchange)) {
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
          const bool enters = std::isfinite(at) && (list.size() < alone_limit || pos != list.end());
          if (check) {
            require(!open.bounds || open.bounds->alone <= at, "bsyn check: a single change is faster than its bound");
            require(open.alone || !enters, "bsyn check: a single change passed over is among the fastest");
          }
          if (enters) {
            auto choice = choice_of(s);
            if (choice.steps != w.kept) {
              list.insert(pos, {at, area, std::move(choice)});
              if (list.size() > alone_limit) {
                list.pop_back();
              }
            }
          }
        }
        auto& in_front = sources(path_cap);
        const auto& list = in_front.list;
        for (size_t i = inside; i < reaching; ++i) {
          if (links[i].from == path_input) {
            links[i].direct = path_terms(root_id, links[i].to, in_front).data();
          }
        }
        for (size_t at = 0; at < list.size(); ++at) {
          const auto& b = list[at];
          const auto place = static_cast<unsigned>(w.first ? b.id - front[w.first - 1].front() : 0);
          const bool passed = open.merges == merges && !(open.ahead >> place & 1);
          if (!passed || check) {
            behind(b, at);
          }
          if (check && open.bounds) {
            const auto& [least_low, least_high] = open.bounds->ahead[place];
            require(holds(least_low, s.low) && holds(least_high, s.high), "bsyn check: a form is faster than its bound");
            for (size_t i = 0; i + 1 < steps; ++i) {
              require(below(std::max(out[i].slew[0], out[i].slew[1]), noise_of(0)) <= open.bounds->slowest[i],
                      "bsyn check: a transition is slower than its bound");
            }
          }
          if (passed) {
            require(!check || (!(s.high.late() < open.matters) && (!s.timed() || beaten(s))), "bsyn check: a form passed over is not beaten");
            if (!movers) {
              break;
            }
            continue;
          }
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
      // Most sized forms are beaten behind most solutions in front, whatever the order of their pins. A form is bounded from below
      // once: with every signal on the best pin of its group, the smallest loads and the fastest transitions in front. Where the
      // solutions kept beat even that, pricing the form would change nothing, and it is passed over.
      struct Ahead {
        struct One {
          double area = 0;
          Edges arrival{-inf, -inf};  // at the window
        };
        std::vector<One> list;  // as in the front
        One chain;              // the present cells
        Bound signal;           // the path input behind any of them
        float noise = 0;        // of the arrivals behind them
      };
      float side_size = 0;  // of the terms of an arrival off the path
      for (const auto& leaf : w.leaves) {
        side_size = std::max(side_size, size_of(leaf.arrival) + std::abs(leaf.wire) + std::abs(leaf.slope * leaf.own));
      }
      absl::flat_hash_map<uint64_t, std::unique_ptr<const Ahead>> aheads;  // per range of the capacitance on the path input
      const auto ahead = [&](float least, float most) -> const Ahead& {
        auto& known = aheads[uint64_t{std::bit_cast<uint32_t>(least)} << 32 | std::bit_cast<uint32_t>(most)];
        if (known) {
          return *known;
        }
        auto made = std::make_unique<Ahead>();
        float size = side_size;
        if (!w.first) {
          made->list.emplace_back();
        } else {
          const auto& leaf = w.leaves[w.from];
          const float from = std::max(0.f, leaf.load - leaf.own + least), to = std::max(0.f, leaf.load - leaf.own + most);
          auto& signal = made->signal;
          signal = {
              .path = {Edges{0, -inf}, Edges{-inf, 0}},
                .slew = {           inf,            inf},
                .launched = {          true,           true}
          };
          const auto add = [&](int id) {
            // A line has its least value at an end.
            const auto a = output_at(arena[id], w.first - 1, from), b = output_at(arena[id], w.first - 1, to);
            Ahead::One one{arena[id].area};
            for (unsigned edge = 0; edge < 2; ++edge) {
              one.arrival[edge] = std::min(a.arrival[edge], b.arrival[edge]) + path_wire;
              signal.slew[edge] = std::min({signal.slew[edge], a.slew[edge], b.slew[edge]});
              signal.launched[edge] &= one.arrival[edge] != -inf;
              signal.slowest = std::max({signal.slowest, a.slew[edge], b.slew[edge]});
            }
            size = std::max(size, size_of(one.arrival) + std::abs(path_wire));
            return one;
          };
          for (const auto id : front[w.first - 1]) {
            made->list.push_back(add(id));
          }
          made->chain = add(present[w.first - 1]);
        }
        made->noise = noise_of(size);
        known = std::move(made);
        return *known;
      };
      const auto open_at = [&](const std::vector<Step>& form, const Gates& gates, float matters) {
        Open open;
        const auto& list = alone[index];
        const size_t steps = form.size();
        double area = -w.retired;
        for (size_t i = 0; i < steps; ++i) {
          area += cells.gate(gates[i]).area;
        }
        const bool offered = present[stage] >= 0 && (area <= 1e-9 || exchange);  // to the timer by itself
        if (kept.empty() || matters == inf) {
          return open;
        }
        open.alone = offered && list.size() < alone_limit;
        open.matters = matters;
        std::array<float, tmap::kMaxGatePins> least_cap{}, most_cap{};
        std::array<float, max_steps> least_load{}, most_load{};
        for (size_t i = 0; i < steps; ++i) {
          const auto& pins = arcs.pins(gates[i]);
          for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
            const auto ref = form[i].inputs[k];
            (ref >= leaves ? least_load[ref - leaves] : least_cap[ref]) += pins.least[k];
            (ref >= leaves ? most_load[ref - leaves] : most_cap[ref]) += pins.most[k];
          }
        }
        const auto& in_front = w.first ? ahead(least_cap[w.from], most_cap[w.from]) : ahead(0, 0);
        const auto signal = [&](unsigned ref) {
          if (w.first && static_cast<int>(ref) == w.from) {
            return in_front.signal;
          }
          const auto& leaf = w.leaves[ref];
          const auto more = std::min(leaf.slope * (least_cap[ref] - leaf.own), leaf.slope * (most_cap[ref] - leaf.own));
          const auto in = Output{leaf.arrival, leaf.slew}.after(leaf.wire + more);
          return Bound{
              .fixed = in.arrival, .slew = in.slew, .launched = {in.arrival[0] != -inf, in.arrival[1] != -inf},
                      .slowest = std::max(in.slew[0], in.slew[1])
          };
        };
        std::array<Bound, max_steps> inner;
        for (size_t i = 0; i + 1 < steps; ++i) {
          if (!(most_load[i] <= 2 * least_load[i])) {
            return Open{};
          }
          const auto& floors = arcs.floors(gates[i], least_load[i]);
          for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
            const auto ref = form[i].inputs[k];
            if (!join(inner[i], ref >= leaves ? inner[ref - leaves] : signal(ref), floors.curves[k])) {
              return Open{};
            }
          }
          inner[i].slowest = std::max(inner[i].slowest, floors.slowest);
          bounds.slowest[i] = inner[i].slowest;
        }
        Bound root_low, root_high;
        const auto& root_at = root_curves(gates[steps - 1]);
        for (unsigned k = 0; k < form.back().inputs.size(); ++k) {
          const auto ref = form.back().inputs[k];
          const auto in = ref >= leaves ? inner[ref - leaves] : signal(ref);
          if (!join(root_low, in, root_at.low_floors->curves[k]) || !join(root_high, in, root_at.high_floors->curves[k])) {
            return Open{};
          }
        }
        const auto output = [noise = in_front.noise](const Bound& root, const Ahead::One& b) {
          Output out;
          for (unsigned edge = 0; edge < 2; ++edge) {
            const auto& path = root.path[edge];
            out.arrival[edge] = below(std::max({root.fixed[edge], b.arrival[0] + path[0], b.arrival[1] + path[1]}), noise);
            out.slew[edge] = std::max(0.f, below(root.slew[edge], noise));
          }
          return out;
        };
        if (offered && (check || !open.alone)) {
          const auto from = output(root_low, in_front.chain), to = output(root_high, in_front.chain);
          float at = to.late();
          if (high > low) {
            const float t = (w.load - low) / (high - low);
            at = -inf;
            for (unsigned edge = 0; edge < 2 && t >= 0 && t <= 1; ++edge) {
              if (from.arrival[edge] != -inf) {
                at = std::max(at, below(from.arrival[edge] + (to.arrival[edge] - from.arrival[edge]) * t, in_front.noise));
              }
            }
          }
          open.alone = open.alone || !(at > list.back().arrival);
          bounds.alone = at;
        }
        open.ahead = 0;
        open.merges = merges;
        if (check) {
          open.bounds = &bounds;
          bounds.ahead.clear();
        }
        Solution s;
        for (size_t i = 0; i < in_front.list.size(); ++i) {
          s.area = in_front.list[i].area + area;
          s.low = output(root_low, in_front.list[i]);
          s.high = output(root_high, in_front.list[i]);
          if (check) {
            bounds.ahead.push_back({s.low, s.high});
          }
          const double margin = merge_area * std::max(1.0, std::abs(s.area));
          const auto wins = [&](const Solution& other) { return beats(other, s, merge_time, margin); };
          if (s.high.late() < matters || !(last_winner < kept.size() && wins(kept[last_winner]))) {
            const auto winner = s.high.late() < matters ? kept.end() : std::ranges::find_if(kept, wins);
            if (winner == kept.end()) {
              open.ahead |= uint32_t{1} << i;
            } else {
              last_winner = static_cast<size_t>(winner - kept.begin());
            }
          }
        }
        return open;
      };
      // The pin order of a form is solved, not enumerated. Its signals arrive at known times but for the one of the
      // path, so each group of pins takes them in the order whose latest output contribution is the earliest: a
      // bottleneck assignment on a matrix of at most six by six. It is solved with the path early, late and as it
      // is now, the cells in front first, and each order found is priced like any other form.
      std::vector<std::pair<uint64_t, const std::vector<Step>*>> seen;  // per form: the orders its strengths have asked for
      // `matters`: an output earlier than this changes what the caller does with `reached`.
      const auto price = [&](const std::vector<Step>& form, const Gates& gates, float matters) {
        const size_t steps = form.size();
        // A path with time to spare looks for area alone.
        if (spare > 0
            && std::transform_reduce(gates.begin(), gates.begin() + steps, 0.0, std::plus{}, [&](auto id) { return cells.gate(id).area; }) > w.retired - 1e-9) {
          return;
        }
        const auto open = open_at(form, gates, matters);
        if (!open.any()) {
          ++result.passed;
          if (!check) {
            return;
          }
        }
        std::array<const Pin_groups*, max_steps> groups{};
        bool choice = false;
        for (size_t i = 0; i < steps; ++i) {
          groups[i] = &arcs.pins(gates[i]).groups;
          for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
            choice |= (*groups[i])[k] != k;
          }
        }
        if (!choice) {
          evaluate(form, gates, false, open);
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
        const auto& in_front = sources(w.first ? cap[w.from] : 0.f);
        // What the output of a step is behind one input alone, per step, input of the form and pin. Behind a signal that the path
        // does not reach it is the same for every front, and so is the order of a step that reads no other.
        static thread_local std::array<std::array<std::array<Output, tmap::kMaxGatePins>, tmap::kMaxGatePins>, max_steps> alone_behind;
        std::array<std::array<uint16_t, tmap::kMaxGatePins>, max_steps> solved{};
        std::array<uint16_t, max_steps> from_path{};  // of a step, the inputs that the path reaches
        std::array<const Path_arcs::Curves*, max_steps> curves;
        std::array<Output, max_steps> out;
        std::array<std::array<uint8_t, tmap::kMaxGatePins>, max_steps> order;  // per pin, the input of the form it reads
        for (size_t i = 0; i < steps; ++i) {
          curves[i] = i + 1 == steps ? root_curves(gates[i]).high : &arcs(gates[i], inner_load[i]);
          for (unsigned k = 0; k < form[i].inputs.size(); ++k) {
            const auto ref = form[i].inputs[k];
            const bool reached_by_path = ref >= leaves ? from_path[ref - leaves] != 0 : w.first && static_cast<int>(ref) == w.from;
            from_path[i] |= static_cast<uint16_t>(unsigned{reached_by_path} << k);
          }
        }
        std::array<uint64_t, 3> codes{};
        for (unsigned f = 0; f < in_front.count; ++f) {
          for (size_t i = 0; i < steps; ++i) {
            const auto& gate = cells.gate(gates[i]);
            // Input `j` of the form on pin `pin`: what the output is after it.
            const auto through = [&](unsigned j, unsigned pin) -> const Output& {
              auto& output = alone_behind[i][j][pin];
              if (solved[i][j] >> pin & 1) {
                return output;
              }
              solved[i][j] |= static_cast<uint16_t>(1u << pin);
              const auto ref = form[i].inputs[j];
              Output in;
              if (ref >= leaves) {
                in = out[ref - leaves];
              } else if (from_path[i] >> j & 1) {
                in = in_front.met[f].out.after(path_wire);
              } else {
                const auto& leaf = w.leaves[ref];
                in = Output{leaf.arrival, leaf.slew}.after(leaf.wire + leaf.slope * (cap[ref] - gate.cap[j] + gate.cap[pin] - leaf.own));
              }
              output = {};
              join(output, in, (*curves[i])[pin]);
              return output;
            };
            // A check solves all of them again. Its selection has to be the same.
            const bool again = f && (from_path[i] || check);
            for (unsigned j = 0; again && j < gate.pins; ++j) {
              solved[i][j] = check || from_path[i] >> j & 1 ? uint16_t{0} : solved[i][j];
            }
            if (!f || again) {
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
                    std::array<float, tmap::kMaxGatePins> sorted;  // latest first
                    for (unsigned d = 0; d < n; ++d) {
                      unsigned to = d;
                      for (; to && sorted[to - 1] < held[d]; --to) {
                        sorted[to] = sorted[to - 1];
                      }
                      sorted[to] = held[d];
                    }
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
              out[i] = {};
              for (unsigned k = 0; i + 1 < steps && k < gate.pins; ++k) {
                const auto& at = through(order[i][k], k);
                join(out[i], at);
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
          evaluate(*at->second, gates, false, open);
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
          price(form, gates, inf);
          for (float now = reached; std::isfinite(now);) {
            size_t up = form.size();
            const float better = now - 1e-3f;
            float best = now, rate = 0;
            for (size_t i = 0; i < form.size(); ++i) {
              if (at[i] + 1 == sizes[i].size()) {
                continue;
              }
              auto larger = gates;
              larger[i] = sizes[i][at[i] + 1];
              reached = inf;
              price(form, larger, better);
              const float gain = (now - reached) / static_cast<float>(std::max(1e-6, cells.gate(larger[i]).area - cells.gate(gates[i]).area));
              if (reached < better && gain > rate) {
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
          price(form, gates, -inf);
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
