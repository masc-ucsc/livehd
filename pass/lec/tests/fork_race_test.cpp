// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// fork_race is DETERMINISTIC (owner rule 2026-12-02): results are revealed in
// method-index order, the LOWEST-index trusted result wins whatever finished
// first, results after the winner are discarded, a deferred method starts only
// after the earlier ones finished, and the parent's work_clock is charged the
// work its revealed racers reported. There is no wall deadline: a hung racer is
// the process watchdog's business (formal.watchdog_s). A cancelled racer takes
// its WHOLE subtree with it, and racers do not outlive a parent killed alone.

#include "fork_race.hpp"

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"

namespace {

using livehd::lec::fork_race;
using livehd::lec::race_deadline_ms;

// The wire codec of a trivial R: the payload is the int in decimal.
std::string ser(const int& v) { return std::to_string(v); }
bool deser(std::string_view b, int& v) {
  if (b.empty()) {
    return false;
  }
  v = std::stoi(std::string(b));
  return true;
}

long long ms_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
}

// No child of this process may be left behind: waitpid(-1) must report ECHILD.
void expect_no_children() {
  int st = 0;
  const pid_t p = ::waitpid(-1, &st, WNOHANG);
  EXPECT_EQ(p, -1) << "a racer was left unreaped (pid " << p << ")";
  EXPECT_EQ(errno, ECHILD);
}

// These cases test the race protocol independently of machine load. Admission
// under CPU/memory pressure is covered by JobManager's injected-probe tests.
class ForkRace : public testing::Test {
  livehd::Job_manager::Probe previous_;
  void SetUp() override {
    auto& manager = livehd::Job_manager::global();
    previous_ = manager.exchange_probe([] {
      auto h = livehd::host_resources();
      h.cpus = 4;
      h.load = 0;
      h.ram = 64ull << 30;
      h.available = 32ull << 30;
      return h;
    });
    manager.configure(4);
  }
  void TearDown() override {
    auto& manager = livehd::Job_manager::global();
    manager.exchange_probe(std::move(previous_));
    manager.configure(0);
  }
};

TEST_F(ForkRace, InheritedSnapshotCannotRejectChildWork) {
  livehd::cost::Host_usage usage;
  usage.ok = true;
  usage.mine = livehd::cost::host_budget_bytes();
  usage.others = usage.mine;
  (void)livehd::cost::apply_host_usage(usage);
  EXPECT_FALSE(livehd::cost::process_tree_over_budget());
  ++usage.mine;
  (void)livehd::cost::apply_host_usage(usage);
  EXPECT_TRUE(livehd::cost::process_tree_over_budget());
  const auto pid = ::fork();
  if (pid == 0) {
    ::_exit(livehd::cost::process_tree_over_budget() ? 1 : 0);
  }
  (void)livehd::cost::apply_host_usage({});
  ASSERT_GT(pid, 0);
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

TEST_F(ForkRace, ParentStopsSilentWorkersOnMeasuredTreeExhaustion) {
  auto run = [](int i) {
    if (i == 1) {
      ::sleep(4);
    }
    return 1 + i;
  };
  // The first result makes the parent see an over-budget sample while
  // the second worker still owns a pipe. No real memory pressure needed.
  auto trust = [](int i, const int&) {
    if (i == 0) {
      livehd::cost::Host_usage usage;
      usage.ok = true;
      usage.mine = livehd::cost::host_budget_bytes() + 1;
      (void)livehd::cost::apply_host_usage(usage);
    }
    return i == 1;
  };
  auto race = fork_race<int>(2, run, ser, deser, trust);
  (void)livehd::cost::apply_host_usage({});
  ASSERT_TRUE(race.forked);
  EXPECT_EQ(race.winner, -1);
  EXPECT_TRUE(race.started[1]);
  EXPECT_EQ(race.results[1], 0);
  EXPECT_NE(race.death[1].find("out of memory"), std::string::npos);
  EXPECT_NE(race.death[1].find("lhd.ram_max_gb"), std::string::npos);
  expect_no_children();
}

TEST_F(ForkRace, OneSlotRunsQueuedMethodsWithoutDeadlock) {
  livehd::Job_manager::global().configure(1);
  auto race = fork_race<int>(3, [](int i) { return i; }, ser, deser, [](int i, const int&) { return i == 2; }, 2000);
  EXPECT_EQ(race.winner, 2);
  EXPECT_TRUE(race.started[0] && race.started[1] && race.started[2]);
  expect_no_children();
}
// The winner never depends on which racer is quicker on this host.
TEST_F(ForkRace, LowestIndexTrustedResultWinsWhateverFinishedFirst) {
  for (const int slow : {0, 1}) {  // either racer may be the slow one: the answer is the same
    auto run = [slow](int i) -> int {
      if (i == slow) {
        ::usleep(400000);
      }
      return 50 + i;
    };
    auto race = fork_race<int>(2, run, ser, deser, [](int, const int&) { return true; });
    ASSERT_TRUE(race.forked);
    EXPECT_EQ(race.winner, 0) << "slow=" << slow;
    EXPECT_EQ(race.results[0], 50);
    EXPECT_FALSE(race.done[1]) << "a result after the winner is discarded, finished or not";
    EXPECT_EQ(race.results[1], 0);
  }
  expect_no_children();
}

// trust/resolve see the revealed prefix only, in index order.
TEST_F(ForkRace, ResolveSeesOnlyTheRevealedPrefix) {
  auto run = [](int i) -> int {
    if (i == 0) {
      ::usleep(300000);  // racer 1 finishes first; it must not be looked at before racer 0
    }
    return 60 + i;
  };
  std::vector<int> seen;
  auto resolve = [&seen](const livehd::lec::Race_result<int>& view) {
    int n = 0;
    for (size_t j = 0; j < view.done.size(); ++j) {
      n += view.done[j] ? 1 : 0;
    }
    seen.push_back(n);
    return -1;
  };
  auto race = fork_race<int>(2, run, ser, deser, [](int, const int&) { return false; }, 0, 0, 1, {}, resolve);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[0], 1) << "the first reveal is racer 0 alone";
  EXPECT_EQ(seen[1], 2);
  expect_no_children();
}

