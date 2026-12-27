// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chain_order.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <ranges>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "technology_rc.hpp"

namespace livehd::placement {
namespace {
constexpr size_t none = std::numeric_limits<size_t>::max();
using Spot = std::pair<double, double>;
double way(const Spot& a, const Spot& b) { return std::abs(a.first - b.first) + std::abs(a.second - b.second); }
struct Stage {
  size_t in = none, out = none;  // its nets
};

// The places in the order of a way that always goes on to the nearest one left.
std::vector<size_t> nearest_first(Spot here, const std::vector<Spot>& places) {
  std::vector<size_t> left(places.size()), order;
  std::iota(left.begin(), left.end(), size_t{0});
  while (!left.empty()) {
    const auto next = std::ranges::min_element(left, {}, [&](size_t i) { return way(here, places[i]); });
    here = places[*next];
    order.push_back(*next);
    left.erase(next);
  }
  return order;
}
}  // namespace

void order_chains(const physical::Floorplan& frame, const physical::Technology& tech, std::vector<Cell_move>& moves) {
  if (moves.empty()) {
    return;
  }
  using Corner = std::pair<int64_t, int64_t>;
  std::vector<Corner> corners;
  corners.reserve(frame.components.size());
  for (const auto& c : frame.components) {
    corners.emplace_back(int64_t(c.place.x), int64_t(c.place.y));
  }
  std::vector<size_t> entry(frame.components.size(), none);  // of a component in `moves`
  for (size_t i = 0; i < moves.size(); ++i) {
    corners.at(moves[i].component) = {moves[i].x, moves[i].y};
    entry[moves[i].component] = i;
  }
  std::map<Name, bool> masters;  // with one input and one output
  const auto passes_on = [&](const physical::Component& c) {
    const auto [it, fresh] = masters.try_emplace(c.macro, false);
    if (fresh) {
      const auto& macro = tech.macros.at(c.macro);
      size_t inputs = 0, outputs = 0;
      for (const auto& [name, pin] : macro.pins) {
        if (pin.use != "POWER" && pin.use != "GROUND") {
          ++(pin.direction == "OUTPUT" ? outputs : inputs);
        }
      }
      it->second = macro.klass.starts_with("CORE") && inputs == 1 && outputs == 1;
    }
    return it->second && c.place.status != physical::Status::FIXED && c.place.status != physical::Status::LOCKED;
  };
  std::unordered_map<std::string_view, size_t> index;
  std::vector<Stage> stages(frame.components.size());
  std::vector<bool> is_stage(frame.components.size());
  for (size_t i = 0; i < frame.components.size(); ++i) {
    index.emplace(frame.components[i].name.view(), i);
    is_stage[i] = passes_on(frame.components[i]);
  }
  const auto drives = [&](const physical::Connection& pin) {
    const auto& pins = tech.macros.at(frame.components[index.at(pin.instance)].macro).pins;
    const auto it = pins.find(pin.pin);
    return it != pins.end() && it->second.direction == "OUTPUT";
  };
  for (size_t n = 0; n < frame.nets.size(); ++n) {
    const auto& net = frame.nets[n];
    for (const auto& pin : net.connections) {
      const auto it = index.find(pin.instance.view());
      if (it != index.end() && is_stage[it->second]) {
        (drives(pin) ? stages[it->second].out : stages[it->second].in) = n;
        if (!net.wires.empty()) {  // these wires end at its pin
          is_stage[it->second] = false;
        }
      }
    }
  }
  // The next stage of the same master, when no other pin reads the net between them.
  const auto next = [&](size_t c) {
    if (!is_stage[c] || stages[c].out == none || stages[c].in == none) {
      return none;
    }
    const auto& pins = frame.nets[stages[c].out].connections;
    if (pins.size() != 2) {
      return none;
    }
    const auto it = index.find((pins[0].instance == frame.components[c].name ? pins[1] : pins[0]).instance.view());
    const size_t reader = it == index.end() ? none : it->second;
    return reader != none && reader != c && is_stage[reader] && stages[reader].in == stages[c].out && stages[reader].out != none
                   && frame.components[reader].macro == frame.components[c].macro
               ? reader
               : none;
  };
  std::vector<bool> follows(frame.components.size());
  for (size_t c = 0; c < frame.components.size(); ++c) {
    if (const auto reader = next(c); reader != none) {
      follows[reader] = true;
    }
  }
  std::map<std::string_view, Spot> ports;
  for (const auto& port : frame.terminals) {
    ports.emplace(port.name, Spot{double(port.x), double(port.y)});
  }
  // The middle of the pins at the other end of a net.
  const auto end = [&](size_t net, size_t stage, const Spot& otherwise) {
    Spot sum{0, 0};
    size_t count = 0;
    for (const auto& pin : frame.nets[net].connections) {
      Spot at;
      if (const auto it = index.find(pin.instance.view()); it != index.end()) {
        if (it->second == stage) {
          continue;
        }
        const auto& c = frame.components[it->second];
        const auto [x, y] = placement_pin_offset(tech.macros.at(c.macro), pin.pin, c.place.orientation, frame.dbu);
        at = {double(corners[it->second].first) + x, double(corners[it->second].second) + y};
      } else if (const auto port = ports.find(pin.pin.view()); port != ports.end()) {
        at = port->second;
      } else {
        continue;
      }
      sum = {sum.first + at.first, sum.second + at.second};
      ++count;
    }
    return count ? Spot{sum.first / double(count), sum.second / double(count)} : otherwise;
  };
  for (size_t first = 0; first < frame.components.size(); ++first) {
    if (follows[first] || next(first) == none) {
      continue;
    }
    std::vector<size_t> chain;
    for (size_t c = first; c != none; c = next(c)) {
      chain.push_back(c);
    }
    if (std::ranges::all_of(chain, [&](size_t c) { return entry[c] == none; })) {
      continue;
    }
    std::vector<Spot> spots;
    std::vector<Corner> places;
    for (const auto c : chain) {
      const auto& place = frame.components[c].place;
      places.push_back(corners[c]);
      spots.emplace_back(double(corners[c].first) + double(place.width) / 2, double(corners[c].second) + double(place.height) / 2);
    }
    const auto from = end(stages[chain.front()].in, chain.front(), spots.front()), to = end(stages[chain.back()].out, chain.back(), spots.back());
    const auto length = [&](const std::vector<size_t>& order) {
      double sum = way(from, spots[order.front()]) + way(spots[order.back()], to);
      for (size_t i = 1; i < order.size(); ++i) {
        sum += way(spots[order[i - 1]], spots[order[i]]);
      }
      return sum;
    };
    std::vector<size_t> best(chain.size());
    std::iota(best.begin(), best.end(), size_t{0});
    auto back = nearest_first(to, spots);
    std::ranges::reverse(back);
    for (auto& order : {nearest_first(from, spots), back}) {
      if (length(order) < length(best) * (1 - 1e-9)) {
        best = order;
      }
    }
    for (size_t i = 0; i < chain.size(); ++i) {
      const auto& [x, y] = places[best[i]];
      if (corners[chain[i]] == places[best[i]]) {
        continue;
      }
      corners[chain[i]] = places[best[i]];
      if (auto& at = entry[chain[i]]; at != none) {
        moves[at] = {chain[i], x, y};
      } else {
        at = moves.size();
        moves.push_back({chain[i], x, y});
      }
    }
  }
  std::erase_if(moves, [&](const Cell_move& move) {
    const auto& place = frame.components[move.component].place;
    return move.x == int64_t(place.x) && move.y == int64_t(place.y);
  });
}
}  // namespace livehd::placement
