// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "job_manager.hpp"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gtest/gtest.h"
using namespace livehd;
namespace {
Host_resources roomy() { return {.cpus = 8, .load = 0, .ram = 32ull << 30, .available = 24ull << 30, .rss = 1ull << 20}; }
TEST(JobManager, ReserveWholeBatchBeforeDispatch) {
  constexpr uint64_t gib = 1ull << 30;
  auto host = roomy();
  host.rss = 2 * gib;
  host.budget = 7 * gib;
  Job_manager manager([&] { return host; });
  manager.configure(8);
  const auto batch = [&](uint64_t target) { return manager.try_batch(Job_class::bsyn_region, 6, 1, 2 * gib, target); };
  {
    auto slots = batch(0);
    ASSERT_EQ(slots.size(), 2u);  // 2 GiB already resident + two more 2 GiB jobs
    EXPECT_FALSE(manager.owns_slot());
    EXPECT_FALSE(manager.try_acquire(Job_class::sim_compile, 1, 2 * gib));
    slots[0].attach();
    EXPECT_TRUE(manager.owns_slot());
    EXPECT_TRUE(batch(0).empty());
  }
  EXPECT_FALSE(manager.owns_slot());
  EXPECT_TRUE(batch(5 * gib).empty());  // no speculative launch for a single slot
  EXPECT_EQ(batch(6 * gib).size(), 2u);
  EXPECT_EQ(manager.resources().batch_room(6 * gib), 4 * gib);  // from the same measurement
  {
    auto held = manager.try_acquire(Job_class::sim_compile, 1, 2 * gib);
    held.detach();
    host.budget = 10 * gib;
    EXPECT_TRUE(batch(6 * gib).empty());  // another class has reserved memory but has yet to allocate it
    EXPECT_EQ(batch(0).size(), 3u);
    host.budget = 7 * gib;
  }
  host.rss += 2 * gib;  // a previous winner is still resident
  EXPECT_TRUE(batch(0).empty());
  host.rss = 2 * gib;
  host.budget = 0;
  host.available = 5 * gib;  // leave headroom on a 32 GiB host
  EXPECT_TRUE(batch(0).empty());
  host.available = 3 * gib;
  EXPECT_EQ(host.batch_room(0), 0u);
  host.available = 24 * gib;
  EXPECT_EQ(host.batch_room(host.rss), 0u);
  EXPECT_EQ(host.batch_room(0), 14 * gib);
  host.load = 8;
  EXPECT_TRUE(batch(0).empty());
  EXPECT_EQ(manager.stats()[static_cast<unsigned>(Job_class::bsyn_region)].active, 0u);
  host.load = 0;
  EXPECT_EQ(batch(0).size(), 6u);
}

TEST(JobManager, MixedClassesShareOneCeiling) {
  Job_manager manager(roomy);
  manager.configure(2);
  auto first = manager.acquire(Job_class::formal_arm), second = manager.acquire(Job_class::sim_compile);
  EXPECT_FALSE(manager.try_acquire(Job_class::bsyn_region));
  first.complete();
  auto third = manager.try_acquire(Job_class::bsyn_region);
  EXPECT_TRUE(third);
  EXPECT_EQ(manager.stats()[0].admitted, 1u);
}
TEST(JobManager, PlacementThreadSharesLeaveCapacityForMainAndCompetingJobs) {
  auto host = roomy();
  Job_manager manager([&] { return host; });
  manager.configure(5);
  auto wide = manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 3);
  ASSERT_TRUE(wide);
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 2));
  auto other = manager.try_acquire(Job_class::sim_compile);
  ASSERT_TRUE(other);
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1));
  EXPECT_TRUE(manager.try_acquire(Job_class::formal_arm));
  wide.complete();
  host.load = 7;
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 2));
  host.load = 0;
  host.available = 1;
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 2));
  host.available = 24ull << 30;
  EXPECT_TRUE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 3));
}
TEST(JobManager, AlwaysOneAndMeasuredMemoryAdmission) {
  auto host = roomy();
  host.ram = 16ull << 20;
  host.available = 8ull << 20;
  Job_manager manager([&] { return host; });
  manager.configure(8);
  auto first = manager.acquire(Job_class::formal_arm, 1, 128ull << 20);
  EXPECT_TRUE(first);
  EXPECT_FALSE(manager.try_acquire(Job_class::sim_compile));
  EXPECT_GT(manager.stats()[1].memory_waits, 0u);
  first.complete();
  EXPECT_TRUE(manager.try_acquire(Job_class::sim_compile));
}
TEST(JobManager, OwnLoadDoesNotDrainCapacityTwice) {
  auto host = roomy();
  host.cpus = 2;
  Job_manager manager([&] { return host; });
  manager.configure(2);
  auto first = manager.acquire(Job_class::formal_arm);
  host.load = 1;
  EXPECT_TRUE(manager.try_acquire(Job_class::sim_compile));
}
TEST(JobManager, PinnedWorkersShareMachineLoadButRespectAffinity) {
  auto host = roomy();
  host.cpus = 4;
  host.online_cpus = 32;
  host.load = 12;
  Job_manager manager([&] { return host; });
  manager.configure(8);
  EXPECT_EQ(manager.try_batch(Job_class::place_explore, 8, 1, 1 << 20, 0).size(), 4u);
  EXPECT_TRUE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 3));
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1, 4));
  host.load = 30;
  EXPECT_EQ(manager.try_batch(Job_class::place_explore, 4, 1, 1 << 20, 0).size(), 2u);
  host.load = 30.5;
  EXPECT_TRUE(manager.try_batch(Job_class::place_explore, 4, 1, 1 << 20, 0).empty());
  EXPECT_FALSE(manager.try_acquire(Job_class::place_explore, 1, 0, true, 1));
}
TEST(JobManager, MemoryPredictionLearnsAndQueues) {
  Job_manager manager(roomy);
  manager.configure(1);
  auto first = manager.acquire(Job_class::formal_arm, 64);
  auto before = manager.stats()[0].bytes_per_unit;
  // acquire() has no wall deadline any more (owner rule 2026-12-02): a full
  // manager refuses a non-blocking try instead.
  EXPECT_FALSE(manager.try_acquire(Job_class::sim_compile, 1, 0));
  first.complete(96ull << 20);
  EXPECT_GT(manager.stats()[0].bytes_per_unit, before);
}
TEST(JobManager, SmallJobsDoNotSetTheMemoryOfLargeOnes) {
  auto host = roomy();
  Job_manager manager([&] { return host; });
  manager.configure(8);
  // Within the fixed part of a prediction: nothing to learn per unit.
  for (int k = 0; k < 20; ++k) {
    auto small = manager.acquire(Job_class::formal_arm, 1);
    small.complete(host.rss + (40ull << 20));
  }
  EXPECT_LE(manager.stats()[0].bytes_per_unit, 256);
  // One small job that needed 1 GiB, and other work that grew this process.
  auto odd = manager.acquire(Job_class::formal_arm, 700);
  odd.complete(host.rss + (1ull << 30));
  constexpr uint64_t large = 600'000;
  EXPECT_LT(manager.stats()[0].predicted_bytes(large), 8ull << 30);
  // Large jobs do set it: half of the measured value or more after two of them.
  for (int k = 0; k < 2; ++k) {
    auto job = manager.acquire(Job_class::formal_arm, large);
    job.complete(host.rss + (12ull << 30));
  }
  EXPECT_GT(manager.stats()[0].predicted_bytes(large), 6ull << 30);
  EXPECT_LT(manager.stats()[0].predicted_bytes(large), 14ull << 30);
}
TEST(JobManager, StoppedJobsOnlyRaiseTheMemoryEstimate) {
  auto host = roomy();
  Job_manager manager([&] { return host; });
  manager.configure(8);
  constexpr uint64_t units = 600'000;
  for (int k = 0; k < 2; ++k) {
    auto job = manager.acquire(Job_class::formal_arm, units);
    job.complete(host.rss + (2ull << 30));
  }
  const auto learned = manager.stats()[0].bytes_per_unit;
  // The losers of a race are killed early, and are larger than the winner.
  for (int k = 0; k < 20; ++k) {
    auto loser = manager.acquire(Job_class::formal_arm, 6 * units);
    loser.complete(host.rss + (static_cast<uint64_t>(k % 2) << 28), false);
  }
  EXPECT_EQ(manager.stats()[0].bytes_per_unit, learned);
  auto big = manager.acquire(Job_class::formal_arm, units);
  big.complete(host.rss + (8ull << 30), false);
  EXPECT_GT(manager.stats()[0].bytes_per_unit, learned);
}
TEST(JobManager, ASlotCountsTheJobItWasHandedTo) {
  auto host = roomy();
  Job_manager manager([&] { return host; }), direct([&] { return host; });
  auto slot = manager.acquire(Job_class::formal_arm, 6'000'000);
  slot.adopt(getpid(), 1'000'000);
  slot.complete(host.rss + (4ull << 30));
  auto same = direct.acquire(Job_class::formal_arm, 1'000'000);
  same.complete(host.rss + (4ull << 30));
  EXPECT_EQ(manager.stats()[0].bytes_per_unit, direct.stats()[0].bytes_per_unit);
}
TEST(JobManager, YieldPreventsNestedJobDeadlock) {
  Job_manager manager(roomy);
  manager.configure(1);
  auto outer = manager.acquire(Job_class::formal_arm);
  {
    Job_manager::Yield yield(manager);
    auto inner = manager.try_acquire(Job_class::formal_arm);
    EXPECT_TRUE(inner);
  }
  EXPECT_EQ(manager.stats()[0].active, 1u);
}
TEST(JobManager, KilledChildSlotIsRecoveredByParent) {
  Job_manager manager(roomy);
  manager.configure(1);
  auto slot = manager.acquire(Job_class::formal_arm);
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (!child) {
    if (manager.try_acquire(Job_class::sim_compile)) {
      _exit(1);
    }
    pause();
    _exit(2);
  }
  slot.adopt(child);
  kill(child, SIGKILL);
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  slot.complete();
  manager.reap_tree(child);
  EXPECT_TRUE(manager.try_acquire(Job_class::sim_compile));
}
TEST(JobManager, KilledModifierCannotWedgeSharedAdmission) {
  Job_manager manager(roomy);
  manager.configure(1);
  for (int attempt = 0; attempt < 8; ++attempt) {
    const auto child = fork();
    ASSERT_GE(child, 0);
    if (!child) {
      for (;;) {
        auto slot = manager.try_acquire(Job_class::formal_arm);
      }
    }
    usleep(2000);
    kill(child, SIGKILL);
    // fork_race can release a sibling's lease before it waits on this
    // worker. The lock must be recoverable while the owner is a zombie.
    siginfo_t info{};
    ASSERT_EQ(waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOWAIT), 0);
    (void)manager.stats();
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status));
    manager.reap_tree(child);
    auto slot = manager.try_acquire(Job_class::sim_compile, 1, 0);
    ASSERT_TRUE(slot);
    EXPECT_EQ(manager.stats()[0].active, 0u);
  }
}