// The parent's work_clock counts the work of the revealed racers only.
TEST_F(ForkRace, RevealedRacersWorkIsChargedToTheParent) {
  auto run = [](int i) -> int {
    livehd::work_clock::charge(int64_t{1000} * (i + 1));
    return i;
  };
  const auto w0 = livehd::work_clock::units();
  auto race = fork_race<int>(3, run, ser, deser, [](int, const int&) { return false; });
  EXPECT_EQ(race.work_charged, 1000 + 2000 + 3000);
  EXPECT_EQ(livehd::work_clock::units() - w0, 6000);
  const auto w1 = livehd::work_clock::units();
  auto race2 = fork_race<int>(3, run, ser, deser, [](int i, const int&) { return i == 1; });
  EXPECT_EQ(race2.winner, 1);
  EXPECT_EQ(race2.work_charged, 1000 + 2000) << "racer 2 lost: its work never reaches the parent";
  EXPECT_EQ(livehd::work_clock::units() - w1, 3000);
  expect_no_children();
}

// A deferred method is a fallback: it starts only when the earlier ones finished untrusted.
TEST_F(ForkRace, DeferredMethodStartsOnlyAfterTheEarlierOnesFinish) {
  auto defer = [](int i) -> long long { return i == 1 ? 1 : 0; };
  auto race = fork_race<int>(2, [](int i) { return i; }, ser, deser, [](int i, const int&) { return i == 0; }, 0, 0, 1, {}, {}, {}, defer);
  EXPECT_EQ(race.winner, 0);
  EXPECT_FALSE(race.started[1]) << "the fallback leg ran although the first one settled";
  auto race2 = fork_race<int>(2, [](int i) { return i; }, ser, deser, [](int i, const int&) { return i == 1; }, 0, 0, 1, {}, {}, {}, defer);
  EXPECT_EQ(race2.winner, 1);
  EXPECT_TRUE(race2.started[1]);
  expect_no_children();
}

// The ABC cone helper shape: a racer (here the root, holding the only slot)
// forks a helper that owns no slot and runs a nested race while the racer
// waits for it. The helper's race must run on its blocked caller's capacity;
// it used to queue for the slot its own caller held, until its deadline.
TEST_F(ForkRace, NestedRaceRunsOnItsBlockedCallersCapacity) {
  auto& manager = livehd::Job_manager::global();
  manager.configure(1);
  auto slot = manager.try_acquire(livehd::Job_class::formal_arm);
  ASSERT_TRUE(slot);
  const pid_t helper = ::fork();
  ASSERT_GE(helper, 0);
  if (helper == 0) {
    const auto t0 = std::chrono::steady_clock::now();
    auto race = fork_race<int>(2, [](int i) { return i; }, ser, deser, [](int i, const int&) { return i == 1; }, 10000);
    const bool ok = race.forked && race.winner == 1 && ms_since(t0) < 5000;
    ::_exit(ok ? 0 : 1);
  }
  int st = 0;
  while (::waitpid(helper, &st, 0) < 0 && errno == EINTR) {
  }
  EXPECT_TRUE(WIFEXITED(st) && WEXITSTATUS(st) == 0) << "the nested race starved behind its own caller's slot";
  slot.complete();
  expect_no_children();
}

