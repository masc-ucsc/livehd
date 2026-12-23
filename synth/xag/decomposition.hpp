// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <vector>

#include "budget.hpp"
#include "truth_table.hpp"

namespace livehd::xag {
// F(B,R) = H(G0(B), ..., Gk(B), R). Bound assignments with identical
// cofactors over R share one code; each code bit is a newly synthesized
// divisor. top_care records reachable codes; top initially fills unused codes
// with zero, allowing bounded completion search without assuming reachability.
// This is a candidate generator, not an optimal decomposition/encoding search.
struct Decomposition {
  Status status = Status::invalid;
  std::vector<uint32_t> bound, free;
  std::vector<Truth_table> divisors;
  Truth_table top;
  Truth_table top_care;
};

// Bound and free positions refer to the original table's variable order.
// max_top_inputs limits code bits plus free variables; physical factoring and
// per-divisor gate legality belong to the caller. Unsupported means this
// partition cannot fit that interface, not that other decompositions cannot.
// Split f(bound, free) into divisors over the bound inputs (the low inputs of `top`) and a top function of at most
// max_top_inputs inputs. Unsupported when the bound inputs need more divisors than that.
Decomposition decompose_function(const Truth_table& function, uint32_t bound_mask, uint32_t max_top_inputs, Budget& work);

// One cofactor classification for both outputs. Equal codes preserve the
// complete pair of free-variable cofactors, not just either output alone.
// Divisors and reachable top codes are shared; each top has its own function.
}  // namespace livehd::xag
