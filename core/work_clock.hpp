// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// ── Deterministic work clock (owner rule 2026-12-02) ─────────────────────────
// No result may depend on elapsed wall time: a time budget is not reproducible
// from machine to machine or under load. Code that used to decide on
// std::chrono::steady_clock (formal/LEC budgets, sub-deadlines, soft totals)
// decides on this clock instead. It is a std::chrono Clock whose ticks are
// COUNTED WORK, never time:
//
//   - every cvc5 check charges the resource units cvc5 itself counted
//     (resource::resourceUnitsUsed, the same deterministic counter cvc5's
//     rlimit-per enforces); see lec::charge_solver_work (pass/lec/fresh_solver.hpp);
//   - non-solver loops that used to poll a deadline (LEC setup: inlining,
//     proof preparation, sampling, ABC cone passes) charge a documented
//     number of units per step they perform.
//
// One tick is kUnitsPerTick units ("work millisecond"); one std::chrono
// "second" of this clock is a WORK UNIT of the user-facing budgets
// (formal.work_budget & co.), kUnitsPerTick * 1000 counted units. It is a
// fixed count everywhere; see kUnitsPerTick for how it relates to time.
//
// The counter is THREAD-LOCAL, so concurrent threads never perturb one
// another's budget; a forked child inherits the forking thread's value. A
// task handed to another thread must carry its base explicitly (Work_scope).
//
// Elapsed seconds remain STATS only, plus ONE loud watchdog per process
// (Work_watchdog): a livelock guard that FAILS the run naming the stage and
// the counters; it never produces a verdict or a quiet early exit.

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

namespace livehd {

struct work_clock {
  using rep                       = int64_t;
  using period                    = std::milli;
  using duration                  = std::chrono::duration<rep, period>;
  using time_point                = std::chrono::time_point<work_clock>;
  static constexpr bool is_steady = true;

  // Counted units per tick. Calibration (2026-12-02, the 128-core reference
  // host; LHD_WORK_TRACE prints units and wall per check): cvc5 spends its
  // resource units at very different rates by phase -- rewrite-dominated BMC
  // of picorv32 (174 checks, 75.3 M units in 198.8 s) 379 units/ms, the
  // CaDiCaL search of a 8/9-bit multiplier miter 40-55 units/ms (only every
  // 10th CaDiCaL terminator poll and each decision count). One tick is set to
  // 250 units: a work unit (1,000 ticks = 250,000 resource units) is ~0.66 s
  // of the realistic sequential LEC mix and up to ~5 s of pure SAT search.
  static constexpr int64_t kUnitsPerTick = 250;

