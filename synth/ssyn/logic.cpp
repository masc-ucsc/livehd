// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <numeric>

#include "window.hpp"
namespace livehd::ssyn {
Library::Library(const tmap::Match_library& lib) : cells(lib) {
  std::map<std::vector<Truth>, Pins> classes;
  auto add = [&](Master m) {
    const unsigned n = m.inputs.size();
    for (unsigned i = 0; i < n; ++i) {
      for (unsigned j = i + 1; j < n; ++j) {
        const unsigned mask = (1u << i) | (1u << j);
        bool symmetric = true;
        for (const auto& t : m.table) {
          for (unsigned k = 0; k < t.size(); ++k) {
            if ((k & mask) == (1u << i) && t[k] != t[k ^ mask]) {
              symmetric = false;
            }
          }
        }
        if (symmetric) {
          m.swaps.emplace_back(i, j);
        }
      }
    }
    width = std::max(width, n);
    index.emplace(m.name, types.size());
    classes[m.table].push_back(types.size());
    types.push_back(std::move(m));
  };
  for (unsigned id = 0; id < lib.size(); ++id) {
    const auto& cell = lib.cells().type(id);
    if (cell.inputs.empty() || cell.inputs.size() > tmap::kMaxGatePins) {
      continue;
    }
    Truth t;
    for (unsigned k = 0; k < (1u << cell.inputs.size()); ++k) {
      t.push_back(cell.evaluate(k));
    }
    add({cell.name, cell.inputs, {cell.output}, {t}, lib.gate(id).area, id, {}, {}});
  }
  for (const auto& pair : lib.pairs()) {
    if (pair.inputs.empty() || pair.inputs.size() > 6) {
      continue;
    }
    Master m{pair.name, pair.inputs, {}, {}, pair.area, none, {}, {}};
    for (const auto& lane : pair.lanes) {
      m.outputs.push_back(lane.output);
      auto& t = m.table.emplace_back();
      for (unsigned k = 0; k < (1u << pair.inputs.size()); ++k) {
        t.push_back((lane.truth >> k) & 1);
      }
    }
    add(std::move(m));
  }
  for (auto& [fn, ids] : classes) {
    std::ranges::sort(ids, [&](auto a, auto b) { return std::tie(types[a].area, a) < std::tie(types[b].area, b); });
    choices.push_back(ids.front());
    for (auto id : ids) {
      types[id].strengths = ids;
    }
  }
}
std::vector<Truth> simulate(const Library& lib, const Window& w, const Plan& plan, std::span<const uint32_t> rows) {
  std::vector<Truth> out(plan.outputs.size());
  std::vector<unsigned> values(w.net(plan.steps.size()));
  for (auto row : rows) {
    for (unsigned i = 0; i < w.count(); ++i) {
      values[i] = (row >> i) & 1u;
    }
    values[w.count() + 1] = 1;
    for (unsigned i = 0; i < plan.steps.size(); ++i) {
      const auto& step = plan.steps[i];
      const auto& cell = lib.types.at(step.type);
      unsigned k = 0;
      for (unsigned j = 0; j < step.pins.size(); ++j) {
        k |= values.at(step.pins[j]) << j;
      }
      for (unsigned l = 0; l < cell.table.size(); ++l) {
        values[w.net(i, l)] = cell.table[l].at(k);
      }
    }
    for (unsigned i = 0; i < out.size(); ++i) {
      out[i].push_back(values.at(plan.outputs[i]));
    }
  }
  return out;
}
std::vector<Truth> exhaustive(const Library& lib, const Window& w, const Plan& p) {
  if (w.count() > simulation_limit) {
    return {};
  }
  Pins rows(1u << w.count());
  std::iota(rows.begin(), rows.end(), 0);
  return simulate(lib, w, p, rows);
}
}  // namespace livehd::ssyn
