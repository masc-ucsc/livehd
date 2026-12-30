// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "path_places.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace livehd::placement {
namespace {
double distance(Spot a, Spot b) { return std::abs(a.first - b.first) + std::abs(a.second - b.second); }
// Half the perimeter of the box around the pins off the path and two points on it.
double span(const std::optional<physical::Rect>& rest, Spot a, Spot b) {
  double xl = std::min(a.first, b.first), xh = std::max(a.first, b.first), yl = std::min(a.second, b.second), yh = std::max(a.second, b.second);
  if (rest) {
    xl = std::min(xl, rest->xl);
    xh = std::max(xh, rest->xh);
    yl = std::min(yl, rest->yl);
    yh = std::max(yh, rest->yh);
  }
  return xh - xl + yh - yl;
}
class Model {
public:
  explicit Model(const Slow_path& path) : path_(path) {}

  // How late the signals get at the output of a gate in this place, the ones of its other inputs included, and what that costs.
  struct Stand {
    double late = -std::numeric_limits<double>::infinity(), cost = 0;
  };
  Stand stand(const Path_gate& gate, Spot at) const {
    Stand result;
    for (const auto& side : gate.sides) {
      const double longer = side.wire.tree * (span(side.wire.rest, at, side.driver) - span(side.wire.rest, gate.at, side.driver));
      const double slower = side.wire.drive * path_.capacitance * longer;
      const double late = slower + elmore(distance(side.driver, at), side.wire.load) - elmore(distance(side.driver, gate.at), side.wire.load);
      result.late = std::max(result.late, late - side.spare);
      for (const auto& reader : side.wire.readers) {
        result.cost += loss(reader, slower);
      }
      result.cost += price * longer;
    }
    return result;
  }
  // The best way through one place for each gate out of `spots`: which one, and what it gains.
  std::pair<std::vector<size_t>, double> best(const std::vector<std::vector<Spot>>& spots) const {
    struct State {
      double late = 0, cost = 0;
      size_t from = 0;
    };
    const auto& gates = path_.gates;
    std::vector<std::vector<State>> states(gates.size());
    states[0].resize(spots[0].size());
    std::vector<double> later;  // each reader off the path, by the distance alone
    for (size_t i = 1; i < gates.size(); ++i) {
      const auto& wire = path_.wires[i - 1];
      const double length = span(wire.rest, gates[i - 1].at, gates[i].at), delay = elmore(distance(gates[i - 1].at, gates[i].at), wire.load);
      std::vector<Stand> stands;
      for (const auto& at : spots[i]) {
        stands.push_back(stand(gates[i], at));
      }
      states[i].assign(spots[i].size(), {std::numeric_limits<double>::infinity(), 0, 0});
      for (size_t q = 0; q < spots[i - 1].size(); ++q) {
        const auto from = spots[i - 1][q];
        const auto& before = states[i - 1][q];
        later.clear();
        for (const auto& reader : wire.readers) {
          later.push_back(elmore(distance(from, reader.at), reader.load) - elmore(distance(gates[i - 1].at, reader.at), reader.load));
        }
        for (size_t p = 0; p < spots[i].size(); ++p) {
          const auto to = spots[i][p];
          const double longer = wire.tree * (span(wire.rest, from, to) - length);
          const double slower = before.late + wire.drive * path_.capacitance * longer;
          double cost = before.cost + stands[p].cost + price * longer;
          for (size_t r = 0; r < later.size(); ++r) {
            cost += loss(wire.readers[r], slower + later[r]);
          }
          const double late = std::max(stands[p].late, slower + elmore(distance(from, to), wire.load) - delay);
          if (late + cost < states[i][p].late + states[i][p].cost) {
            states[i][p] = {late, cost, q};
          }
        }
      }
    }
    std::vector<size_t> chosen(gates.size());
    const auto total = [](const State& s) { return s.late + s.cost; };
    const auto end = std::ranges::min_element(states.back(), {}, total);
    chosen.back() = size_t(end - states.back().begin());
    for (size_t i = gates.size() - 1; i != 0; --i) {
      chosen[i - 1] = states[i][chosen[i]].from;
    }
    return {chosen, -total(*end)};
  }

private:
  // A little for each um of wire, so that no gate goes far for nothing.
  static constexpr double price = 1e-4;
  double elmore(double length, double load) const { return path_.resistance * length * (path_.capacitance * length / 2 + load); }
  double loss(const Path_wire::Reader& reader, double late) const { return std::max(0., std::min(reader.slack, path_.goal) - reader.slack + late); }

