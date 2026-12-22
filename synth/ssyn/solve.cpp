// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <algorithm>
#include <chrono>
#include <numeric>

#include "encode.hpp"

namespace livehd::ssyn {
namespace {
// Number slots on first use from ordered ports. Preserve pin order and sharing.
Pins identity(const Window& w, const Plan& p) {
  Pins seen(p.steps.size(), none), key;
  unsigned count = 0;
  const auto visit = [&](auto& self, unsigned src) -> void {
    if (src < w.net(0)) {
      key.push_back(src);
      return;
    }
    const unsigned slot = (src - w.net(0)) / 2;
    bool fresh = seen[slot] == none;
    if (fresh) {
      seen[slot] = count++;
    }
    key.push_back(w.net(seen[slot], (src - w.net(0)) % 2));
    if (!fresh) {
      return;
    }
    const auto& s = p.steps.at(slot);
    key.push_back(s.type);
    for (auto k : s.pins) {
      self(self, k);
    }
  };
  for (auto src : p.outputs) {
    visit(visit, src);
  }
  return key;
}
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point start) { return std::chrono::duration<double, std::milli>(Clock::now() - start).count(); }
// The bridge returns a verdict, not the consumed conflicts. Charge the
// full allowance of each solve, including any separate equivalence miter.
void phase(Search& result, const Window& w, const Library& lib, int guard, const std::string& name, unsigned budget, unsigned count,
           Clock::time_point start_search, unsigned depth) {
  auto& e = *result.encoder;
  auto assumptions = e.at_depth(depth);
  if (guard) {
    assumptions.push_back(guard);
  }
  const auto before = result.candidates.size();
  unsigned quantum = std::max(1u, budget / (guard ? 24 : 4));
  const bool miter = w.count() > simulation_limit;
  while (budget > unsigned(miter) && result.candidates.size() - before < count) {
    unsigned limit = std::min(quantum, budget / (miter ? 2 : 1));
    budget -= limit;
    ++result.solves;
    if (!guard) {
      ++result.free_calls;
    }
    auto start = Clock::now();
    int status = e.sat.run(assumptions, limit);
    result.sat_ms += ms(start);
    if (status == 20) {
      if (guard && e.sat.failed(guard)) {
        ++result.rejected;
      } else if (!guard && depth == e.max_depth() && result.candidates.empty() && !result.inconclusive) {
        result.infeasible = true;
      }
      return;
    }
    if (status == 0) {
      quantum = std::min(budget, limit * 2);
      continue;
    }
    auto p = e.decode();
    if (miter) {
      budget -= limit;
    }
    start = Clock::now();
    int valid = e.verify(p, limit);
    if (miter) {
      result.sat_ms += ms(start);
    }
    if (!valid) {
      result.inconclusive = true;
      ++result.limited;
      continue;
    }
    if (valid == 20) {
      continue;
    }
    double area = 0;
    for (const auto& step : p.steps) {
      area += lib.types[step.type].area;
    }
    if (area > w.area * 1.5 + 1e-9 || !result.seen.insert(identity(w, p)).second) {
      continue;
    }
    if (result.candidates.empty()) {
      result.first_ms = ms(start_search);
    }
    result.candidates.push_back({std::move(p), name});
  }
  if (result.candidates.size() - before < count) {
    ++result.limited;
  }
}
}  // namespace
Search solve(const Window& w, const Library& lib, const Options& opt) {
  auto start = Clock::now();
  Search result;
  auto proposals = propose(w, lib, opt, result.bindings);
  if (proposals.empty() && (opt.search == "fixed" || opt.search == "guarded")) {
    result.no_cover = true;
    result.elapsed_ms = ms(start);
    return result;
  }
  result.encoder = std::make_shared<Encoder>(w, lib, opt);
  auto& e = *result.encoder;
  const bool drive = opt.search == "depth_drive";
  const bool sweep = opt.search == "depth" || drive;
  const bool staged = opt.search == "staged" || sweep;
  const unsigned first = sweep ? std::min(w.logic_depth + drive, e.max_depth()) : e.max_depth();
  result.first_depth = first;
  const unsigned reserve = proposals.empty() ? opt.conflicts : staged ? (opt.conflicts + 3) / 4 : 0;
  unsigned remaining = opt.conflicts - reserve;
  const unsigned refine = staged ? remaining / 10 : 0;
  remaining -= refine;
  unsigned free_budget = reserve;
  // Reuse proposal guards, learned clauses and counterexamples across caps.
  std::array<Clause, 2> guards{Clause(proposals.size()), Clause(proposals.size())};
  for (unsigned depth = first; depth <= e.max_depth(); ++depth) {
    const auto before = result.candidates.size();
    const unsigned rounds = e.max_depth() - depth + 1;
    unsigned budget = remaining / rounds;
    remaining -= budget;
    for (unsigned stage = 0; stage < (staged ? 2u : 1u) && budget; ++stage) {
      unsigned left = proposals.size();
      for (unsigned i = 0; i < proposals.size(); ++i) {
        unsigned share = budget / (left + unsigned(staged && !stage));
        budget -= share;
        --left;
        if (share) {
          const auto& p = proposals[i];
          auto& guard = guards[stage][i];
          if (!guard) {
            guard = e.group(p, stage != 0);
          }
          phase(result, w, lib, guard, stage ? "open" : p.kind, share, 8, start, depth);
        }
      }
    }
    unsigned free_share = free_budget / rounds;
    free_budget -= free_share;
    if (free_share) {
      phase(result, w, lib, 0, "free", free_share, 12, start, depth);
    }
    result.models_by_depth.push_back(result.candidates.size() - before);
  }
  result.refine_budget = refine;
  result.rows = e.patterns();
  if (!refine || result.candidates.empty()) {
    result.encoder.reset();
  }
  result.elapsed_ms = ms(start);
  return result;
}

// Retain the learned clauses and the sampled rows. The timer identifies the
// critical chain on the winning trial. Only its individual gates are reopened.
void refine(Search& result, const Window& w, const Library& lib, const Plan& best, const Pins& path) {
  if (!result.encoder || path.empty()) {
    return;
  }
  auto start = Clock::now();
  auto& e = *result.encoder;
  for (auto i : path) {
    int guard = e.sat.var();
    for (unsigned k = 0; k < best.steps.size(); ++k) {
      if (k != i) {
        e.keep(guard, k, best.steps[k]);
      }
    }
    e.keep_outputs(guard, best.outputs);
    phase(result, w, lib, guard, "refine", result.refine_budget / path.size(), 1, start, e.max_depth());
  }
  result.rows = e.patterns();
  result.elapsed_ms += ms(start);
}
}  // namespace livehd::ssyn