  static int64_t& tls_units() noexcept {
    // Starts one tick past the epoch, so `now() + allowance` is never the
    // default time_point{} that callers read as "no allowance set".
    static thread_local int64_t units = kUnitsPerTick;
    return units;
  }
  // Process-wide total (all threads), for the watchdog message and stats only.
  static std::atomic<int64_t>& total_units() noexcept {
    static std::atomic<int64_t> total{0};
    return total;
  }
  static time_point now() noexcept { return time_point(duration(tls_units() / kUnitsPerTick)); }
  static int64_t    units() noexcept { return tls_units(); }
  static void       charge(int64_t units) noexcept {
    if (units > 0) {
      tls_units() += units;
      total_units().fetch_add(units, std::memory_order_relaxed);
    }
  }
  // Charge a number of ticks (a duration of this clock).
  static void              charge(duration d) noexcept { charge(d.count() * kUnitsPerTick); }
  static void              set_units(int64_t units) noexcept { tls_units() = units; }
  // Units for a duration of this clock (rlimit-per values, budgets).
  static constexpr int64_t units_of(duration d) noexcept { return d.count() * kUnitsPerTick; }
  static constexpr int64_t units_of_ms(int64_t ticks) noexcept { return ticks * kUnitsPerTick; }
};

// Run a task on THIS thread as if it continued from `base` (the dispatching
// thread's work_clock::units() captured at a deterministic point), and learn
// how much it spent. Restores the thread's previous value on exit, so a pool
// thread does not carry one task's work into the next.
class Work_scope {
public:
  explicit Work_scope(int64_t base) : saved_(work_clock::units()), base_(base) { work_clock::set_units(base); }
  ~Work_scope() { work_clock::set_units(saved_); }
  Work_scope(const Work_scope&)                      = delete;
  Work_scope&           operator=(const Work_scope&) = delete;
  [[nodiscard]] int64_t spent() const noexcept { return work_clock::units() - base_; }

private:
  int64_t saved_;
  int64_t base_;
};

// ONE loud watchdog per process. arm() starts a detached thread that, after
// `seconds` of WALL time, prints an error naming the option, the current stage
// and the counters, and exits the process with status 124 (forked workers
// watch their parent and die with it). It is a livelock / freeze guard only:
// nothing ever reads it to decide a result. Re-arming replaces the limit;
// seconds <= 0 disarms.
class Work_watchdog {
public:
  static void arm(std::string_view option, long long seconds) {
    auto& s = state();
    copy(s.option, option);
    s.limit_s.store(seconds, std::memory_order_relaxed);
    s.start_ns.store(now_ns(), std::memory_order_relaxed);
    if (seconds <= 0 || s.started.exchange(true)) {
      return;
    }
    s.pid = ::getpid();
    try {
      std::thread([] { run(); }).detach();
    } catch (...) {  // NOLINT(bugprone-empty-catch) -- no thread: no guard, never a different result
    }
  }
  // Name the stage a firing watchdog reports (a short literal-like label).
  static void                    stage(std::string_view name) { copy(state().stage, name); }
  // Extra counter text for the message (e.g. "def 3/12, 40 racers"); optional.
  static void                    detail(std::string_view text) { copy(state().detail, text); }
  [[nodiscard]] static long long limit_s() { return state().limit_s.load(std::memory_order_relaxed); }

private:
  struct State {
    std::atomic<long long> limit_s{0};
    std::atomic<long long> start_ns{0};
    std::atomic<bool>      started{false};
    pid_t                  pid = 0;
    char                   option[64]{};
    char                   stage[96]{};
    char                   detail[160]{};
  };
  static State& state() {
    static State* s = new State;  // leaked: the detached thread may run during exit
    return *s;
  }
  static long long now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  template <size_t N>
  static void copy(char (&dst)[N], std::string_view src) {
    const size_t n = std::min(src.size(), N - 1);
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
  }
  static void run() {
    auto& s = state();
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      const long long limit = s.limit_s.load(std::memory_order_relaxed);
      if (limit <= 0 || ::getpid() != s.pid) {
        continue;
      }
      const long long elapsed_s = (now_ns() - s.start_ns.load(std::memory_order_relaxed)) / 1000000000LL;
      if (elapsed_s < limit) {
        continue;
      }
      char      msg[640];
      const int n = std::snprintf(msg,
                                  sizeof msg,
                                  "error: watchdog %s=%lld fired after %lld s of wall time in stage '%s' (%lld work units "
                                  "counted%s%s). This is a livelock/freeze guard, NOT a verdict and not a budget: the run "
                                  "FAILS. Raise %s only if the work is legitimately that long; otherwise report a bug.\n",
                                  s.option,
                                  limit,
                                  elapsed_s,
                                  s.stage[0] ? s.stage : "unnamed",
                                  static_cast<long long>(work_clock::total_units().load(std::memory_order_relaxed)),
                                  s.detail[0] ? "; " : "",
                                  s.detail,
                                  s.option);
      if (n > 0) {
        [[maybe_unused]] auto w = ::write(2, msg, static_cast<size_t>(std::min<int>(n, sizeof msg - 1)));
      }
      ::_exit(124);
    }
  }
};

}  // namespace livehd
