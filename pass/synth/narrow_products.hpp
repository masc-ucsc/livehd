// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <optional>

#include "hhds/graph.hpp"
#include "preparation_budget.hpp"

namespace livehd::synth {

struct Narrowed_products {
  uint64_t products = 0;     // the ones that changed
  uint64_t factor_bits = 0;  // bits of a factor that repeat another one
  uint64_t result_bits = 0;  // bits of a result that nothing reads
};

// A multiplier has a row of adders for every bit of a factor and a column for every bit of the result. The source often writes
// more of both than the values have. The upper half of a signed product of two 64-bit values is `(a * b)[64..128]` with both
// factors extended to 128 bits: a 256-bit result, of which one half is read, and 128 rows for 65 different bits.
//
// Here a factor becomes the shorter signed or unsigned value it is modulo the part of the result that is read, and the
// readers get the product through one slice that ends at the last bit any of them reads. Generated multipliers and the
// shared lowering both size themselves by the result.
//
// For the mapper's private copy, before operators are taken out of `graph` and before it is cut. Only a product of
// variables changes. New cells take its color. Returns no value when the budget refused.
std::optional<Narrowed_products> narrow_products(hhds::Graph* graph, Preparation_budget* budget);

}  // namespace livehd::synth
