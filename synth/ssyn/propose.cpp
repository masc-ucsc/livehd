// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <numeric>
#include <set>
#include <unordered_map>

#include "window.hpp"

namespace livehd::ssyn {
namespace {
Truth complement(Truth t) {
  for (char& b : t) {
    b ^= 1;
  }
  return t;
}
Truth parity(Truth t, const Truth& b) {
  for (unsigned i = 0; i < t.size(); ++i) {
    t[i] ^= b[i];
  }
  return t;
}
bool agrees(const Truth& a, const Truth& b, const Truth& care) {
  for (unsigned i = 0; i < a.size(); ++i) {
    if (care[i] && a[i] != b[i]) {
      return false;
    }
  }
  return true;
}

// The first n ids stand for inputs, the next m for the output functions.
// References to other outputs are resolved only after all outputs are factored.
struct Factors {
  const Window& w;
  const Library& lib;
  unsigned n, m;
  std::vector<Truth> x;
  std::vector<Pins> dag;
  std::unordered_map<Truth, Pins> singles;
  std::vector<std::pair<Truth, unsigned>> reused;
  std::map<Truth, unsigned> nodes;
  std::map<Truth, std::unordered_map<Truth, const Truth*>> masked;
  struct Split {
    unsigned port, lo, hi, sel;
  };
  std::vector<Split> mux;