TEST(JobManager, YieldDoesNotPausePeerProcessLeases) {
  Job_manager manager(roomy);
  manager.configure(2);
  auto peer = manager.acquire(Job_class::formal_arm);
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (!child) {
    pause();
    _exit(0);
  }
  peer.adopt(child);
  auto own = manager.acquire(Job_class::sim_compile);
  {
    Job_manager::Yield yield(manager);
    EXPECT_EQ(manager.stats()[0].active, 1u);
    EXPECT_EQ(manager.stats()[1].active, 0u);
    auto nested = manager.try_acquire(Job_class::bsyn_region);
    EXPECT_TRUE(nested);
  }
  EXPECT_EQ(manager.stats()[0].active, 1u);
  EXPECT_EQ(manager.stats()[1].active, 1u);
  kill(child, SIGKILL);
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  peer.complete();
}

// A nested scheduler can live in a helper in the racer's process group.
// Its workers run in other groups. Stopping the scheduler would strand
// their reservations until a slot becomes free to resume the scheduler.
TEST(JobManager, TimeSliceLeavesNestedDispatcherAbleToReapWorkers) {
  Job_manager manager(roomy);
  manager.configure(2);
  int ready[2], proceed[2];
  ASSERT_EQ(pipe(ready), 0);
  ASSERT_EQ(pipe(proceed), 0);
  auto racer = manager.acquire(Job_class::formal_arm);
  const auto child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    close(ready[0]);
    close(proceed[1]);
    if (setpgid(0, 0) != 0) {
      _exit(1);
    }
    const auto helper = fork();
    if (helper == 0) {
      char go;
      {
        Job_manager::Yield dispatch(manager);
        auto worker = manager.acquire(Job_class::formal_arm);
        if (write(ready[1], "a", 1) != 1 || read(proceed[0], &go, 1) != 1) {
          _exit(1);
        }
      }
      _exit(write(ready[1], "b", 1) == 1 && read(proceed[0], &go, 1) == 1 ? 0 : 1);
    }
    close(ready[1]);
    close(proceed[0]);
    int status = 0;
    _exit(helper > 0 && waitpid(helper, &status, 0) == helper && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1);
  }
  racer.adopt(child);
  close(ready[1]);
  close(proceed[0]);
  char phase;
  for (const auto expected : {'a', 'b'}) {
    if (read(ready[0], &phase, 1) != 1) {
      ADD_FAILURE() << "helper exited before phase " << expected;
      break;
    }
    EXPECT_EQ(phase, expected);
    const bool stopped = manager.suspend_child(child);
    EXPECT_EQ(stopped, expected == 'b');
    if (stopped) {
      kill(-child, SIGCONT);
    }
    EXPECT_EQ(write(proceed[1], "x", 1), 1);
  }
  close(proceed[1]);
  close(ready[0]);
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

}  // namespace