  const Slow_path& path_;
};
}  // namespace

Path_places straighten(const Slow_path& path, const std::function<std::optional<Spot>(size_t gate, Spot)>& open, double step) {
  Path_places result;
  for (const auto& gate : path.gates) {
    result.at.push_back(gate.at);
  }
  if (path.gates.size() < 3 || step <= 0) {
    return result;
  }
  const Model model(path);
  double xl = path.gates[0].at.first, xh = xl, yl = path.gates[0].at.second, yh = yl;
  for (const auto& gate : path.gates) {
    xl = std::min(xl, gate.at.first);
    xh = std::max(xh, gate.at.first);
    yl = std::min(yl, gate.at.second);
    yh = std::max(yh, gate.at.second);
  }
  constexpr double tolerance = 1e-3;
  // First one grid over the whole path for all its gates, then finer ones around the best place of each.
  constexpr int cells = 8;
  double pitch = std::max({(xh - xl) / cells, (yh - yl) / cells, step});
  std::vector<std::vector<Spot>> spots(path.gates.size());
  const auto add = [&](size_t gate, Spot at) {
    if (const auto place = open(gate, at); place && std::ranges::find(spots[gate], *place) == spots[gate].end()) {
      spots[gate].push_back(*place);
    }
  };
  for (bool first = true;; first = false) {
    for (size_t i = 0; i < path.gates.size(); ++i) {
      const auto& gate = path.gates[i];
      spots[i].assign(1, gate.at);
      if (!gate.moves) {
        continue;
      }
      if (first) {
        for (int c = 0; c * pitch <= xh - xl + pitch / 2; ++c) {
          for (int r = 0; r * pitch <= yh - yl + pitch / 2; ++r) {
            add(i, {xl + c * pitch, yl + r * pitch});
          }
        }
        continue;
      }
      if (result.at[i] != gate.at) {
        spots[i].push_back(result.at[i]);
      }
      for (int c = -2; c <= 2; ++c) {
        for (int r = -2; r <= 2; ++r) {
          add(i, {std::clamp(result.at[i].first + c * pitch, xl, xh), std::clamp(result.at[i].second + r * pitch, yl, yh)});
        }
      }
    }
    const auto [chosen, gain] = model.best(spots);
    if (gain > result.gain) {
      result.gain = gain;
      for (size_t i = 0; i < chosen.size(); ++i) {
        result.at[i] = spots[i][chosen[i]];
      }
    }
    if (pitch <= step) {
      break;
    }
    pitch = std::max(pitch / 2, step);
  }
  // Where another input sets the time of a gate, what the gates before it gained is worth nothing. They go back.
  for (size_t i = 0; i < path.gates.size(); ++i) {
    spots[i].assign(1, result.at[i]);
  }
  for (size_t i = 0; i < path.gates.size(); ++i) {
    if (result.at[i] == path.gates[i].at) {
      continue;
    }
    spots[i].front() = path.gates[i].at;
    if (const double gain = model.best(spots).second; gain >= result.gain * (1 - tolerance)) {
      result.at[i] = path.gates[i].at;
      result.gain = std::max(result.gain, gain);
    } else {
      spots[i].front() = result.at[i];
    }
  }
  return result;
}
}  // namespace livehd::placement