  Factors(const Window& window, const Library& library) : w(window), lib(library), n(w.count()), m(w.outputs.size()), x(n), dag(n + m) {
    for (unsigned i = 0; i < n; ++i) {
      for (unsigned r = 0; r < (1u << n); ++r) {
        x[i].push_back((r >> i) & 1);
      }
    }
  }
  unsigned push(Pins p) {
    dag.push_back(std::move(p));
    return dag.size() - 1;
  }
  void index(unsigned limit, unsigned& work) {
    for (auto id : lib.choices) {
      const auto& t = lib.types[id];
      if (t.table.size() != 1 || t.inputs.size() > n || t.inputs.size() < 2) {
        continue;
      }
      Pins pins;
      auto visit = [&](auto& self, unsigned used) -> void {
        if (pins.size() == t.inputs.size()) {
          ++work;
          Truth bits(1u << n, 0);
          for (unsigned r = 0; r < bits.size(); ++r) {
            unsigned k = 0;
            for (unsigned j = 0; j < pins.size(); ++j) {
              k |= ((r >> pins[j]) & 1) << j;
            }
            bits[r] = t.table[0][k];
          }
          auto [it, fresh] = singles.try_emplace(std::move(bits), pins);
          if (fresh) {
            std::ranges::sort(it->second);
          }
          return;
        }
        unsigned start = 0;
        for (auto [i, j] : t.swaps) {
          if (j == pins.size()) {
            start = std::max(start, pins[i] + 1);
          }
        }
        for (unsigned k = start; k < n && work < limit; ++k) {
          if (!(used & (1u << k))) {
            pins.push_back(k);
            self(self, used | (1u << k));
            pins.pop_back();
          }
        }
      };
      visit(visit, 0);
    }
  }
  unsigned match(const Truth& f, const Truth& care) {
    for (const auto& [t, id] : reused) {
      if (agrees(t, f, care)) {
        return id;
      }
    }
    const auto key = [&](Truth t) {
      for (unsigned r = 0; r < t.size(); ++r) {
        t[r] &= care[r];
      }
      return t;
    };
    auto [it, fresh] = masked.try_emplace(care);
    auto& table = it->second;
    if (fresh) {
      for (const auto& [t, p] : singles) {
        auto& best = table[key(t)];
        if (!best || std::tuple{p.size(), t} < std::tuple{singles.at(*best).size(), *best}) {
          best = &t;
        }
      }
    }
    auto found = table.find(key(f));
    if (found == table.end()) {
      return none;
    }
    const auto& t = *found->second;
    if (!nodes.contains(t)) {
      nodes[t] = push(singles.at(t));
    }
    return nodes.at(t);
  }
  unsigned residual(const Truth& f, const Truth& care, const Truth& target) {
    if (auto id = match(f, care); id != none) {
      return id;
    }
    const auto neg = complement(target);
    for (unsigned j = 0; j < m; ++j) {
      if (w.truth[j] == target || w.truth[j] == neg) {
        continue;
      }
      auto diff = parity(f, w.truth[j]);
      for (unsigned count = 0; count <= 2; ++count) {
        Pins src{n + j};
        auto visit = [&](auto& self, unsigned start, const Truth& remainder) -> unsigned {
          if (src.size() == count + 1) {
            auto id = match(remainder, care);
            if (id == none) {
              id = match(complement(remainder), care);
            }
            if (id == none) {
              return none;
            }
            src.push_back(id);
            return push(src);
          }
          for (unsigned k = start; k < n; ++k) {
            if (!agrees(x[k], care, care)) {
              src.push_back(k);
              if (auto id = self(self, k + 1, parity(remainder, x[k])); id != none) {
                return id;
              }
              src.pop_back();
            }
          }
          return none;
        };
        if (auto id = visit(visit, 0, diff); id != none) {
          return id;
        }
      }
    }
    return none;
  }
  bool factor(unsigned j) {
    const auto& f = w.truth[j];
    if (singles.contains(f)) {
      dag[n + j] = singles.at(f);
      return true;
    }
    for (const auto& phase : {f, complement(f)}) {
      for (bool positive : {true, false}) {
        Truth care(f.size(), 1);
        Pins pins;
        for (unsigned k = 0; k < n; ++k) {
          auto lit = positive ? x[k] : complement(x[k]);
          if (agrees(lit, phase, phase)) {
            pins.push_back(k);
            for (unsigned r = 0; r < f.size(); ++r) {
              care[r] &= lit[r];
            }
          }
        }
        if (pins.empty()) {
          continue;
        }
        if (care != phase) {
          if (!positive) {
            continue;
          }
          auto term = residual(phase, care, f);
          if (term == none) {
            continue;
          }
          pins.push_back(term);
        }
        dag[n + j] = std::move(pins);
        return true;
      }
    }
    for (unsigned k = 0; k < n; ++k) {
      Pins arms;
      for (const auto& care : {complement(x[k]), x[k]}) {
        unsigned id = none;
        for (unsigned p = 0; p < m; ++p) {
          if (w.truth[p] != f && agrees(w.truth[p], f, care)) {
            id = n + p;
            break;
          }
        }
        if (id == none) {
          id = match(f, care);
        }
        if (id == none) {
          break;
        }
        arms.push_back(id);
      }
      if (arms.size() != 2) {
        continue;
      }
      for (auto id : arms) {
        for (const auto& [t, q] : nodes) {
          if (q == id) {
            reused.emplace_back(t, id);
          }
        }
      }
      mux.push_back({n + j, arms[0], arms[1], k});
      dag[n + j] = {arms[0], arms[1], k};
      return true;
    }
    return false;
  }
  void variants(std::vector<Proposal>& result, unsigned slots) {
    Pins order(m);
    std::iota(order.begin(), order.end(), 0);
    auto width = [&](unsigned j) {
      unsigned size = 0;
      for (unsigned i = 0; i < n; ++i) {
        for (unsigned r = 0; r < w.truth[j].size(); ++r) {
          if (w.truth[j][r] != w.truth[j][r ^ (1u << i)]) {
            ++size;
            break;
          }
        }
      }
      return size;
    };
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return width(a) > width(b); });
    for (auto j : order) {
      if (!factor(j)) {
        return;
      }
    }
    auto emit = [&](std::string kind) {
      Proposal p{{}, Pins(m), kind};
      Pins refs(dag.size(), none);
      std::set<unsigned> active;
      auto visit = [&](auto& self, unsigned id) -> unsigned {
        if (id < n) {
          return id;
        }
        if (refs[id] != none) {
          return refs[id];
        }
        if (!active.insert(id).second) {
          return none;
        }
        Pins pins;
        for (auto child : dag[id]) {
          auto src = self(self, child);
          if (src == none) {
            return none;
          }
          if (std::ranges::find(pins, src) == pins.end()) {
            pins.push_back(src);
          }
        }
        active.erase(id);
        refs[id] = w.net(p.groups.size());
        p.groups.push_back(std::move(pins));
        return refs[id];
      };
      for (auto j : order) {
        if ((p.outputs[j] = visit(visit, n + j)) == none) {
          return;
        }
      }
      if (kind == "copy") {
        std::set<unsigned> internal;
        for (const auto& pins : p.groups) {
          if (pins.size() > 1) {
            internal.insert(pins.begin(), pins.end());
          }
        }
        for (auto j : order) {
          if (internal.contains(p.outputs[j])) {
            auto src = p.groups[(p.outputs[j] - w.net(0)) / 2];
            if (src.size() > 1) {
              p.outputs[j] = w.net(p.groups.size());
              p.groups.push_back(std::move(src));
            }
          }
        }
      }
      if (p.groups.size() <= slots) {
        result.push_back(std::move(p));
      }
    };
    for (auto s : mux) {
      for (auto wide : {s.lo, s.hi}) {
        if (wide < n || wide >= n + m) {
          continue;
        }
        auto pins = dag[wide], prev = dag[s.port];
        if (pins.size() < 4 || std::ranges::max(pins) >= n) {
          continue;
        }
        auto mid = pins.begin() + pins.size() / 2;
        unsigned a = push(Pins(pins.begin(), mid)), b = push(Pins(mid, pins.end()));
        dag[wide] = {a, b};
        auto select = push({a, b, s.sel});
        dag[s.port] = {select, wide == s.lo ? s.hi : s.lo};
        emit("split");
        dag[wide] = pins;
        dag[s.port] = prev;
      }
    }
    for (unsigned j = 0; j < m; ++j) {
      for (unsigned k = j + 1; k < m; ++k) {
        if (w.truth[j] == complement(w.truth[k])) {
          auto light = w.outputs[j].load <= w.outputs[k].load ? j : k;
          for (unsigned src : {light, j + k - light}) {
            unsigned sink = n + j + k - src;
            auto old = dag[sink];
            dag[sink] = {n + src};
            emit("copy");
            dag[sink] = old;
          }
        }
      }
    }
    emit("base");
  }
};
}  // namespace
std::vector<Proposal> propose(const Window& w, const Library& lib, const Options& opt, unsigned& work) {
  std::vector<Proposal> result;
  if (opt.search == "fixed") {
    if (auto cuts = fixed_cuts(w, lib, opt.slots)) {
      result.push_back(std::move(*cuts));
    }
    return result;
  }
  if (opt.search == "free") {
    return result;
  }
  if (opt.proposals && w.count() <= 8 && !w.truth.empty()) {
    Factors factors(w, lib);
    factors.index(opt.proposals, work);
    factors.variants(result, opt.slots);
  }
  // When two escaping functions depend on the same leaves, offer both
  // lanes of one physical master. SAT must prove the pairing and pin order.
  if (!w.truth.empty() && opt.proposals) {
    Proposal paired{{}, Pins(w.truth.size(), none), "pair", opt.cones};
    std::map<Pins, unsigned> available;
    bool used = false, valid = true;
    for (unsigned i = 0; i < w.truth.size(); ++i) {
      Pins support;
      for (unsigned j = 0; j < w.count(); ++j) {
        for (unsigned r = 0; r < w.truth[i].size(); ++r) {
          if (w.truth[i][r] != w.truth[i][r ^ (1u << j)]) {
            support.push_back(j);
            break;
          }
        }
      }
      if (support.empty()) {
        paired.outputs[i] = w.count() + unsigned(w.truth[i][0]);
        continue;
      }
      if (support.size() > lib.width) {
        valid = false;
        break;
      }
      if (auto at = available.find(support); at != available.end()) {
        paired.outputs[i] = at->second + 1;
        available.erase(at);
        used = true;
      } else {
        unsigned src = w.net(paired.groups.size());
        paired.groups.push_back(support);
        paired.outputs[i] = src;
        if (std::ranges::any_of(lib.choices, [&](auto id) {
              const auto& t = lib.types[id];
              return t.outputs.size() == 2 && t.inputs.size() == support.size();
            })) {
          available.emplace(support, src);
        }
      }
    }
    if (valid && used && paired.groups.size() <= opt.slots) {
      result.push_back(std::move(paired));
    }
  }
  if (w.original.steps.size() <= opt.slots) {
    Proposal original{{}, w.original.outputs, "incumbent"};
    for (const auto& s : w.original.steps) {
      original.groups.push_back(s.pins);
    }
    if (original.groups.size() < opt.slots) {
      // Isolate a boundary load from the internal consumers of the same
      // signal. This also applies when the other outputs are unrelated.
      for (unsigned j = 0; j < original.outputs.size(); ++j) {
        auto src = original.outputs[j];
        if (src < w.net(0)) {
          continue;
        }
        if (!std::ranges::any_of(original.groups, [&](const auto& pins) { return std::ranges::find(pins, src) != pins.end(); })) {
          continue;
        }
        Proposal copy = original;
        copy.kind = "replicate";
        copy.outputs[j] = w.net(copy.groups.size(), (src - w.net(0)) % 2);
        copy.groups.push_back(original.groups[(src - w.net(0)) / 2]);
        result.push_back(std::move(copy));
      }
      // A high external capacitance can justify a separate drive stage.
      auto buffered = original;
      buffered.kind = "drive";
      Pins order(w.outputs.size());
      std::iota(order.begin(), order.end(), 0);
      std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) { return w.outputs[a].load > w.outputs[b].load; });
      for (auto j : order) {
        if (opt.virtual_buffers || buffered.groups.size() >= opt.slots || w.outputs[j].load <= lib.cells.reference_load_ff()) {
          break;
        }
        auto src = buffered.outputs[j];
        buffered.outputs[j] = w.net(buffered.groups.size());
        buffered.groups.push_back({src});
      }
      if (buffered.outputs != original.outputs) {
        result.push_back(std::move(buffered));
      }
    }
    result.push_back(std::move(original));
  }
  return result;
}
}  // namespace livehd::ssyn
