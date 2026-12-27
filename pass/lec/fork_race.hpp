// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// ── Generic fork-per-method race harness (F3) ─────────────────────
// The shared parallel-proof primitive extracted from run_auto_portfolio's
// ind|bmc fork race so BOTH lec (Query_result method ladder) and verify
// (Verify_result strategy race) run over the same fork/pipe/poll/reap loop.
// Forks one child process per method; each runs its method closure, serializes
// its result over a pipe, and _exit()s (no atexit/dtors). The parent polls.
//
// DETERMINISTIC WINNER (owner rule 2026-12-02: no result may depend on which
// process happens to finish first under the host's load). Results are REVEALED
// in method-index order: result i is looked at (trust, resolve) only once every
// method j < i has finished and was revealed, so `trust`/`resolve` see the same
// sequence of states on any machine. The winner is the LOWEST-index result that
// `trust` accepts; methods after it are cancelled (SIGKILL) and their results,
// finished or not, are discarded. If no result is trustworthy, every child runs
// to completion and all results are collected for the caller to merge. Each
// method is bounded by its own deterministic work budget (cvc5 rlimit-per,
// livehd::work_clock), never by the race.
//
// WORK ACCOUNTING. Each child reports the livehd::work_clock units it spent;
// the parent charges its own work_clock the sum over the revealed methods (the
// winner and every method before it, or all of them), so a caller's shared
// work allowance keeps counting work done in its racers, deterministically.
//
// cvc5 cross-instance thread-safety is unverified, so methods race as PROCESSES
// (never threads). Children fork from a clean state (no cvc5 TermManager in the
// parent yet), so each builds its own solver — the CALLER MUST invoke this
// before constructing any cvc5 object in the parent.
//
// DEFERRED METHODS. `start_after_ms(i)` > 0 makes method i a fallback leg: it
// starts only once every method started so far has finished without a trusted
// result (never on elapsed time). Methods start in index order, so deferred
// ones go last. lec's combinational int-blast retry uses it: a miter the BV
// solve settles never pays for the second solver.
//
// NO WALL DEADLINE. The retired race deadline (formal.work_budget-derived, SIGKILL
// at a wall time) made the verdict depend on the host's load. A racer stuck in
// work cvc5 does not count (a preprocessing step that never spends resources)
// is caught only by the process watchdog (formal.watchdog_s), which FAILS the
// run naming the stage -- never a quiet Unknown. `deadline_ms` is ignored and
// kept only for the callers' signature; `budget_spent` stays all false.
//
// R must be default-constructible. `run_method(i)` runs method i and returns R
// (called ONLY in the forked child). `ser`/`deser` are the wire codec.
// `trust(i, r)` decides whether result i is a definitive winner. Returns
// forked=false when fork/pipe is unavailable so the caller runs its own
// in-process sequential fallback. A child that dies without a valid result
// leaves results[i] == R{} with done[i] == true (the caller tags it); a child
// the deadline killed leaves results[i] == R{}, done[i] == false and
// budget_spent[i] == true.
//
// TEST HOOKS. LHD_LEC_RACER_STALL_S=<secs> makes every racer sleep that long
// before running its method -- the stand-in for a slow or loaded host, which
// must change NO verdict (no wall deadline exists any more).
// LHD_LEC_RACER_SPEND_UNITS=<units> makes every racer spend that many work
// units (formal.work_budget units, charged to its work_clock and reported as
// its work) before running its method -- the deterministic stand-in for a
// preprocessing step that eats the racer's allowance, so the budget-exhausted
// path is testable end to end without any wall clock.
// LHD_LEC_RACER_STALL_ONLY=<i> limits both to racer i (verify: 0 = bmc-first).
// `racer_id_base` offsets that id for a caller that runs its methods as
// successive one-racer races (verify's cache-active path: bmc-first = 0, then
// ind-first = 1), so the hook names the same strategy on both paths.
//
// TIME SLICING. Admission (Job_manager: lhd.jobs, host load, memory) may run
// fewer racers than there are methods. A racer that never finishes before the
// deadline then held its slot for the whole race while a queued method -- the
// one that would have settled it in milliseconds -- was never started: a loaded
// `bazel test //...` leaves one slot per race, and a bmc arm deepening to the
// wall starved the induction arm that proves the design in 0.1 s (TIMEOUT-budget
// for a provable design). So when a method waits and no slot frees for a
// quantum (race_slice_quantum_ms), the parent SIGSTOPs the longest-running
// racer's group and hands ITS slot to the waiting method, round-robin. Never
// more racers RUN than admission allows; at most max(2, lhd.jobs) are RESIDENT
// (running or stopped), and each racer's memory share is sized for that.
//
// WHOLE-SUBTREE KILL. A racer is not always a leaf: the ABC cone pre-pass
// (cone_abc.cpp) forks an ABC child whose stall/deadline clocks only the racer
// enforces, and ABC rewriting/fraiging has no clock of its own. SIGKILLing just
// the racer pid reparented that grandchild to init, where it burned a core for
// minutes. So each racer leads its own process group and the parent kills the
// GROUP (kill_tree). Leaving lhd's group would in turn hide racers from an outer
// `killpg(lhd)` watchdog or a Ctrl-C, so each racer also watches its parent
// (watch_parent) and kills its own group the moment the parent is gone.

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "debug_env.hpp"
#include "host_mem.hpp"
#include "job_manager.hpp"
#include "process_group.hpp"
#include "query.hpp"
#include "work_clock.hpp"

