// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "encode.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

extern "C" {
void* lhd_sat_create(int);
void lhd_sat_destroy(void*);
void lhd_sat_variables(void*, unsigned);
void lhd_sat_clause(void*, const int*, unsigned);
int lhd_sat_solve(void*, const int*, unsigned, unsigned, unsigned);
int lhd_sat_value(void*, unsigned);
int lhd_sat_failed(void*, int);
}
namespace livehd::ssyn {
Cnf::Cnf() : solver(lhd_sat_create(0)), one(var()) { add({one}); }
Cnf::~Cnf() { lhd_sat_destroy(solver); }
void Cnf::add(const Clause& c) { lhd_sat_clause(solver, c.data(), c.size()); }
bool Cnf::value(int id) const { return lhd_sat_value(solver, id) > 0; }
bool Cnf::failed(int lit) const { return lhd_sat_failed(solver, lit) != 0; }
int Cnf::run(const Clause& assumptions, unsigned credits) {
  if (!credits) {
    return 0;
  }
  lhd_sat_variables(solver, variables);
  return lhd_sat_solve(solver, assumptions.data(), assumptions.size(), credits, 30000);
}
// Sequential counter. Prefixes only need the forward implication for an upper bound.
void Cnf::limit(const Clause& lits, unsigned cap, int guard) {
  if (lits.size() <= cap) {
    return;
  }
  Clause prev{one};
  for (auto v : lits) {
    Clause next{one};
    for (unsigned k = 0; k < prev.size(); ++k) {
      if (k == cap) {
        add({-guard, -v, -prev[k]});
        break;
      }
      next.push_back(var());
      add({-v, -prev[k], next.back()});
      if (k + 1 < prev.size()) {
        add({-prev[k + 1], next.back()});
      }
    }
    prev = std::move(next);
  }
}
Clause Cnf::choice(unsigned n, int enable) {
  Clause vars;
  for (unsigned i = 0; i < n; ++i) {
    vars.push_back(var());
    add({-vars.back(), enable});
  }
  limit(vars, 1, one);
  vars.push_back(-enable);
  add(vars);
  vars.pop_back();
  return vars;
}
// Reduce equal cofactors before emitting truth clauses. A constant subtree needs
// one implication regardless of the number of remaining pins.
void Cnf::cell(const Master& cell, const Clause& pins, const Clause& outputs, int guard) {
  for (unsigned l = 0; l < cell.table.size(); ++l) {
    const auto& t = cell.table[l];
    Clause path{-guard};
    auto visit = [&](auto& self, unsigned offset, unsigned size) -> void {
      if (std::all_of(t.begin() + offset, t.begin() + offset + size, [&](char v) { return v == t[offset]; })) {
        path.push_back(t[offset] ? outputs[l] : -outputs[l]);
        add(path);
        path.pop_back();
        return;
      }
      unsigned half = size / 2;
      if (t.compare(offset, half, t, offset + half, half) == 0) {
        self(self, offset, half);
        return;
      }
      int pin = pins[std::countr_zero(half)];
      path.push_back(pin);
      self(self, offset, half);
      path.back() = -pin;
      self(self, offset + half, half);
      path.pop_back();
    };
    visit(visit, 0, t.size());
  }
}
Encoder::Encoder(const Window& win, const Library& library, const Options& opt) : w(win), lib(library) {
  const unsigned count = opt.slots;
  const unsigned repaired = std::max(w.depth, w.repair_depth);
  unsigned cap = std::max(2u, w.depth + 1);
  if (opt.search == "depth") {
    cap = repaired;
  } else if (opt.search == "depth_drive") {
    // A single output driver may already be included in the repair budget.
    cap = std::max(cap, repaired);
  }
  const unsigned depth = std::min(count, cap);
  const int area_guard = sat.var(), depth_guard = sat.var(), fanout_guard = sat.var();
  bounds = {area_guard, depth_guard, fanout_guard};
  constexpr unsigned units = 128;
  const double max_area = w.area * 1.5;
  Clause total{sat.one};
  std::vector<Clause> loads(w.net(count));
  for (unsigned i = 0; i < count; ++i) {
    Slot slot{};
    slot.active = sat.var();
    if (i) {
      sat.add({-slot.active, slots.back().active});
    }
    slot.cells = sat.choice(lib.choices.size(), slot.active);
    if (opt.virtual_buffers) {
      for (unsigned j = 0; j < lib.choices.size(); ++j) {
        if (lib.types[lib.choices[j]].is_buffer()) {
          sat.add({-slot.cells[j]});
        }
      }
    }
    slot.levels.push_back(slot.active);
    for (unsigned k = 1; k < depth; ++k) {
      slot.levels.push_back(sat.var());
    }
    slot.levels.push_back(-depth_guard);
    if (opt.search == "depth_drive" && depth == w.depth + 1) {
      // Only a unary driver can occupy the additional output level.
      Clause drivers{-slot.levels[w.depth]};
      for (unsigned j = 0; j < lib.choices.size(); ++j) {
        const auto& t = lib.types[lib.choices[j]];
        if (t.inputs.size() == 1 && t.table.size() == 1 && t.table[0][0] != t.table[0][1]) {
          drivers.push_back(slot.cells[j]);
        }
      }
      sat.add(drivers);
    }
    std::map<unsigned, Clause> costs;

    for (unsigned j = 0; j < lib.choices.size(); ++j) {
      const auto& t = lib.types[lib.choices[j]];
      unsigned cost = max_area > 0 ? static_cast<unsigned>(std::min(double(units + 1), std::floor(units * t.area / max_area))) : 0;
      costs[cost].push_back(slot.cells[j]);
    }
    Clause next{sat.one};
    for (unsigned k = 0; k < units; ++k) {
      next.push_back(sat.var());
    }
    for (const auto& [cost, choices] : costs) {
      int paid = sat.var();
      for (int c : choices) {
        sat.add({-c, paid});
      }
      for (unsigned k = 0; k < total.size(); ++k) {
        sat.add({-paid, -total[k], k + cost > units ? -area_guard : next[k + cost]});
      }
    }
    total = std::move(next);
    for (unsigned k = 0; k < lib.width; ++k) {
      int enabled = sat.var();
      for (unsigned j = 0; j < lib.choices.size(); ++j) {
        sat.add({-slot.cells[j], k < lib.types[lib.choices[j]].inputs.size() ? enabled : -enabled});
      }
      sat.add({-enabled, slot.active});
      auto& pin = slot.wires.emplace_back(sat.choice(w.net(i), enabled));
      for (unsigned src = 0; src < pin.size(); ++src) {
        loads[src].push_back(pin[src]);
        if (src < w.net(0)) {
          continue;
        }
        const auto& pred = slots[(src - w.net(0)) / 2];
        for (unsigned d = 0; d < depth; ++d) {
          sat.add({-pin[src], -pred.levels[d], slot.levels[d + 1]});
        }
      }
    }
    // Explicit symmetry predicates are derived from both lanes of a function.
    std::map<std::pair<unsigned, unsigned>, int> ordered;
    for (unsigned j = 0; j < lib.choices.size(); ++j) {
      for (auto swap : lib.types[lib.choices[j]].swaps) {
        if (swap.second != swap.first + 1) {
          continue;
        }
        auto [it, fresh] = ordered.try_emplace(swap);
        if (fresh) {
          it->second = sat.var();
          Clause prefix{-it->second};
          for (unsigned src = 0; src < w.net(i); ++src) {
            prefix.push_back(slot.wires[swap.first][src]);
            prefix.push_back(-slot.wires[swap.second][src]);
            sat.add(prefix);
            prefix.pop_back();
          }
        }
        sat.add({-slot.cells[j], it->second});
      }
    }
    slots.push_back(std::move(slot));
  }
  for (unsigned k = 0; k < w.outputs.size(); ++k) {
    auto& port = ports.emplace_back(sat.choice(w.net(count), sat.one));
    for (unsigned src = 0; src < port.size(); ++src) {
      for (unsigned r = 0; r < std::max(1u, std::min(w.outputs[k].readers, opt.fanout + 1)); ++r) {
        loads[src].push_back(port[src]);
      }
    }
  }
  for (unsigned i = 0; i < count; ++i) {
    const auto& s = slots[i];
    Clause used{-s.active};
    for (unsigned l = 0; l < 2; ++l) {
      auto& users = loads[w.net(i, l)];
      used.insert(used.end(), users.begin(), users.end());
      Clause valid;
      if (l == 0) {
        valid.push_back(s.active);
      } else {
        for (unsigned j = 0; j < lib.choices.size(); ++j) {
          if (lib.types[lib.choices[j]].outputs.size() > 1) {
            valid.push_back(s.cells[j]);
          }
        }
      }
      for (int v : users) {
        valid.push_back(-v);
        sat.add(valid);
        valid.pop_back();
      }
      if (!opt.virtual_buffers && opt.fanout >= 2) {
        sat.limit(users, opt.fanout, fanout_guard);
      }
    }
    sat.add(used);
  }
  pattern(0);
  pattern(~uint32_t{0} >> (32 - w.count()));
  for (unsigned i = 0; i < w.count(); ++i) {
    pattern(1u << i);
  }
}
Clause Encoder::at_depth(unsigned cap) const {
  auto assumptions = bounds;
  if (cap < max_depth()) {
    // A chain of cap + 1 active cells forces its last slot's levels[cap].
    for (const auto& slot : slots) {
      assumptions.push_back(-slot.levels.at(cap));
    }
  }
  return assumptions;
}
void Encoder::pattern(uint32_t row) {
  if (!rows.insert(row).second) {
    return;
  }
  const Pins sample{row};
  auto expected = simulate(lib, w, w.original, sample);
  Clause vals;
  for (unsigned i = 0; i < w.count(); ++i) {
    vals.push_back((row >> i) & 1 ? sat.one : -sat.one);
  }
  vals.push_back(-sat.one);
  vals.push_back(sat.one);
  for (const auto& s : slots) {
    Clause pins;
    for (const auto& wire : s.wires) {
      int p = sat.var();
      pins.push_back(p);
      for (unsigned src = 0; src < wire.size(); ++src) {
        sat.add({-wire[src], -p, vals[src]});
        sat.add({-wire[src], p, -vals[src]});
      }
    }
    Clause out{sat.var(), sat.var()};
    for (unsigned j = 0; j < lib.choices.size(); ++j) {
      sat.cell(lib.types[lib.choices[j]], pins, out, s.cells[j]);
    }
    vals.insert(vals.end(), out.begin(), out.end());
  }
  for (unsigned i = 0; i < ports.size(); ++i) {
    for (unsigned src = 0; src < vals.size(); ++src) {
      sat.add({-ports[i][src], expected[i][0] ? vals[src] : -vals[src]});
    }
  }
}
int Encoder::group(const Proposal& p, bool open) {
  int g = sat.var();
  for (unsigned j = 0; j < ports.size(); ++j) {
    // Window traversal order does not prescribe a two-output cell's
    // lane order. Keep the slot fixed while SAT proves the assignment.
    auto src = p.outputs[j];
    if (p.swap_lanes && src >= w.net(0)) {
      auto other = w.net((src - w.net(0)) / 2, 1 - (src - w.net(0)) % 2);
      if (std::ranges::find(p.outputs, other) != p.outputs.end()) {
        sat.add({-g, ports[j].at(src), ports[j].at(other)});
        continue;
      }
    }
    sat.add({-g, ports[j].at(src)});
  }
  for (unsigned i = 0; i < p.groups.size(); ++i) {
    const auto& group = p.groups[i];
    const auto& s = slots[i];
    unsigned width = none;
    for (auto id : lib.choices) {
      unsigned n = lib.types[id].inputs.size();
      if (n >= group.size()) {
        width = std::min(width, n);
      }
    }
    Clause sizes{-g};
    for (unsigned j = 0; j < s.cells.size(); ++j) {
      if (lib.types[lib.choices[j]].inputs.size() == width) {
        sizes.push_back(s.cells[j]);
      }
    }
    sat.add(sizes);
    for (auto src : group) {
      if (!open || src < w.net(0)) {
        Clause required{-g};
        for (auto& wire : s.wires) {
          required.push_back(wire.at(src));
        }
        sat.add(required);
      }
    }
    for (const auto& wire : s.wires) {
      for (unsigned src = 0; src < wire.size(); ++src) {
        if ((!open || src < w.net(0)) && std::ranges::find(group, src) == group.end()) {
          sat.add({-g, -wire[src]});
        }
      }
    }
  }
  return g;
}
void Encoder::keep(int g, unsigned i, const Step& s) {
  auto it = std::ranges::find(lib.choices, s.type);
  sat.add({-g, slots.at(i).cells.at(it - lib.choices.begin())});
  for (unsigned k = 0; k < s.pins.size(); ++k) {
    sat.add({-g, slots[i].wires[k].at(s.pins[k])});
  }
}
void Encoder::keep_outputs(int g, const Pins& outputs) {
  for (unsigned j = 0; j < outputs.size(); ++j) {
    sat.add({-g, ports[j].at(outputs[j])});
  }
}
Plan Encoder::decode() {
  Plan p;
  Clause block;
  const auto pick = [&](const Clause& c) {
    for (unsigned k = 0; k < c.size(); ++k) {
      if (sat.value(c[k])) {
        block.push_back(-c[k]);
        return k;
      }
    }
    throw std::logic_error("SSyn missing selector");
  };
  for (const auto& s : slots) {
    if (!sat.value(s.active)) {
      break;
    }
    auto& step = p.steps.emplace_back(Step{lib.choices[pick(s.cells)], {}});
    for (unsigned k = 0; k < lib.types[step.type].inputs.size(); ++k) {
      step.pins.push_back(pick(s.wires[k]));
    }
  }
  for (auto& port : ports) {
    p.outputs.push_back(pick(port));
  }
  sat.add(block);
  return p;
}
// 10 = equivalent, 20 = refined with a counterexample, 0 = inconclusive.
int Encoder::verify(const Plan& p, unsigned credits) {
  if (w.count() <= simulation_limit) {
    auto got = exhaustive(lib, w, p);
    bool good = true;
    for (unsigned j = 0; j < got.size(); ++j) {
      if (got[j] != w.truth[j]) {
        pattern(std::mismatch(got[j].begin(), got[j].end(), w.truth[j].begin()).first - got[j].begin());
        good = false;
      }
    }
    return good ? 10 : 20;
  }
  Cnf proof;
  Clause x;
  for (unsigned i = 0; i < w.count(); ++i) {
    x.push_back(proof.var());
  }
  auto encode = [&](const Plan& plan) {
    auto v = x;
    v.push_back(-proof.one);
    v.push_back(proof.one);
    for (const auto& s : plan.steps) {
      Clause pins;
      for (auto k : s.pins) {
        pins.push_back(v.at(k));
      }
      Clause out{proof.var(), proof.var()};
      proof.cell(lib.types[s.type], pins, out, proof.one);
      v.insert(v.end(), out.begin(), out.end());
    }
    Clause out;
    for (auto k : plan.outputs) {
      out.push_back(v.at(k));
    }
    return out;
  };
  auto a = encode(w.original), b = encode(p);
  Clause mismatch;
  for (unsigned j = 0; j < a.size(); ++j) {
    int v = proof.var();
    mismatch.push_back(v);
    proof.add({-v, a[j], b[j]});
    proof.add({-v, -a[j], -b[j]});
  }
  proof.add(mismatch);
  int status = proof.run({}, credits);
  if (status == 20) {
    return 10;
  }
  if (!status) {
    return 0;
  }
  uint32_t row = 0;
  for (unsigned i = 0; i < x.size(); ++i) {
    if (proof.value(x[i])) {
      row |= 1u << i;
    }
  }
  pattern(row);
  return 20;
}
}  // namespace livehd::ssyn