TEST_F(ForkRace, TrustedWinnerCancelsStalledLoser) {
  // A trusted LOWER-index winner kills the stuck higher-index loser at once.
  auto run = [](int i) -> int {
    if (i == 1) {
      ::sleep(30);
    }
    return 40 + i;
  };
  auto trust = [](int i, const int& r) { return i == 0 && r == 40; };
  auto t0 = std::chrono::steady_clock::now();
  auto race = fork_race<int>(2, run, ser, deser, trust);
  EXPECT_LT(ms_since(t0), 5000);
  EXPECT_EQ(race.winner, 0);
  EXPECT_EQ(race.results[0], 40);
  EXPECT_FALSE(race.done[1]);
  expect_no_children();
}

TEST_F(ForkRace, NormalRaceCollectsEveryResult) {
  auto run = [](int i) -> int { return 10 * (i + 1); };
  auto trust = [](int, const int&) { return false; };
  auto race = fork_race<int>(3, run, ser, deser, trust);
  for (int i = 0; i < 3; ++i) {
    EXPECT_TRUE(race.done[i]);
    EXPECT_EQ(race.results[i], 10 * (i + 1));
  }
  expect_no_children();
}

// True once `p` no longer exists (killed and reaped by whoever adopted it).
bool gone_within(pid_t p, int ms) {
  const auto t0 = std::chrono::steady_clock::now();
  while (ms_since(t0) < ms) {
    if (::kill(p, 0) != 0 && errno == ESRCH) {
      return true;
    }
    ::usleep(20000);
  }
  return false;
}

pid_t read_pid(int fd) {
  pid_t p = -1;
  if (::read(fd, &p, sizeof p) != static_cast<ssize_t>(sizeof p)) {
    return -1;
  }
  return p;
}

TEST_F(ForkRace, LoserKillTakesTheRacersGrandchildren) {
  // The losing racer forks a helper that runs on its own (the ABC cone-pass
  // child shape) and reports the helper's pid. Killing just the racer pid left
  // the helper reparented to init, burning a core for minutes. Cancelling a
  // loser must take its whole subtree.
  int p[2];
  ASSERT_EQ(::pipe(p), 0);
  auto run = [&p](int i) -> int {
    if (i == 0) {
      ::usleep(500000);  // the helper below exists by then
      return 1;
    }
    const pid_t g = ::fork();
    if (g == 0) {
      const pid_t me = ::getpid();
      if (::write(p[1], &me, sizeof me) != static_cast<ssize_t>(sizeof me)) {
        ::_exit(1);
      }
      ::sleep(30);
      ::_exit(0);
    }
    ::sleep(30);
    return 100 + i;
  };
  auto trust = [](int i, const int&) { return i == 0; };
  auto race = fork_race<int>(2, run, ser, deser, trust);
  ::close(p[1]);
  EXPECT_EQ(race.winner, 0);
  const pid_t g = read_pid(p[0]);
  ASSERT_GT(g, 0) << "racer 1 did not report its helper";
  EXPECT_TRUE(gone_within(g, 3000)) << "helper " << g << " outlived its cancelled racer (orphan)";
  ::kill(g, SIGKILL);  // never leak it past the test, whatever the verdict
  ::close(p[0]);
  expect_no_children();
}

TEST_F(ForkRace, RacersDieWithTheirParent) {
  // An outer watchdog that kills only the lhd process (or Ctrl-C reaching it)
  // must not leave racers running: they exit once their parent is gone.
  int p[2];
  ASSERT_EQ(::pipe(p), 0);
  const pid_t driver = ::fork();
  ASSERT_GE(driver, 0);
  if (driver == 0) {
    ::close(p[0]);
    auto run = [&p](int i) -> int {
      const pid_t me = ::getpid();
      if (::write(p[1], &me, sizeof me) != static_cast<ssize_t>(sizeof me)) {
        ::_exit(1);
      }
      ::sleep(30);
      return i;
    };
    auto trust = [](int, const int&) { return false; };
    (void)fork_race<int>(2, run, ser, deser, trust);
    ::_exit(0);
  }
  ::close(p[1]);
  const pid_t r0 = read_pid(p[0]);
  const pid_t r1 = read_pid(p[0]);
  ::close(p[0]);
  ASSERT_GT(r0, 0);
  ASSERT_GT(r1, 0);
  ::kill(driver, SIGKILL);
  int st = 0;
  while (::waitpid(driver, &st, 0) < 0 && errno == EINTR) {
  }
  EXPECT_TRUE(gone_within(r0, 3000)) << "racer " << r0 << " outlived its killed parent";
  EXPECT_TRUE(gone_within(r1, 3000)) << "racer " << r1 << " outlived its killed parent";
  ::kill(r0, SIGKILL);
  ::kill(r1, SIGKILL);
  expect_no_children();
}

