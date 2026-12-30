// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The host-wide lhd.ram_max_gb budget across PROCESSES (pass/cost/host_budget.cpp),
// end to end through the real probe, watchdog and RLIMIT_AS re-arm: two helper
// processes share one 768 MiB budget and each wants 60% of it. The first
// succeeds; the second is refused cleanly (malloc -> NULL, its admission
// ceiling below the request, the note naming the first's pid); once the first
// exits the second's allowance is raised back and the same allocation
// succeeds. The family is "the helpers of this test" (the test-root hook) so a
// concurrent lhd on the host cannot perturb it. Peak host memory ~500 MiB (the helpers hold
// their 460 MiB one after the other).

#include <sys/wait.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "gtest/gtest.h"
#include "host_mem.hpp"

namespace {
constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kBudget = 768;                    // MiB, the host-wide budget both helpers share
constexpr size_t kWant = (kBudget * kMiB) * 6 / 10;  // 60% of it

inline void keep_alive(void* p) { asm volatile("" : : "g"(p) : "memory"); }

bool touch_alloc(size_t bytes) {
  auto* p = static_cast<char*>(::malloc(bytes));
  if (p == nullptr) {
    return false;
  }
  for (size_t i = 0; i < bytes; i += 4096) {
    p[i] = 1;
  }
  keep_alive(p);
  return true;  // held until the helper exits
}

void put(int fd, char c) { (void)!::write(fd, &c, 1); }
char get(int fd) {
  char c = 0;
  return ::read(fd, &c, 1) == 1 ? c : 0;
}

// A helper: the same startup an lhd process does (budget, backstop, watchdog, options).
void helper_setup(pid_t root) {
  livehd::cost::set_lhd_family_root_for_test(root);
  livehd::cost::set_ram_max_bytes(kBudget * kMiB);
  (void)livehd::cost::install_memory_backstop();
  livehd::cost::start_memory_watchdog();
  // The host-wide allowance is opt-in since 2026-12-02 (lhd.ram_host_share); this smoke covers that mode. The other
  // processes count from here on, not from the next sample.
  livehd::cost::set_host_share(true);
}
}  // namespace

TEST(HostBudgetSmoke, SecondProcessIsRefusedThenAdmittedWhenTheFirstExits) {
  const pid_t root = ::getpid();
  int a_up[2], a_down[2], b_up[2], b_down[2];
  ASSERT_EQ(0, ::pipe(a_up));
  ASSERT_EQ(0, ::pipe(a_down));
  ASSERT_EQ(0, ::pipe(b_up));
  ASSERT_EQ(0, ::pipe(b_down));

  const pid_t a = ::fork();
  ASSERT_GE(a, 0);
  if (a == 0) {
    helper_setup(root);
    put(a_up[1], touch_alloc(kWant) ? 'y' : 'n');
    (void)get(a_down[0]);  // hold the memory until told to exit
    _exit(0);
  }
  ASSERT_EQ('y', get(a_up[0])) << "the first helper could not allocate 60% of an otherwise free budget";

  const pid_t b = ::fork();
  ASSERT_GE(b, 0);
  if (b == 0) {
    helper_setup(root);  // the synchronous first sample already sees the first helper
    const uint64_t ceiling = livehd::cost::configured_budget_bytes();
    const std::string note = livehd::cost::host_budget_note();
    char verdict = 'r';
    if (ceiling >= kWant) {
      verdict = 'c';  // admission would not refuse
    } else if (note.find("pid " + std::to_string(a)) == std::string::npos) {
      verdict = 'p';  // the diagnostic does not name the other process
    } else {
      void* p = ::malloc(kWant);
      keep_alive(p);  // an unobserved malloc may be elided and its null check folded to "succeeded"
      if (p != nullptr) {
        verdict = 'm';  // the soft RLIMIT_AS did not refuse
      }
    }
    put(b_up[1], verdict);
    (void)get(b_down[0]);                            // the first helper has exited and been reaped
    (void)livehd::cost::refresh_memory_allowance();  // what the watchdog does every ~400 ms
    _exit(livehd::cost::configured_budget_bytes() >= kWant && touch_alloc(kWant) ? 42 : 13);
  }
  const char verdict = get(b_up[0]);
  put(a_down[1], 'x');
  int status = 0;
  ASSERT_EQ(a, ::waitpid(a, &status, 0));
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  put(b_down[1], 'x');
  ASSERT_EQ(b, ::waitpid(b, &status, 0));
  EXPECT_EQ('r', verdict) << "c=admission ceiling not lowered, p=note does not name the first helper, m=allocation not refused";
  ASSERT_TRUE(WIFEXITED(status)) << "the second helper died on a signal instead of a clean refusal";
  EXPECT_EQ(42, WEXITSTATUS(status)) << "the allowance was not raised back after the first helper exited";
}
