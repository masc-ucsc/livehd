// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "power_grid_stacks.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

namespace livehd::placement {
namespace ph = physical;
namespace {
int64_t low_edge(const Pg_cuts& a, int axis) { return a.centre[axis] - ((a.count[axis] - 1) * a.pitch[axis] + a.size[axis]) / 2; }
int64_t high_edge(const Pg_cuts& a, int axis) { return low_edge(a, axis) + (a.count[axis] - 1) * a.pitch[axis] + a.size[axis]; }
// The cuts of an array that reach into a window. The straps along a rail then see the same few cuts of its long array.
std::optional<Pg_cuts> cuts_within(Pg_cuts a, const ph::Rect& window) {
  for (int axis = 0; axis < 2; ++axis) {
    const double lo = axis ? window.yl : window.xl, hi = axis ? window.yh : window.xh;
    const int64_t low = low_edge(a, axis), step = std::max<int64_t>(1, a.pitch[axis]);
    const auto first = std::max<int64_t>(0, std::llround(std::floor((lo - double(low + a.size[axis])) / double(step))) + 1);
    const auto last = std::min<int64_t>(a.count[axis] - 1, std::llround(std::ceil((hi - double(low)) / double(step))) - 1);
    if (first > last) {
      return {};
    }
    a.count[axis] = last - first + 1;
    a.centre[axis] = low + first * step + ((a.count[axis] - 1) * a.pitch[axis] + a.size[axis]) / 2;
  }
  return a;
}
}  // namespace
Pg_cuts pg_cuts(const Pg_via_array& array, std::array<int64_t, 2> centre) {
  return {
      array.layers[1], centre, array.cut_size, array.cut_pitch, {array.columns, array.rows}
  };
}
Pg_cut_rules::Pg_cut_rules(const ph::Technology& tech, int64_t dbu)
    : tech_(tech), dbu_(dbu), grid_(std::max<int64_t>(1, ph::manufacturing_grid_dbu(tech, dbu).value_or(1))) {
  for (const auto& [name, cut] : tech.cut_layers) {
    if (!ph::has_cut_cross_rules(cut)) {
      continue;
    }
    try {
      for (const auto& other : ph::cut_cross_layers(cut, dbu)) {
        const auto layer = tech.cut_layers.find(other);
        if (layer == tech.cut_layers.end()) {
          if (!tech.layers.contains(other)) {  // from cut to metal: listed by the import
            refused_.emplace(name, "inter-layer cut spacing against " + other + ", which is no layer");
          }
          continue;
        }
        if (const auto spacing = ph::cut_cross_spacing(cut, other, layer->second, dbu); spacing.same_net) {
          pairs_.insert({name, other});
          reach_ = std::max(reach_, spacing.reach());
        }
      }
    } catch (const std::invalid_argument& e) {
      refused_.emplace(name, e.what());
    }
  }
}
const ph::Cut_cross_spacing& Pg_cut_rules::rule(const std::string& cut, const std::string& other, Size size, Size other_size) const {
  const auto key = std::tuple(cut, other, size, other_size);
  auto it = rules_.find(key);
  if (it == rules_.end()) {
    it = rules_.emplace(key, ph::cut_cross_spacing(tech_.cut_layers.at(cut), other, tech_.cut_layers.at(other), dbu_, size, other_size)).first;
  }
  return it->second;
}
bool Pg_cut_rules::kept(const Pg_cuts& a, const Pg_cuts& b) const {
  for (const auto& [mine, other] : {
           std::pair{&a, &b},
           std::pair{&b, &a}
  }) {
    if (!pairs_.contains({mine->layer, other->layer})) {
      continue;
    }
    const auto& spacing = rule(mine->layer, other->layer, mine->size, other->size);
    // Where a cut of one array lies from a cut of the other, by axis. Both arrays are regular, so few distances differ.
    std::array<std::vector<int64_t>, 2> offsets;
    for (int axis = 0; axis < 2; ++axis) {
      const int64_t far = spacing.reach(), from = low_edge(*other, axis);
      for (int64_t i = 0; i < mine->count[axis]; ++i) {
        const int64_t at = low_edge(*mine, axis) + i * mine->pitch[axis] - from;
        const int64_t step = std::max<int64_t>(1, other->pitch[axis]);
        // Cuts of `other` start at j * step: those that end past the low side of the reach and start before its high side.
        const int64_t first = std::max<int64_t>(0, (at - far - other->size[axis]) / step);
        const int64_t last = std::min(other->count[axis] - 1, (at + mine->size[axis] + far) / step);
        for (int64_t j = first; j <= last; ++j) {
          offsets[axis].push_back(at - j * step);
        }
      }
      std::ranges::sort(offsets[axis]);
      const auto same = std::ranges::unique(offsets[axis]);
      offsets[axis].erase(same.begin(), same.end());
    }
    for (const int64_t dx : offsets[0]) {
      for (const int64_t dy : offsets[1]) {
        if (spacing.violated({dx, dy, dx + mine->size[0], dy + mine->size[1]}, {0, 0, other->size[0], other->size[1]}, true)) {
          return false;
        }
      }
    }
  }
  return true;
}
int64_t Pg_cut_rules::distance(const Pg_cuts& a, const Pg_cuts& b, int axis) const {
  int64_t most = 0;
  for (const auto& [mine, other] : {
           std::pair{&a, &b},
           std::pair{&b, &a}
  }) {
    if (!pairs_.contains({mine->layer, other->layer})) {
      continue;
    }
    if (const auto& same_net = rule(mine->layer, other->layer, mine->size, other->size).same_net) {
      const int64_t need = std::max(same_net->apart, same_net->beside);
      most = std::max(most, same_net->centres ? need : need + (mine->size[axis] + other->size[axis] + 1) / 2);
    }
  }
  return most;
}
std::vector<Pg_via_array> Pg_cut_rules::stack(std::span<const Pg_via_request> steps, std::span<const Pg_cuts> around) const {
  std::vector<Pg_via_array> most;
  std::vector<Pg_cuts> cuts;
  for (const auto& step : steps) {
    most.push_back(make_pg_via(tech_, dbu_, step));
    cuts.push_back(pg_cuts(most.back()));
    if (const auto why = refused_.find(cuts.back().layer); why != refused_.end()) {
      throw std::invalid_argument("unsupported PG cut layer rule: " + why->second);
    }
  }
  const auto clear
      = [&](const Pg_cuts& a, std::span<const Pg_cuts> others) { return std::ranges::all_of(others, [&](const Pg_cuts& b) { return kept(a, b); }); };
  const auto all_kept = [&](std::span<const Pg_cuts> all) {
    for (size_t i = 0; i < all.size(); ++i) {
      if (!clear(all[i], around) || !clear(all[i], all.first(i))) {
        return false;
      }
    }
    return true;
  };
  if (all_kept(cuts)) {
    return most;
  }
  // Pitches that can help: one for the whole stack, whose cuts then lie over each other; the same with enough space between
  // neighbours; twice the space, where the cuts of one layer lie between those of the next; and multiples of a pitch around it.
  const auto on_grid = [&](int64_t pitch) { return (pitch + 2 * grid_ - 1) / (2 * grid_) * 2 * grid_; };  // the edges stay on it
  std::array<std::set<int64_t>, 2> pitches;
  for (int axis = 0; axis < 2; ++axis) {
    int64_t widest = 0, space = 0;
    for (size_t i = 0; i < cuts.size(); ++i) {
      widest = std::max(widest, cuts[i].pitch[axis]);
      for (const auto& other : around) {
        space = std::max(space, distance(cuts[i], other, axis));
      }
      for (size_t j = 0; j < i; ++j) {
        space = std::max(space, distance(cuts[i], cuts[j], axis));
      }
    }
    pitches[axis] = {0, on_grid(widest), on_grid(std::max(widest, space)), on_grid(2 * space)};
    for (const auto& other : around) {
      if (other.count[axis] > 1 && other.pitch[axis] > 0) {
        pitches[axis].insert((widest + other.pitch[axis] - 1) / other.pitch[axis] * other.pitch[axis]);
      }
    }
  }
  struct Choice {
    Pg_via_array via;
    Pg_cuts cuts;
    double cost = 0;  // resistance estimated by one over the cut area
  };
  std::vector<std::vector<Choice>> choices(steps.size());
  for (size_t k = 0; k < steps.size(); ++k) {
    std::set<Pg_cuts> seen;
    const auto consider = [&](const Pg_via_request& request) -> const Pg_cuts* {
      Pg_via_array via;
      try {
        via = make_pg_via(tech_, dbu_, request);
      } catch (const std::invalid_argument&) {
        return nullptr;  // no such array
      }
      const auto [mine, added] = seen.insert(pg_cuts(via));
      if (added && !refused_.contains(mine->layer) && clear(*mine, around)) {
        choices[k].push_back({std::move(via), *mine, 1. / (double(mine->count[0] * mine->count[1]) * double(mine->size[0] * mine->size[1]))});
      }
      return &*mine;
    };
    for (const int64_t px : pitches[0]) {
      for (const int64_t py : pitches[1]) {
        auto request = steps[k];
        request.least_pitch = {std::max(px, request.least_pitch[0]), std::max(py, request.least_pitch[1])};
        const auto* full = consider(request);
        if (!full) {
          continue;
        }
        const auto count = full->count;
        for (const int64_t nx : std::set{count[0], std::max<int64_t>(1, count[0] - 1), int64_t{1}}) {
          for (const int64_t ny : std::set{count[1], std::max<int64_t>(1, count[1] - 1), int64_t{1}}) {
            request.most_cuts = {nx, ny};
            consider(request);
          }
        }
      }
    }
  }
  struct Stack {
    std::vector<size_t> chosen;
    double cost = 0;
  };
  // Two partial stacks are interchangeable only where every layer still referenced above has the same cuts.
  std::vector<std::set<std::string>> layers_at(steps.size());
  for (size_t i = 0; i < choices.size(); ++i) {
    for (const auto& choice : choices[i]) {
      layers_at[i].insert(choice.cuts.layer);
    }
  }
  std::vector<size_t> last(cuts.size());
  for (size_t i = 0; i < cuts.size(); ++i) {
    for (size_t j = i + 1; j < cuts.size(); ++j) {
      if (std::ranges::any_of(layers_at[i], [&](const auto& a) { return std::ranges::any_of(layers_at[j], [&](const auto& b) { return bound(a, b); }); })) {
        last[i] = j;
      }
    }
  }
  std::vector<Stack> stacks(1);
  for (size_t k = 0; k < steps.size(); ++k) {
    // Group by the earlier layers that will matter beyond k. With adjacent rules there is just one group.
    std::map<std::vector<size_t>, std::vector<const Stack*>> groups;
    for (const auto& stack : stacks) {
      std::vector<size_t> key;
      for (size_t i = 0; i < k; ++i) {
        if (last[i] > k) {
          key.push_back(stack.chosen[i]);
        }
      }
      groups[key].push_back(&stack);
    }
    std::vector<Stack> next;
    for (const auto& [key, below] : groups) {
      for (size_t j = 0; j < choices[k].size(); ++j) {
        const auto& choice = choices[k][j];
        const auto best = std::ranges::find_if(below, [&](const Stack* stack) {
          for (size_t i = 0; i < k; ++i) {
            if (last[i] >= k && !kept(choice.cuts, choices[i][stack->chosen[i]].cuts)) {
              return false;
            }
          }
          return true;
        });
        if (best != below.end()) {
          next.push_back(**best);
          next.back().chosen.push_back(j);
          next.back().cost += choice.cost;
        }
      }
    }
    stacks = std::move(next);
    if (stacks.empty()) {
      break;
    }
    std::ranges::stable_sort(stacks, {}, &Stack::cost);
  }
  if (!stacks.empty()) {
    for (size_t k = 0; k < steps.size(); ++k) {
      most[k] = choices[k][stacks.front().chosen[k]].via;
    }
    return most;
  }
  std::string layers;
  for (const auto& [cut, other] : pairs_) {
    if (std::ranges::find(cuts, cut, &Pg_cuts::layer) != cuts.end()) {
      layers += (layers.empty() ? "" : ", ") + cut + " to " + other;
    }
  }
  throw Pg_via_no_fit("no supply vias from " + steps.front().lower + " to " + steps.back().upper + " keep the cut spacing for one net from " + layers);
}
std::vector<Pg_cuts> Pg_spaced_stacks::near(const std::string& net, const std::vector<Pg_via_array>& vias, const ph::Rect& window) const {
  const auto index = [](double v) { return int64_t(std::floor(v / bucket)); };
  std::set<Pg_cuts> found;
  for (const auto& [key, squares] : placed_) {
    if (key.first != net || std::ranges::none_of(vias, [&](const auto& via) { return rules_.bound(via.layers[1], key.second); })) {
      continue;
    }
    for (int64_t x = index(window.xl); x <= index(window.xh); ++x) {
      for (int64_t y = index(window.yl); y <= index(window.yh); ++y) {
        const auto here = squares.find({x, y});
        if (here == squares.end()) {
          continue;
        }
        for (const auto& cuts : here->second) {
          if (auto part = cuts_within(cuts, window)) {
            found.insert(std::move(*part));
          }
        }
      }
    }
  }
  return {found.begin(), found.end()};
}
const Pg_spaced_stacks::Choice& Pg_spaced_stacks::choose(const Requests& requests, std::array<int64_t, 2> room, const std::vector<Pg_cuts>& around) {
  const auto middle = requests({});
  Key key{{}, around.empty() ? std::array<int64_t, 2>{} : room, around};
  for (const auto& r : middle) {
    std::get<0>(key).push_back({
        r.lower, r.upper, r.lower_size, r.upper_size, {r.lower_internal, r.upper_internal, r.lower_fixed, r.upper_fixed},
            r.least_pitch, r.most_cuts
    });
  }
  const auto [it, added] = choices_.try_emplace(std::move(key));
  auto& out = it->second;
  if (!added) {
    return out;
  }
  try {
    out.vias = rules_.stack(middle, around);
    return out;
  } catch (const Pg_via_no_fit& e) {
    out.error = e.what();
  }
  if (around.empty()) {
    return out;
  }
  // Other centres: over a cut placed before, half a pitch from one, and past the first and the last one.
  const auto& alone = choose(requests, room, {}).vias;
  std::array<std::set<int64_t>, 2> places{std::set<int64_t>{0}, std::set<int64_t>{0}};
  for (int axis = 0; axis < 2; ++axis) {
    const auto place = [&](int64_t at) {
      if (at % rules_.grid() == 0 && 2 * std::abs(at) < room[axis]) {
        places[axis].insert(at);
      }
    };
    for (const auto& other : around) {
      const int64_t first = low_edge(other, axis) + other.size[axis] / 2, last = first + (other.count[axis] - 1) * other.pitch[axis];
      const int64_t nearest
          = other.count[axis] > 1
                ? first + std::clamp<int64_t>(std::llround(double(-first) / double(other.pitch[axis])), 0, other.count[axis] - 1) * other.pitch[axis]
                : first;
      place(nearest);
      for (const auto& via : alone) {
        const auto mine = pg_cuts(via);
        const int64_t apart = rules_.distance(mine, other, axis);
        if (apart == 0) {
          continue;
        }
        const int64_t past = (apart + rules_.grid() - 1) / rules_.grid() * rules_.grid();
        for (const int64_t half : {mine.pitch[axis] / 2, other.pitch[axis] / 2}) {
          place(nearest - half);
          place(nearest + half);
        }
        place(first - past);
        place(last + past);
      }
    }
  }
  std::vector<std::array<int64_t, 2>> shifts;
  for (const int64_t dx : places[0]) {
    for (const int64_t dy : places[1]) {
      shifts.push_back({dx, dy});
    }
  }
  std::ranges::stable_sort(shifts, {}, [](const auto& shift) { return std::abs(shift[0]) + std::abs(shift[1]); });
  for (const auto& shift : shifts) {
    const auto moved = requests(shift);
    if (std::ranges::any_of(moved, [](const auto& r) { return std::min({r.lower_size[0], r.lower_size[1], r.upper_size[0], r.upper_size[1]}) <= 0; })) {
      continue;
    }
    auto others = around;
    for (auto& cuts : others) {
      cuts.centre[0] -= shift[0];
      cuts.centre[1] -= shift[1];
    }
    try {
      out.vias = rules_.stack(moved, others);
      out.shift = shift;
      out.error.clear();
      return out;
    } catch (const Pg_via_no_fit&) {
    }
  }
  return out;
}
const std::vector<Pg_via_array>& Pg_spaced_stacks::place(const std::string& net, const ph::Rect& crossing, std::array<int64_t, 2>& centre,
                                                         const Requests& requests) {
  const std::array<int64_t, 2> room{std::llround(crossing.xh - crossing.xl), std::llround(crossing.yh - crossing.yl)};
  const auto* choice = &choose(requests, room, {});
  if (choice->error.empty()) {
    // What lies near the cuts of this stack. They stay inside the crossing, but for those on a landing larger than it.
    std::array<double, 2> beyond{};
    for (int axis = 0; axis < 2; ++axis) {
      int64_t extent = 0;
      for (const auto& step : requests({})) {
        extent = std::max(extent, std::min(step.lower_size[axis], step.upper_size[axis]));
      }
      beyond[axis] = double(rules_.reach() + (extent > room[axis] ? extent / 2 + 1 : 0));
    }
    auto around = near(net, choice->vias, {crossing.xl - beyond[0], crossing.yl - beyond[1], crossing.xh + beyond[0], crossing.yh + beyond[1]});
    if (!around.empty()) {
      for (auto& cuts : around) {
        cuts.centre = {cuts.centre[0] - centre[0], cuts.centre[1] - centre[1]};
      }
      choice = &choose(requests, room, around);
    }
  }
  if (!choice->error.empty()) {
    throw Pg_via_no_fit(choice->error);
  }
  centre = {centre[0] + choice->shift[0], centre[1] + choice->shift[1]};
  for (const auto& via : choice->vias) {
    const auto cuts = pg_cuts(via, centre);
    auto& squares = placed_[{net, cuts.layer}];
    const auto index = [](int64_t v) { return int64_t(std::floor(double(v) / bucket)); };
    for (int64_t x = index(low_edge(cuts, 0)); x <= index(high_edge(cuts, 0)); ++x) {
      for (int64_t y = index(low_edge(cuts, 1)); y <= index(high_edge(cuts, 1)); ++y) {
        squares[{x, y}].push_back(cuts);
      }
    }
  }
  return choice->vias;
}
}  // namespace livehd::placement
