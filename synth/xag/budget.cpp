// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "budget.hpp"

#include <algorithm>

namespace livehd::xag {

bool Budget::spend_slow(uint64_t amount) {
  if (exhausted) {
    return false;
  }
  if (admission && (checkpoint_work == 0 || amount >= checkpoint_work)) {
    if (!admission()) {
      resource_exhausted = exhausted = true;
      return false;
    }
    checkpoint_work = admission_interval;
  }
  checkpoint_work -= std::min(checkpoint_work, amount);
  if (amount > remaining) {
    exhausted = true;
    return false;
  }
  remaining -= amount;
  consumed += amount;
  return true;
}

Budget Budget::slice(uint64_t cap, uint64_t divisor, uint64_t reserve) const {
  Budget child{std::min(cap, remaining > reserve ? (remaining - reserve) / divisor : 0)};
  child.admission = admission;
  child.admission_interval = admission_interval;
  child.checkpoint_work = checkpoint_work;
  child.exhausted = exhausted;
  child.resource_exhausted = resource_exhausted;
  return child;
}

void Budget::absorb(const Budget& child) {
  if (child.consumed > remaining) {
    exhausted = true;
  }
  const auto charged = std::min(remaining, child.consumed);
  remaining -= charged;
  consumed += charged;
  checkpoint_work = child.checkpoint_work;
  if (child.resource_exhausted) {
    exhausted = resource_exhausted = true;
  }
}

}  // namespace livehd::xag
