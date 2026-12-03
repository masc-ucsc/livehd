// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Deterministic work allowances and the one placement watchdog (owner rule, 2026-12-02).
//
// No placement algorithm stops work or changes a result because of elapsed time: a wall-clock cutoff gives a
// different placement on another machine or under another load. A search is bounded by what it did (steps checked,
// expansions, SAT conflicts, rounds), counted by a Work_budget. Elapsed seconds stay as reported statistics and as
// the one process watchdog below, which never decides a result: past synth.place.watchdog_s it FAILS the run
// (exit 124, a message naming the stage and its counters).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

namespace livehd::placement {
// synth.place.watchdog_s: wall seconds the placement work of this process may take (0: off). A livelock guard only.
inline std::atomic<double>& place_watchdog_limit_s() {
  static std::atomic<double> limit{86400};
  return limit;
}
inline std::chrono::steady_clock::time_point place_watchdog_start() {
  static const auto start = std::chrono::steady_clock::now();
  return start;
}
inline void set_place_watchdog_s(double seconds) {
  (void)place_watchdog_start();
  place_watchdog_limit_s() = seconds > 0 ? seconds : 0;
}
inline double place_watchdog_elapsed_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - place_watchdog_start()).count();
}
inline bool place_watchdog_expired() {
  const double limit = place_watchdog_limit_s();
  return limit > 0 && place_watchdog_elapsed_s() > limit;
}
// The watchdog's remaining wall time for a solver's own terminator, in milliseconds (huge when off).
inline unsigned place_watchdog_remaining_ms() {
  const double limit = place_watchdog_limit_s();
  if (limit <= 0) {
    return std::numeric_limits<unsigned>::max();
  }
  const double left = (limit - place_watchdog_elapsed_s()) * 1000.0;
  return left <= 1 ? 1u : left >= 4.0e9 ? 4000000000u : static_cast<unsigned>(left);
}
// Fails the run: a guard against a livelock or a frozen stage, never a quiet early exit. Catch blocks cannot hide it.
[[noreturn]] inline void place_watchdog_fire(std::string_view stage, std::string_view counters) {
  std::fprintf(stderr,
               "lhd: error: placement watchdog fired (synth.place.watchdog_s %.0f s of wall, %.0f s elapsed) in %.*s: %.*s; "
               "a livelock guard, not a result: the run FAILS (raise synth.place.watchdog_s only if the stage is "
               "legitimately this slow)\n",
               place_watchdog_limit_s().load(),
               place_watchdog_elapsed_s(),
               static_cast<int>(stage.size()),
               stage.data(),
               static_cast<int>(counters.size()),
               counters.data());
  std::fflush(nullptr);
  std::_Exit(124);
}
inline void place_watchdog_check(std::string_view stage, std::string_view counters) {
  if (place_watchdog_expired()) {
    place_watchdog_fire(stage, counters);
  }
}

// A deterministic allowance of work steps. Each check of a bounded search spends one step; spend() answers true once
// the allowance is used up (and stays so). Copies share one count, so a request's stages draw on one allowance; a
// child allowance (one net inside a whole stage) also spends its parent's and is used up when either is. A default
// Work_budget is unlimited. Every 4096 steps the process watchdog is consulted (fails the run, never returns true).
class Work_budget {
public:
  Work_budget() = default;
  Work_budget(std::string_view stage, uint64_t limit) : state_(std::make_shared<State>(State{std::string(stage), limit, 0, {}})) {}
  Work_budget child(std::string_view stage, uint64_t limit) const {
    Work_budget out(stage, limit);
    out.state_->parent = state_;
    return out;
  }
  bool spend() const {
    if (!state_) {
      return false;
    }
    bool used_up = false;
    for (auto* s = state_.get(); s; s = s->parent.get()) {
      if (s->used <= s->limit) {
        ++s->used;
      }
      used_up |= s->used > s->limit;
    }
    if ((state_->used & 0xFFF) == 0) {
      place_watchdog_check(state_->stage, describe());
    }
    return used_up;
  }
  bool exhausted() const {
    for (auto* s = state_.get(); s; s = s->parent.get()) {
      if (s->used > s->limit) {
        return true;
      }
    }
    return false;
  }
  bool        limited() const { return state_ != nullptr; }
  uint64_t    used() const { return state_ ? std::min(state_->used, state_->limit) : 0; }
  uint64_t    limit() const { return state_ ? state_->limit : std::numeric_limits<uint64_t>::max(); }
  std::string describe() const {
    std::string out;
    for (auto* s = state_.get(); s; s = s->parent.get()) {
      out += std::format("{}{} {} of {} work steps", out.empty() ? "" : ", ", s->stage, std::min(s->used, s->limit), s->limit);
    }
    return out.empty() ? "unlimited work" : out;
  }

private:
  struct State {
    std::string            stage;
    uint64_t               limit = 0, used = 0;
    std::shared_ptr<State> parent;
  };
  std::shared_ptr<State> state_;
};
}  // namespace livehd::placement