namespace livehd::lec {

template <class R>
struct Race_result {
  bool forked = true;         // false => run the sequential fallback
  int winner = -1;            // first trustworthy method index, or -1
  long long elapsed_ms = 0;   // STATS: parent wall time of the whole race
  int64_t work_charged = 0;   // work_clock units charged to the caller (revealed racers)
  std::vector<R> results;     // per-method result (default R{} if a child died / was killed)
  std::vector<bool> done;     // whether method i produced any result
  std::vector<int64_t> work;  // work_clock units method i reported (0 = no result)
  // Why method i DIED without a valid result ("" = it did not): the decoded wait
  // status (child_death_cause). An out-of-memory death says "out of memory", so
  // the caller's undecided detail classifies TIMEOUT-memory; a crash says
  // "engine crash" (REFUTED-unexplained, a bug to report).
  std::vector<std::string> death;
  std::vector<bool> started, queued;
  std::vector<long long> arm_ms;
};

// Exit codes a forked solver child uses when an exception escaped its method:
// the child must never unwind into the parent's stack frames (it would go on
// running the caller's code as a second copy of the process), so it reports the
// escape through its exit status instead of a serialized result.
// std::bad_alloc, or a failed allocation the fatal-signal handler caught at the
// RLIMIT_AS cap (lhd_kernel_common's crash handler): the memory backstop denied
// an allocation.
inline constexpr int kChildExitBadAlloc = 86;
inline constexpr int kChildExitException = 87;  // any other exception escaped the method

// Decode why a forked solver child produced no valid result. `nsiblings` is how
// many children shared the memory budget (arm_child_share gives each a
// 1/nsiblings RLIMIT_AS share), `killed_by_us` that the parent itself sent the
// SIGKILL (the wall backstop -- the caller words that one). The memory cases
// say "out of memory" (TIMEOUT-memory); everything else is an engine crash.
//   - std::bad_alloc in the child, or a SIGSEGV the lhd crash handler caught with
//     the address space at its RLIMIT_AS cap (kChildExitBadAlloc): out of memory.
//   - SIGKILL the parent did not send: the OS / cgroup out-of-memory killer.
//   - SIGSEGV / SIGABRT / SIGBUS / SIGTRAP with the RLIMIT_AS backstop armed and
//     the child's peak RSS at >= 1/4 of its address-space share: malloc failed at
//     the backstop and a solver that does not null-check it died (cvc5/ABC/
//     CaDiCaL abort or fault instead of throwing). Far below the share it is a
//     genuine crash, never blamed on memory.
inline std::string child_death_cause(int status, const struct rusage& usage, int nsiblings, bool killed_by_us) {
  std::string why;
#ifdef __APPLE__
  const uint64_t peak = static_cast<uint64_t>(usage.ru_maxrss);
#else
  const uint64_t peak = static_cast<uint64_t>(usage.ru_maxrss) * 1024;
#endif
  const auto mib = [](uint64_t b) { return std::to_string(b >> 20) + " MiB"; };
  if (WIFEXITED(status)) {
    const int code = WEXITSTATUS(status);
    if (code == kChildExitBadAlloc) {
      return "out of memory: the memory backstop denied an allocation in the forked solver (std::bad_alloc, or a crash "
             "at the RLIMIT_AS cap; peak RSS "
             + mib(peak) + ")";
    }
    if (code == kChildExitException) {
      return "engine crash: an exception escaped the forked solver (exit " + std::to_string(code) + ")";
    }
    return code == 0 ? std::string{"engine crash: the forked solver exited without a serialized result"}
                     : "engine crash: the forked solver exited with status " + std::to_string(code);
  }
  if (!WIFSIGNALED(status)) {
    return "engine crash: the forked solver stopped without a result";
  }
  const int sig = WTERMSIG(status);
  why = "killed by signal " + std::to_string(sig);
  if (const char* sn = ::strsignal(sig); sn != nullptr) {
    why += std::string(" (") + sn + ")";
  }
  if (killed_by_us) {
    return why;
  }
  if (sig == SIGKILL) {
    return why + "; out of memory: a SIGKILL LiveHD did not send is the OS/cgroup out-of-memory killer (peak RSS " + mib(peak) + ")";
  }
  if (sig == SIGSEGV || sig == SIGABRT || sig == SIGBUS || sig == SIGTRAP) {
    struct rlimit lim{};
    uint64_t cap = 0;
    if (::getrlimit(RLIMIT_AS, &lim) == 0 && lim.rlim_cur != RLIM_INFINITY) {
      cap = static_cast<uint64_t>(lim.rlim_cur) / static_cast<uint64_t>(std::max(1, nsiblings));
    }
    if (cap != 0 && peak >= cap / 4) {
      return why + "; out of memory: the child reached the memory backstop (RLIMIT_AS share ~" + mib(cap) + ", peak RSS " + mib(peak)
             + ") and its solver died on a failed allocation";
    }
    return why + "; engine crash (peak RSS " + mib(peak) + (cap != 0 ? ", far below the " + mib(cap) + " memory backstop" : "") + "): a LiveHD bug to report";
  }
  return why + "; engine crash";
}

namespace race_detail {

inline void write_fd_all(int fd, const char* p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w <= 0) {
      if (w < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
}

using process_group::kill_tree;
using process_group::watch_parent;

// This process is a forked worker: it answers over its pipe and ends with _exit, so nothing it still holds has to be freed.
inline pid_t& worker_pid() {
  static pid_t pid = 0;
  return pid;
}
inline bool in_worker() { return worker_pid() == ::getpid(); }
inline void enter_worker(pid_t parent) {
  watch_parent(parent);
  worker_pid() = ::getpid();
}

// What a reaped worker used goes to the memory estimate of its class. One that was killed, or died, had not reached its peak.
inline void complete_lease(livehd::Job_slot& lease, int status, const struct rusage& usage) {
#ifdef __APPLE__
  constexpr uint64_t unit = 1;
#else
  constexpr uint64_t unit = 1024;
#endif
  lease.complete(static_cast<uint64_t>(usage.ru_maxrss) * unit, WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

inline void maybe_test_stall(int i) {
  if (const char* only = std::getenv("LHD_LEC_RACER_STALL_ONLY"); only != nullptr && *only != '\0') {
    if (std::strtol(only, nullptr, 10) != i) {
      return;  // stall just the named racer (e.g. 0 = verify's bmc-first)
    }
  }
  if (const char* s = std::getenv("LHD_LEC_RACER_STALL_S"); s != nullptr && *s != '\0') {
    const long secs = std::strtol(s, nullptr, 10);
    if (secs > 0) {
      ::sleep(static_cast<unsigned>(secs));  // a wall delay only: it must change no verdict
    }
  }
  if (const char* s = std::getenv("LHD_LEC_RACER_SPEND_UNITS"); s != nullptr && *s != '\0') {
    const long units = std::strtol(s, nullptr, 10);
    if (units > 0) {
      livehd::work_clock::charge(std::chrono::duration_cast<livehd::work_clock::duration>(std::chrono::seconds(units)));
    }
  }
}

// TEST HOOK: LHD_LEC_RACER_OOM=<i> makes racer i die out of memory (a
// std::bad_alloc before its method runs) -- the deterministic stand-in for a
// racer the RLIMIT_AS backstop kills, so the "one strategy produced no result"
// merge is testable without exhausting real memory.
inline void maybe_test_oom(int i) {
  if (const char* s = std::getenv("LHD_LEC_RACER_OOM"); s != nullptr && *s != '\0' && std::strtol(s, nullptr, 10) == i) {
    throw std::bad_alloc();
  }
}

inline void continue_tree(pid_t p) {
  if (p <= 0) {
    return;  // never kill(-1)/kill(0): that signals every process we can reach
  }
  ::kill(-p, SIGCONT);
  ::kill(p, SIGCONT);
}

}  // namespace race_detail

// How long a racer runs before a waiting method may take its slot (see TIME
// SLICING). A stop/continue costs microseconds, while every quantum a
// decisive arm waits is pure latency -- and one lec run races several times
// (per def, flat confirmation, retries), so a 2 s quantum turned a 1 s refute
// into 20 s on a loaded host. A very short race (<= 150 ms) keeps its first
// racers to itself.
inline long long race_slice_quantum_ms(long long deadline_ms) {
  if (deadline_ms <= 0) {
    return 500;
  }
  return std::clamp<long long>(deadline_ms / 32, 150, 500);
}

template <class R>
Race_result<R> fork_race(int nmethods, const std::function<R(int)>& run_method, const std::function<std::string(const R&)>& ser,
                         const std::function<bool(std::string_view, R&)>& deser, const std::function<bool(int, const R&)>& trust, long long deadline_ms = 0,
                         int racer_id_base = 0, uint64_t job_units = 1, const std::function<int(int)>& stall_id = {},
                         const std::function<int(const Race_result<R>&)>& resolve = {}, const std::function<uint64_t(int)>& work_units = {},
                         const std::function<long long(int)>& start_after_ms = {}) {
  auto& manager = livehd::Job_manager::global();
  livehd::Job_manager::Yield parent_slot(manager);
  Race_result<R> out;
  out.started.assign(nmethods, false);
  out.queued.assign(nmethods, false);
  out.arm_ms.assign(nmethods, 0);
  std::vector<long long> started_at(nmethods, 0);
  out.results.assign(static_cast<size_t>(nmethods), R{});
  out.done.assign(static_cast<size_t>(nmethods), false);
  out.death.assign(static_cast<size_t>(nmethods), std::string{});
  out.work.assign(static_cast<size_t>(nmethods), 0);
  (void)deadline_ms;  // no race deadline: see NO WALL DEADLINE
  const auto t0 = std::chrono::steady_clock::now();
  auto ms = [&t0]() { return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()); };

  std::vector<int> rfd(nmethods, -1), wfd(nmethods, -1);
  std::vector<pid_t> pid(nmethods, -1);
  bool fork_ok = true;
  const pid_t self = ::getpid();
  std::vector<livehd::Job_slot> leases(nmethods);
  // TIME SLICING state: `stopped` racers wait in `parked` (FIFO) for a slot;
  // `slice_at` is when a racer last got the CPU.
  const int resident_cap = static_cast<int>(std::max(2u, manager.ceiling()));
  const int share_ways = std::min(nmethods, resident_cap);
  const long long quantum = race_slice_quantum_ms(0);
  std::vector<bool> stopped(nmethods, false);
  std::vector<long long> slice_at(nmethods, 0);
  std::vector<int> parked;
  // INHERITED CAPACITY. A race in a nested process (a racer, or the ABC helper
  // a racer forks) runs for a caller that is blocked until the race ends, so
  // the caller's capacity belongs to the race: it always keeps one racer
  // running, on an unadmitted token that time slicing rotates like a lease.
  // Without it a nested race whose caller held no slot it could yield (the
  // helper owns none; its racer parent does) waited for slots held by the very
  // racers blocked on it, and burned its whole deadline doing nothing.
  const bool nested = manager.nested();
  int inherited = -1;  // the racer holding the token
  auto units_of = [&](int i) { return work_units ? work_units(i) : job_units; };
  auto resident = [&]() {
    int n = 0;
    for (int i = 0; i < nmethods; ++i) {
      n += out.started[i] && !out.done[i] ? 1 : 0;
    }
    return n;
  };
  auto running = [&]() {
    int n = 0;
    for (int i = 0; i < nmethods; ++i) {
      n += out.started[i] && !out.done[i] && !stopped[i] ? 1 : 0;
    }
    return n;
  };
  auto launch = [&](int i, livehd::Job_slot given = {}, bool inherit = false) {
    auto lease = given || inherit ? std::move(given) : manager.try_acquire(livehd::Job_class::formal_arm, units_of(i), 0, !out.queued[i]);
    if (!lease && !inherit) {
      out.queued[i] = true;
      return false;
    }
    int p[2];
    if (::pipe(p) != 0) {
      fork_ok = false;
      return false;
    }
    rfd[i] = p[0];
    wfd[i] = p[1];
    pid_t c = ::fork();
    if (c < 0) {
      fork_ok = false;
      return false;
    }
    if (c == 0) {
      lease.adopt(::getpid());          // claim before nested dispatch can yield this slot
      race_detail::enter_worker(self);  // own group + die with the parent (see WHOLE-SUBTREE KILL)
      // child i: keep only its own write fd (the parent already closed every
      // earlier child's write end), run its method, serialize, _exit.
      for (int j = 0; j <= i; ++j) {
        if (rfd[j] >= 0) {
          ::close(rfd[j]);
        }
        if (j != i && wfd[j] >= 0) {
          ::close(wfd[j]);
        }
      }
      // Take only a 1/nmethods share of the process memory budget. RLIMIT_AS is
      // per-process and inherited, so without this every racer may allocate the
      // WHOLE budget and the tree totals nmethods x budget -- the host-killing
      // case the backstop exists to prevent. A child that outgrows its share dies
      // and reports no result, which the parent already tags as Unknown (never a
      // false verdict). Must happen before run_method builds any cvc5 object.
      // Sized by how many racers can be RESIDENT at once (TIME SLICING), not
      // just running: a stopped racer keeps its memory.
      if (const uint64_t share = livehd::cost::arm_child_share(share_ways); share != 0 && livehd::debug::env<"LHD_MEMORY_DEBUG">() != nullptr) {
        std::fprintf(stderr, "lec: racer %d/%d capped (RLIMIT_AS = %llu MiB)\n", i, nmethods, static_cast<unsigned long long>(share >> 20));
      }
      // Nothing may unwind out of the child: it would continue in the CALLER's
      // frames as a second copy of the process. An escape exits with a code
      // the parent decodes (child_death_cause).
      try {
        const int64_t work0 = livehd::work_clock::units();
        race_detail::maybe_test_stall(stall_id ? stall_id(i) : racer_id_base + i);
        race_detail::maybe_test_oom(stall_id ? stall_id(i) : racer_id_base + i);
        R r = run_method(i);
        // Payload = serialized result + the 8-byte work count this racer spent.
        std::string body = ser(r);
        const int64_t spent = livehd::work_clock::units() - work0;
        body.append(reinterpret_cast<const char*>(&spent), sizeof spent);
        std::string blob = frame_blob(body);
        race_detail::write_fd_all(wfd[i], blob.data(), blob.size());
      } catch (const std::bad_alloc&) {
        ::_exit(kChildExitBadAlloc);
      } catch (...) {
        ::_exit(kChildExitException);
      }
      ::close(wfd[i]);
      ::_exit(0);
    }
    out.started[i] = true;
    started_at[i] = ms();
    slice_at[i] = started_at[i];
    leases[i] = std::move(lease);
    leases[i].adopt(c, units_of(i));
    if (inherit) {
      inherited = i;
    }
    pid[i] = c;
    ::setpgid(c, c);  // also here: the group must exist before any kill_tree(c)
    ::close(wfd[i]);  // parent never writes
    wfd[i] = -1;
    return true;
  };
  // Give a parked (stopped) racer a slot and let it run again.
  auto resume = [&](int j, livehd::Job_slot lease, bool inherit = false) {
    leases[j] = std::move(lease);
    leases[j].adopt(pid[j], units_of(j));
    if (inherit) {
      inherited = j;
    }
    stopped[j] = false;
    slice_at[j] = ms();
    race_detail::continue_tree(pid[j]);
  };
  int next = 0;
  // A DEFERRED method (start_after_ms(i) > 0) is a fallback leg: it starts only
  // when every racer started so far has finished (and none won: the loop stops
  // at a winner). Never on elapsed time.
  auto due = [&](int i) {
    if (!start_after_ms || start_after_ms(i) <= 0) {
      return true;
    }
    for (int j = 0; j < nmethods; ++j) {
      if (out.started[j] && !out.done[j]) {
        return false;
      }
    }
    return true;
  };
  // Start new methods while admission allows, then let parked racers back in.
  auto admit_all = [&]() {
    while (fork_ok && next < nmethods && resident() < resident_cap && due(next) && launch(next)) {
      ++next;
    }
    while (fork_ok && !parked.empty()) {
      auto lease = manager.try_acquire(livehd::Job_class::formal_arm, units_of(parked.front()), 0, false);
      if (!lease) {
        break;
      }
      resume(parked.front(), std::move(lease));
      parked.erase(parked.begin());
    }
    // Nested and nothing runs (admission refused everything): the caller's
    // capacity starts the next method, or lets a parked racer back in.
    if (nested && fork_ok && running() == 0) {
      if (next < nmethods && resident() < resident_cap && due(next)) {
        if (launch(next, {}, true)) {
          ++next;
        }
      } else if (!parked.empty()) {
        resume(parked.front(), {}, true);
        parked.erase(parked.begin());
      }
    }
  };
  // No slot is free and a method waits: once the longest-running racer has had
  // a whole quantum, stop it and hand its slot (or the inherited token) to the
  // waiting method.
  auto rotate = [&]() {
    const bool fresh = next < nmethods && resident() < resident_cap && due(next);
    if (!fork_ok || (!fresh && parked.empty())) {
      return;
    }
    const long long now = ms();
    int victim = -1;
    for (int i = 0; i < nmethods; ++i) {
      if (pid[i] > 0 && !out.done[i] && !stopped[i] && (leases[i] || i == inherited) && now - slice_at[i] >= quantum
          && (victim < 0 || slice_at[i] < slice_at[victim])) {
        victim = i;
      }
    }
    if (victim < 0 || !manager.suspend_child(pid[victim])) {
      return;  // nobody's quantum is up, or the victim just exited (its EOF frees the slot)
    }
    stopped[victim] = true;
    const bool token = victim == inherited;
    if (token) {
      inherited = -1;
    }
    auto lease = std::move(leases[victim]);
    if (fresh) {
      if (launch(next, std::move(lease), token)) {
        ++next;
      }
    } else {
      resume(parked.front(), std::move(lease), token);
      parked.erase(parked.begin());
    }
    parked.push_back(victim);
  };
  admit_all();

  if (!fork_ok) {
    for (int j = 0; j < nmethods; ++j) {
      if (rfd[j] >= 0) {
        ::close(rfd[j]);
      }
      if (wfd[j] >= 0) {
        ::close(wfd[j]);
      }
      if (pid[j] > 0) {
        race_detail::kill_tree(pid[j]);
        int st = 0;
        while (::waitpid(pid[j], &st, 0) < 0 && errno == EINTR) {
        }
      }
    }
    out.forked = false;
    return out;
  }

  std::vector<std::string> bufs(nmethods);
  int remaining = nmethods;
  // Results finished (EOF) but not yet revealed wait here until every lower
  // index is revealed: the deterministic order (see DETERMINISTIC WINNER).
  std::vector<bool> finished(nmethods, false);
  int revealed = 0;
  auto masked = [&]() {  // the state as of the revealed prefix only
    Race_result<R> view = out;
    for (int j = revealed; j < nmethods; ++j) {
      view.done[j] = false;
      view.results[j] = R{};
      view.death[j].clear();
    }
    return view;
  };
  auto reveal = [&]() {
    while (revealed < nmethods && out.winner < 0 && finished[revealed]) {
      const int i = revealed++;
      if (trust(i, out.results[i])) {
        out.winner = i;
      } else if (resolve) {
        out.winner = resolve(masked());
      }
    }
  };
  while (remaining > 0 && out.winner < 0) {
    // Address-space limits cannot bound allocations inside already
    // reserved arenas. Stop the entire outstanding race on measured
    // process-tree exhaustion, including parked and nested workers.
    if (livehd::cost::process_tree_over_budget()) {
      for (int i = 0; i < nmethods; ++i) {
        if (!out.done[i]) {
          out.death[i] = "out of memory: solver process tree exceeded lhd.ram_max_gb";
        }
      }
      break;  // normal subtree cancellation and reaping below
    }
    admit_all();
    rotate();
    if (!fork_ok) {
      break;
    }
    // The 10 ms poll is only an admission re-check cadence while a method
    // waits for a slot; a child's EOF wakes the poll immediately.
    const bool waiting = next < nmethods || !parked.empty();
    const int wait_ms = waiting ? 10 : 100;  // recheck the memory sample even with no pipe traffic
    std::vector<struct pollfd> pfds;
    std::vector<int> map;
    for (int i = 0; i < nmethods; ++i) {
      if (!out.done[i]) {
        struct pollfd pf;
        pf.fd = rfd[i];
        pf.events = POLLIN;
        pf.revents = 0;
        pfds.push_back(pf);
        map.push_back(i);
      }
    }
    int pr = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), wait_ms);
    if (pr == 0) {
      continue;  // nothing yet; the top of the loop re-checks the deadline
    }
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    for (size_t k = 0; k < pfds.size() && out.winner < 0; ++k) {
      if (pfds[k].revents == 0) {
        continue;
      }
      int i = map[k];
      char tmp[8192];
      ssize_t n = ::read(rfd[i], tmp, sizeof tmp);
      if (n > 0) {
        bufs[i].append(tmp, static_cast<size_t>(n));
        continue;  // worker may still be writing; EOF (n==0) marks done
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      int status = 0;
      struct rusage usage{};
      while (::wait4(pid[i], &status, 0, &usage) < 0 && errno == EINTR) {
      }
      race_detail::complete_lease(leases[i], status, usage);
      manager.reap_tree(pid[i]);
      pid[i] = -1;
      out.done[i] = true;
      if (inherited == i) {
        inherited = -1;  // the token is free again (admit_all re-grants it)
      }
      out.arm_ms[i] = ms() - started_at[i];
      --remaining;
      // A parked racer can still die (the OS out-of-memory killer): it must
      // never be "resumed" through a stale pid.
      stopped[i] = false;
      std::erase(parked, i);
      std::string_view payload;
      int64_t spent = 0;
      if (unframe_blob(bufs[i], payload) && payload.size() >= sizeof spent) {
        std::memcpy(&spent, payload.data() + payload.size() - sizeof spent, sizeof spent);
        payload.remove_suffix(sizeof spent);
      } else {
        payload = {};
      }
      if (payload.empty() || !deser(payload, out.results[i])) {
        out.results[i] = R{};  // truncated/absent frame: no result, never a partial verdict
        out.death[i] = child_death_cause(status, usage, share_ways, false);
        spent = 0;
      }
      out.work[i] = spent;
      finished[i] = true;
    }
    reveal();
  }
  // Methods after the winner lose, whether or not they already finished: what
  // the caller sees must not depend on which of them happened to be quicker.
  if (out.winner >= 0) {
    for (int i = out.winner + 1; i < nmethods; ++i) {
      out.done[i] = false;
      out.results[i] = R{};
      out.death[i].clear();
      out.work[i] = 0;
    }
  }
  for (int i = 0; i < nmethods; ++i) {
    if (out.done[i]) {
      out.work_charged += out.work[i];
    }
  }
  livehd::work_clock::charge(out.work_charged);
  // Reap: kill any worker still running (the losers after the winner)
  // together with everything it forked, wait on all (no zombies).
  for (int i = 0; i < nmethods; ++i) {
    if (pid[i] > 0) {
      race_detail::kill_tree(pid[i]);
    }
    if (rfd[i] >= 0) {
      ::close(rfd[i]);
    }
  }
  for (int i = 0; i < nmethods; ++i) {
    if (pid[i] > 0) {
      int st = 0;
      struct rusage usage{};
      while (::wait4(pid[i], &st, 0, &usage) < 0 && errno == EINTR) {
      }
      race_detail::complete_lease(leases[i], st, usage);
      manager.reap_tree(pid[i]);
    }
  }
  out.elapsed_ms = ms();
  for (int i = 0; i < nmethods; ++i) {
    if (out.started[i] && !out.done[i]) {
      out.arm_ms[i] = out.elapsed_ms - started_at[i];
    }
  }
  return out;
}

}  // namespace livehd::lec
