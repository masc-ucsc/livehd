// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>
#include <limits>

namespace livehd::xag {

using Id = uint32_t;

enum class Status { feasible, search_exhausted, unsupported, invalid };

inline constexpr uint64_t unlimited_work = std::numeric_limits<uint64_t>::max();

// Deterministic work budget: a search counts its steps, so the same input gives the same result on any machine.
// Exhaustion is never an infeasibility certificate.
struct Budget {
  uint64_t remaining;
  bool exhausted = false;
  std::function<bool()> admission{};  // process gate (memory, cancellation); its refusal sets resource_exhausted
  uint64_t checkpoint_work = 0;
  bool resource_exhausted = false;
  // Work between admission checks. A check samples the process (a syscall), so
  // it stays off the per-cut path; tests shorten it to hit a cancellation.
  uint64_t admission_interval = 262144;
  uint64_t consumed = 0;

  // The common case inline: no admission check is due and the credits are there. spend_slow() is the whole rule.
  bool spend(uint64_t amount = 1) {
    if (!exhausted && amount <= remaining && (!admission || (checkpoint_work != 0 && amount < checkpoint_work))) {
      checkpoint_work -= checkpoint_work < amount ? checkpoint_work : amount;
      remaining -= amount;
      consumed += amount;
      return true;
    }
    return spend_slow(amount);
  }
  bool spend_slow(uint64_t amount);
  // spend(amount) `times` times, stopping at the first refusal: the same credits, checks and answer as that loop.
  bool spend_times(uint64_t amount, uint64_t times) {
    if (!exhausted && (amount == 0 || times <= remaining / amount)) {
      const uint64_t all = amount * times;
      if (!admission || all < checkpoint_work) {  // no spend of the loop reaches an admission check
        checkpoint_work -= checkpoint_work < all ? checkpoint_work : all;
        remaining -= all;
        consumed += all;
        return true;
      }
    }
    for (uint64_t i = 0; i < times; ++i) {
      if (!spend(amount)) {
        return false;
      }
    }
    return true;
  }
  bool available(uint64_t amount = 1) const { return !exhausted && amount <= remaining; }
  // A child of min(cap, (remaining - reserve) / divisor) credits (zero when
  // remaining <= reserve) that shares this budget's admission cadence: it
  // resumes the current checkpoint instead of sampling on its first spend, and
  // inherits sticky exhaustion/refusal.
  Budget slice(uint64_t cap, uint64_t divisor = 1, uint64_t reserve = 0) const;
  // Charge a finished child created by slice(). Completed work always
  // transfers, and no admission sample is taken while unwinding; a refusal the
  // child observed stays sticky here.
  void absorb(const Budget& child);
};

// A Budget::slice charged back to its parent when it goes out of scope.
class Work_slice {
public:
  Work_slice(Budget& parent, uint64_t cap, uint64_t divisor = 1, uint64_t reserve = 0) : parent_(parent), work(parent.slice(cap, divisor, reserve)) {}
  ~Work_slice() { parent_.absorb(work); }
  Work_slice(const Work_slice&) = delete;
  Work_slice& operator=(const Work_slice&) = delete;

private:
  Budget& parent_;

public:
  Budget work;
};

}  // namespace livehd::xag
