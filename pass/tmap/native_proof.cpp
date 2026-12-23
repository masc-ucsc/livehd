// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <array>
#include <memory>
#include <vector>

#include "cone_map.hpp"

// The pinned CaDiCaL bridge shared with synth/xag/xag_satsweep.cpp.
extern "C" {
void* lhd_sat_create(int);
void lhd_sat_destroy(void*);
void lhd_sat_variables(void*, unsigned);
void lhd_sat_clause(void*, const int*, unsigned);
int lhd_sat_solve(void*, const int*, unsigned, unsigned, unsigned);
}

namespace livehd::tmap {
namespace {
// A color replacement keeps boundary order. Share the input variables and ask whether any
// pair of outputs differs. Only an UNSAT result authorizes a replacement.
bool prove_color(const synth::Lnet& before, const synth::Lnet& after) {
  using Net = synth::Lnet;
  if (!before.latches().empty() || !after.latches().empty() || before.inputs().size() != after.inputs().size()
      || before.outputs().size() != after.outputs().size() || before.outputs().empty() || before.size() + after.size() + before.outputs().size() > 200000) {
    return false;
  }
  std::unique_ptr<void, decltype(&lhd_sat_destroy)> solver(lhd_sat_create(0), lhd_sat_destroy);
  lhd_sat_variables(solver.get(), static_cast<unsigned>(before.size() + after.size() + before.outputs().size()));
  int next = static_cast<int>(before.inputs().size());
  unsigned rows = 0;
  const auto encode = [&](const Net& net, std::vector<int>& variables) {
    int input = 0;
    for (const auto& port : net.inputs()) {
      variables.at(port.node) = ++input;
    }
    for (synth::Lid n = 0; n < net.size(); ++n) {
      if (net.kind(n) == Net::Kind::source) {
        if (!variables[n]) {
          return false;
        }
        continue;
      }
      const auto table = net.table(n);
      const unsigned pins = net.fanin_count(n);
      const unsigned patterns = 1u << pins;
      rows += patterns;
      if (rows > 1000000) {
        return false;
      }
      variables[n] = ++next;
      std::array<int, Net::kMaxFanin + 1> clause;
      for (unsigned i = 0; i < patterns; ++i) {
        // Exclude exactly this input row combined with the wrong output. A constant has one row.
        for (unsigned k = 0; k < pins; ++k) {
          const int var = variables[net.fanin(n, k)];
          clause[k] = (i >> k) & 1 ? -var : var;
        }
        clause[pins] = (table[i / 64] >> (i % 64)) & 1 ? next : -next;
        lhd_sat_clause(solver.get(), clause.data(), pins + 1);
      }
    }
    return true;
  };
  std::vector<int> a(before.size()), b(after.size()), differences;
  if (!encode(before, a) || !encode(after, b)) {
    return false;
  }
  for (size_t i = 0; i < before.outputs().size(); ++i) {
    const int x = a.at(before.outputs()[i].node);
    const int y = b.at(after.outputs()[i].node);
    differences.push_back(++next);
    for (int sign : {-1, 1}) {
      const int clause[] = {-next, sign * x, sign * y};
      lhd_sat_clause(solver.get(), clause, 3);
    }
  }
  lhd_sat_clause(solver.get(), differences.data(), static_cast<unsigned>(differences.size()));
  return lhd_sat_solve(solver.get(), nullptr, 0, 50000, 1000) == 20;
}

[[maybe_unused]] const bool registered = synth::register_logic_prover("native", prove_color);
}  // namespace
}  // namespace livehd::tmap
