// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <array>
#include <memory>
#include <vector>

#include "backseed.hpp"

// The pinned CaDiCaL bridge shared with synth/xag/xag_satsweep.cpp.
extern "C" {
void* lhd_sat_create(int);
void lhd_sat_destroy(void*);
void lhd_sat_variables(void*, unsigned);
void lhd_sat_clause(void*, const int*, unsigned);
int lhd_sat_solve(void*, const int*, unsigned, unsigned, unsigned);
}

namespace livehd::bsyn {

Seed_proof prove_backseed(const synth::Lnet& source, const synth::Cell_netlist& mapped, const synth::Cell_library& cells) {
  using Net = synth::Lnet;
  if (source.inputs().size() != mapped.sources.size() || source.latches().size() != mapped.latches.size() || source.outputs().size() != mapped.outputs.size()
      || source.size() + mapped.signals.size() > 4000000) {
    return Seed_proof::invalid;
  }
  std::unique_ptr<void, decltype(&lhd_sat_destroy)> solver(lhd_sat_create(0), lhd_sat_destroy);
  lhd_sat_variables(solver.get(), static_cast<unsigned>(source.size() + mapped.signals.size()));
  // Reserve one variable per original node, with a disjoint interval for
  // the mapped gates. Source and latch bits share variables by ordinal.
  std::vector<int> vars(mapped.signals.size());
  const auto bind = [&](unsigned signal, unsigned node) {
    if (signal >= vars.size() || vars[signal] || node >= source.size()) {
      return false;
    }
    vars[signal] = static_cast<int>(node + 1);
    return true;
  };
  for (size_t i = 0; i < mapped.sources.size(); ++i) {
    if (!bind(mapped.sources[i], source.inputs()[i].node)) {
      return Seed_proof::invalid;
    }
  }
  for (size_t i = 0; i < mapped.latches.size(); ++i) {
    if (!bind(mapped.latches[i].q, source.latches()[i].q)) {
      return Seed_proof::invalid;
    }
  }
  for (const auto& cell : mapped.cells) {
    if (cell.output >= vars.size() || vars[cell.output]) {
      return Seed_proof::invalid;
    } else {
      vars[cell.output] = static_cast<int>(source.size() + cell.output + 1);
    }
  }
  const auto encode = [&](int out, unsigned width, auto input, auto eval) {
    if (width > tmap::kMaxGatePins) {
      return false;
    }
    std::array<int, tmap::kMaxGatePins + 1> clause{};
    for (unsigned row = 0; row < (1u << width); ++row) {
      for (unsigned j = 0; j < width; ++j) {
        const int v = input(j);
        if (!v) {
          return false;
        }
        clause[j] = ((row >> j) & 1) ? -v : v;
      }
      clause[width] = eval(row) ? out : -out;
      lhd_sat_clause(solver.get(), clause.data(), width + 1);
    }
    return true;
  };
  for (unsigned i = 0; i < source.size(); ++i) {
    if (source.kind(i) == Net::Kind::source) {
      continue;
    }
    if (!encode(
            static_cast<int>(i + 1), source.fanin_count(i), [&](unsigned j) { return static_cast<int>(source.fanin(i, j) + 1); },
            [&](unsigned row) { return source.eval(i, row); })) {
      return Seed_proof::invalid;
    }
  }
  for (const auto& cell : mapped.cells) {
    if (cell.type >= cells.size()) {
      return Seed_proof::invalid;
    }
    const auto& type = cells.type(cell.type);
    if (type.inputs.size() != cell.fanins.size()
        || !encode(
            vars[cell.output], static_cast<unsigned>(cell.fanins.size()),
            [&](unsigned j) {
              const auto ref = cell.fanins[j];
              return ref < vars.size() ? vars[ref] : 0;
            },
            [&](unsigned row) { return type.evaluate(row); })) {
      return Seed_proof::invalid;
    }
  }
  for (size_t i = 0; i < mapped.outputs.size() + mapped.latches.size(); ++i) {
    const bool po = i < mapped.outputs.size();
    const auto a = po ? source.outputs()[i].node : source.latches()[i - mapped.outputs.size()].d;
    const auto b = po ? mapped.outputs[i] : mapped.latches[i - mapped.outputs.size()].d;
    if (a >= source.size() || b >= vars.size() || !vars[b]) {
      return Seed_proof::invalid;
    }
    for (int sign : {1, -1}) {
      const int mismatch[] = {sign * static_cast<int>(a + 1), -sign * vars[b]};
      const auto answer = lhd_sat_solve(solver.get(), mismatch, 2, 50000, 1000);
      if (answer != 20) {
        return answer == 10 ? Seed_proof::different : Seed_proof::undecided;
      }
    }
  }
  return Seed_proof::proven;
}
}  // namespace livehd::bsyn