// The wall-clock race deadlines are retired (owner rule 2026-12-02): both
// formulas answer 0 ("no deadline") for every option set.
TEST_F(ForkRace, RaceDeadlinesAreRetired) {
  using livehd::lec::verify_race_deadline_ms;
  livehd::lec::Lec_options o;
  for (const int budget : {0, 2, 60, 300}) {
    o.work_budget = budget;
    o.min_work = 20;
    EXPECT_EQ(race_deadline_ms(o), 0);
    EXPECT_EQ(verify_race_deadline_ms(o, 24), 0);
  }
}

// An exception that escapes a racer's method must never unwind into the
// caller's frames inside the child (the child would then run the rest of the
// parent's program as a second process). It exits with a decoded status
// instead: a std::bad_alloc is OUT OF MEMORY (TIMEOUT-memory at the top), any
// other escape an engine crash (REFUTED-unexplained). Ruling 2026-10-14: an
// out-of-memory run is caught and reported, never a crash.
TEST_F(ForkRace, EscapedExceptionsAreDecodedNotUnwound) {
  auto run = [](int i) -> int {
    if (i == 0) {
      throw std::bad_alloc();
    }
    throw std::runtime_error("boom");
  };
  auto race = fork_race<int>(2, run, ser, deser, [](int, const int&) { return false; });
  ASSERT_TRUE(race.forked);
  for (int i = 0; i < 2; ++i) {
    EXPECT_TRUE(race.done[i]);
    EXPECT_EQ(race.results[i], 0) << "a dead racer must carry NO result";
  }
  EXPECT_NE(race.death[0].find("out of memory"), std::string::npos) << race.death[0];
  EXPECT_NE(race.death[1].find("engine crash"), std::string::npos) << race.death[1];
  EXPECT_EQ(livehd::lec::undecided_outcome(race.death[0], false, false), livehd::lec::Outcome::Timeout_memory);
  EXPECT_EQ(livehd::lec::undecided_outcome(race.death[1], false, false), livehd::lec::Outcome::Refuted_unexplained);
  expect_no_children();
}

// The wait-status decoder on real children: a SIGKILL LiveHD did not send is
// the OS/cgroup out-of-memory killer; a tiny child that faults is a crash,
// never blamed on the memory backstop; the parent's own wall-backstop kill is
// left for the caller to word.
TEST(ChildDeath, DecodesMemoryKillsAndCrashes) {
  auto die = [](int how) {
    const pid_t c = ::fork();
    if (c == 0) {
      if (how == 0) {
        ::_exit(livehd::lec::kChildExitBadAlloc);
      }
      const int sig = how == 1 ? SIGKILL : SIGSEGV;
      ::signal(sig, SIG_DFL);
      ::kill(::getpid(), sig);
      ::_exit(3);
    }
    int status = 0;
    struct rusage usage{};
    while (::wait4(c, &status, 0, &usage) < 0 && errno == EINTR) {
    }
    return std::make_pair(status, usage);
  };
  const auto [oom_st, oom_ru] = die(0);
  EXPECT_NE(livehd::lec::child_death_cause(oom_st, oom_ru, 1, false).find("out of memory"), std::string::npos);
  const auto [kill_st, kill_ru] = die(1);
  const auto killed = livehd::lec::child_death_cause(kill_st, kill_ru, 1, false);
  EXPECT_NE(killed.find("out of memory"), std::string::npos) << killed;
  EXPECT_EQ(livehd::lec::child_death_cause(kill_st, kill_ru, 1, true).find("out of memory"), std::string::npos)
      << "the parent's own wall-backstop SIGKILL is a timeout, never memory";
  const auto [segv_st, segv_ru] = die(2);
  const auto crash = livehd::lec::child_death_cause(segv_st, segv_ru, 1, false);
  EXPECT_NE(crash.find("engine crash"), std::string::npos) << crash;
  EXPECT_EQ(livehd::lec::undecided_outcome(crash, false, false), livehd::lec::Outcome::Refuted_unexplained) << crash;
  expect_no_children();
}

}  // namespace
