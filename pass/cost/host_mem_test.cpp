// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// These are the numbers the ABC memory guard refuses on, so the properties that
// matter are the ones a silent unit-mismatch or a wrong syscall would break:
// RSS must be a live value in bytes, and the budget must never exceed physical.

#include "host_mem.hpp"

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

namespace {
constexpr uint64_t kMiB = 1024 * 1024;

// -c opt is allowed to elide an unobserved new[]/touch sequence entirely
// (heap elision), leaving RSS byte-for-byte unchanged; make the buffer
// observable so the pages really get committed.
inline void keep_alive(void* p) { asm volatile("" : : "g"(p) : "memory"); }
}  // namespace

TEST(HostMem, PhysicalRamIsPlausible) {
  const auto phys = livehd::cost::physical_ram_bytes();
  ASSERT_NE(0U, phys) << "no physical RAM reading: the guard would be unenforceable";
  EXPECT_GT(phys, uint64_t{256} * kMiB) << "implausibly small; a unit error (KiB read as bytes?)";
  EXPECT_LT(phys, uint64_t{64} << 40) << "implausibly large (>=64 TiB): a unit error";
}

TEST(HostMem, RssIsPlausibleAndInBytes) {
  const auto rss = livehd::cost::process_rss_bytes();
  ASSERT_NE(0U, rss);
  // A running gtest binary is megabytes, not kilobytes and not terabytes. This
  // is what catches ru_maxrss's bytes-on-Darwin / KiB-on-Linux trap.
  EXPECT_GT(rss, uint64_t{1} * kMiB);
  EXPECT_LT(rss, livehd::cost::physical_ram_bytes());
}

TEST(HostMem, PeakRssIsPlausibleAndInBytes) {
  const auto rss = livehd::cost::process_rss_bytes();
  const auto peak = livehd::cost::process_peak_rss_bytes();
  ASSERT_NE(0U, peak);
  EXPECT_GE(peak, rss);
  EXPECT_LT(peak, livehd::cost::physical_ram_bytes());
}

// The guard samples RSS to decide whether to keep translating, so a reading that
// does not respond to real allocation would let an oversize run through.
TEST(HostMem, RssTracksATouchedAllocation) {
  const auto before = livehd::cost::process_rss_bytes();

  constexpr size_t kBytes = 128 * 1024 * 1024;
  auto big = std::make_unique<char[]>(kBytes);
  for (size_t i = 0; i < kBytes; i += 4096) {
    big[i] = static_cast<char>(i);  // touch every page: RSS is resident, not reserved
  }
  keep_alive(big.get());

  const auto after = livehd::cost::process_rss_bytes();
  EXPECT_GT(after, before + (64 * kMiB)) << "RSS did not follow a 128 MiB touched allocation";
}

// lhd.ram_max_gb=auto: 80% of the host capped at the fixed per-process
// ceiling, never 0 on a real host (0 reads as "unenforceable, do not gate").
TEST(HostMem, DefaultRamMaxIsEightyPercentCappedAtTheProcessCeiling) {
  const auto phys = livehd::cost::physical_ram_bytes();
  ASSERT_NE(0U, phys);
  EXPECT_EQ(livehd::cost::default_ram_max_bytes(), std::min(phys / 5 * 4, livehd::cost::kDefaultProcessCeilingBytes));
  EXPECT_EQ(livehd::cost::configured_budget_bytes(), livehd::cost::default_ram_max_bytes());
}

// Work that runs side by side stays under 16 GiB, or half of a smaller machine, unless lhd.ram_max_gb says how much it may take.
TEST(HostMem, ParallelWorkStaysUnderSixteenGiBUnlessALimitIsSet) {
  constexpr uint64_t kGiB = 1024 * kMiB;
  using livehd::cost::parallel_ram_bytes;
  EXPECT_EQ(parallel_ram_bytes(0, 64 * kGiB), 16 * kGiB);
  EXPECT_EQ(parallel_ram_bytes(0, 16 * kGiB), 8 * kGiB);
  EXPECT_EQ(parallel_ram_bytes(24 * kGiB, 64 * kGiB), 18 * kGiB) << "a limit that ends the run needs room below it";
  EXPECT_EQ(parallel_ram_bytes(4 * kGiB, 64 * kGiB), 3 * kGiB);
  EXPECT_EQ(parallel_ram_bytes(48 * kGiB, 64 * kGiB), 32 * kGiB) << "never more than half of the machine";
  EXPECT_EQ(parallel_ram_bytes(0, 0), 0U);
  EXPECT_EQ(parallel_ram_bytes(), parallel_ram_bytes(0, livehd::cost::physical_ram_bytes()));

  using livehd::cost::parallel_ram_room;
  EXPECT_EQ(parallel_ram_room(16 * kGiB, 6 * kGiB, 0, 400 * kGiB), 10 * kGiB);
  EXPECT_EQ(parallel_ram_room(6 * kGiB, 8 * kGiB, 0, 400 * kGiB), 0U);
  EXPECT_EQ(parallel_ram_room(6 * kGiB, 2 * kGiB, 410 * kGiB, 406 * kGiB), 3 * kGiB) << "freed blocks stay mapped";
  EXPECT_EQ(parallel_ram_room(6 * kGiB, 2 * kGiB, 410 * kGiB, 411 * kGiB), 0U);
  EXPECT_GT(parallel_ram_room(0, 2 * kGiB, 0, 0), 1024 * kGiB) << "nothing is known";
}

// Every memory option is in GiB and takes a fraction: a small limit does not need a second unit.
TEST(HostMem, MemoryOptionsAreInGiB) {
  EXPECT_EQ(livehd::cost::gib_to_bytes("4"), uint64_t{4} << 30);
  EXPECT_EQ(livehd::cost::gib_to_bytes("0.25"), uint64_t{256} << 20);
  EXPECT_EQ(livehd::cost::gib_to_bytes("0.015625"), uint64_t{16} << 20);
  EXPECT_EQ(livehd::cost::gib_to_bytes("0"), uint64_t{0});
  EXPECT_EQ(livehd::cost::gib_to_bytes("1e-12"), uint64_t{1}) << "a tiny limit is not the 0 that means none";
  for (const auto* bad : {"", "lots", "-1", "4GB", "nan", "inf", "1e30"}) {
    EXPECT_FALSE(livehd::cost::gib_to_bytes(bad).has_value()) << bad;
  }
}

// phys_footprint is the jetsam metric: a live byte count that responds to real
// allocation. Threshold kept well below the allocation size because a prior
// test's freed-but-STICKY pages get partially reused (measured), so the growth
// for a fresh 128 MiB buffer can be materially less than 128 MiB.
TEST(HostMem, FootprintIsPlausibleAndTracksAllocation) {
  const auto before = livehd::cost::process_footprint_bytes();
  ASSERT_NE(0U, before);
  EXPECT_GT(before, uint64_t{1} * kMiB);
  EXPECT_LT(before, livehd::cost::physical_ram_bytes());

  constexpr size_t kBytes = 256 * 1024 * 1024;
  auto big = std::make_unique<char[]>(kBytes);
  for (size_t i = 0; i < kBytes; i += 4096) {
    big[i] = static_cast<char>(i);
  }
  keep_alive(big.get());
  EXPECT_GT(livehd::cost::process_footprint_bytes(), before + (32 * kMiB)) << "phys_footprint did not follow a 256 MiB touched allocation";
}

// A zero budget is nothing to enforce: never install a limit. Safe in-process
// (no state change).
TEST(HostMem, ArmZeroBudgetDoesNothing) { EXPECT_EQ(0U, livehd::cost::arm_address_space_limit(0)); }

// Real arming mutates a PROCESS-GLOBAL rlimit, so it is tested in a forked child:
// the parent's limit stays pristine and one test cannot perturb another. This is
// the p5 probe as a regression: arm a small budget, then a large allocation must
// be refused (RLIMIT_AS returns NULL for a big block on both platforms).
TEST(HostMem, ArmedLimitRefusesLargeAllocInChild) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) {
    const uint64_t limit = livehd::cost::arm_address_space_limit(uint64_t{256} << 20);  // 256 MiB headroom
    if (limit == 0) {
      _exit(10);  // arming itself failed -> distinguishable from "not enforced"
    }
    void* p = ::malloc(uint64_t{2} << 30);  // 2 GiB: far past the headroom
    if (p != nullptr) {
      // Touch a page so a lazy mapping actually commits; if this survives, the
      // limit did not enforce.
      *static_cast<volatile char*>(p) = 1;
      _exit(11);
    }
    _exit(42);  // correctly refused
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status)) << "child died on a signal instead of the clean NULL path";
  EXPECT_EQ(42, WEXITSTATUS(status)) << "armed RLIMIT_AS did not refuse a 2 GiB allocation (10=arm failed, 11=not enforced)";
}

// A lone child needs no share: it already inherits the parent's whole-budget cap,
// and re-arming at budget/1 would be a no-op anyway. Pure predicate, no fork.
TEST(HostMem, ChildShareIsANoOpForASingleChild) {
  EXPECT_EQ(0U, livehd::cost::arm_child_share(1));
  EXPECT_EQ(0U, livehd::cost::arm_child_share(0));
  EXPECT_EQ(0U, livehd::cost::arm_child_share(-1));
}

// THE REGRESSION THAT MATTERS. The whole point of arm_child_share is to TIGHTEN a
// cap the child already inherited -- and arm_address_space_limit deliberately
// refuses to touch an existing cap that is "already at least as strict", so a
// mistake here silently returns 0 and every racer keeps the full budget (the
// N x budget host-killer). Assert the second arming really is lower than the first.
TEST(HostMem, ChildShareTightensTheInheritedLimit) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(4096 * kMiB);
    const uint64_t parent_limit = livehd::cost::install_memory_backstop();  // Darwin: vsize + budget + VA slack
    if (parent_limit == 0) {
      _exit(10);  // could not arm at all
    }
    const uint64_t share_limit = livehd::cost::arm_child_share(4);  // still a strict 1/4-budget share
    if (share_limit == 0) {
      _exit(11);  // refused to re-arm -- the "already strict" guard swallowed it
    }
    if (share_limit >= parent_limit) {
      _exit(12);  // did not tighten
    }
    _exit(42);
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(42, WEXITSTATUS(status)) << "arm_child_share did not tighten the inherited cap "
                                        "(10=parent arm failed, 11=re-arm refused, 12=not tighter)";
}

// End to end: a child armed at its 1/4 share must actually be refused an
// allocation that its share cannot cover but the FULL budget could. This is the
// aggregate guarantee -- 4 racers x 256 MiB stays inside one 1 GiB budget.
TEST(HostMem, ChildShareEnforcesTheDividedBudget) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(1024 * kMiB);  // 1 GiB total => 256 MiB per racer
    if (livehd::cost::arm_child_share(4) == 0) {
      _exit(10);
    }
    void* p = ::malloc(uint64_t{512} << 20);  // 512 MiB: fits the budget, NOT the share
    if (p != nullptr) {
      *static_cast<volatile char*>(p) = 1;
      _exit(11);  // the share did not enforce
    }
    _exit(42);
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status)) << "child died on a signal instead of the clean NULL path";
  EXPECT_EQ(42, WEXITSTATUS(status)) << "a 512 MiB alloc survived a 256 MiB share (10=arm failed, 11=not enforced)";
}

// The wrapper resolves lhd.ram_max_gb and arms; a later replace may loosen the
// startup cap (the option is parsed after it). Forked so it never leaves a
// limit on the test process.
TEST(HostMem, InstallBackstopArmsFromRamMaxInChild) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(4096 * kMiB);  // 4 GiB headroom
    const uint64_t tight = livehd::cost::install_memory_backstop();
    if (tight == 0) {
      _exit(11);
    }
    livehd::cost::set_ram_max_bytes(8192 * kMiB);
    const uint64_t loose = livehd::cost::install_memory_backstop(true);
    _exit(loose > tight ? 42 : 12);
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(42, WEXITSTATUS(status)) << "install_memory_backstop did not arm under an explicit env budget";
}

// A run stopped by the cap still has to say so: the report gets a bounded
// reserve on top of whatever the process already maps, even when the cap was
// armed below that (a small lhd.ram_max_gb), and the cap stays enforced.
TEST(HostMem, ReportReserveIsUsableAndBounded) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0) << "fork failed";
  if (pid == 0) {
    if (livehd::cost::arm_address_space_limit(64 * kMiB) == 0) {
      _exit(10);
    }
    const auto map = [](uint64_t bytes) { return ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED; };
    for (int i = 0; map(kMiB); ++i) {
      if (i > 1024) {
        _exit(11);  // the cap did not enforce
      }
    }
    const uint64_t before = livehd::cost::address_space_limit_bytes();
    const uint64_t after = livehd::cost::grant_report_reserve();
    if (after <= before || after != livehd::cost::address_space_limit_bytes()) {
      _exit(12);
    }
    if (!map(16 * kMiB)) {
      _exit(13);  // no room to report
    }
    if (map(512 * kMiB)) {
      _exit(14);  // the reserve removed the cap
    }
    _exit(42);
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(42, WEXITSTATUS(status)) << "(10=arm failed, 11=not enforced, 12=not raised, 13=reserve unusable, 14=unbounded)";
}

TEST(HostMem, ConfiguredRamMaxIsClampedToPhysical) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(1 * kMiB);
    if (livehd::cost::configured_budget_bytes() != kMiB) {
      _exit(10);
    }
    livehd::cost::set_ram_max_bytes(uint64_t{1} << 60);  // far above any host
    if (livehd::cost::configured_budget_bytes() != livehd::cost::physical_ram_bytes()) {
      _exit(11);
    }
    livehd::cost::set_ram_max_bytes(0);
    _exit(livehd::cost::configured_budget_bytes() == livehd::cost::default_ram_max_bytes() ? 42 : 12);
  }
  int status = 0;
  ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(42, WEXITSTATUS(status));
}

// ---------------------------------------------------------------------------
// HOST-WIDE BUDGET (host_budget.cpp). The math is pure and tested with injected
// probes; the live re-arm is tested in forked children (process-global rlimit).

namespace {
using livehd::cost::Host_usage;
using livehd::cost::Lhd_role;
using livehd::cost::Process_row;

Host_usage usage_of(uint64_t others, uint64_t mine, uint64_t available = 0, uint64_t ram = 0) {
  Host_usage u;
  u.others = others;
  u.mine = mine;
  u.available = available;
  u.ram = ram;
  u.ok = true;
  return u;
}

int wait_child(pid_t pid) {
  int status = 0;
  if (::waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
}
}  // namespace

// Family = named lhd or a descendant of one; mine = self and its subtree (also
// a non-lhd child such as yosys, and an lhd child of mine); an lhd ANCESTOR of
// self is other. A ppid loop (pid reuse) must terminate.
TEST(HostBudget, ClassifiesTheLhdFamily) {
  const std::vector<Process_row> rows{
      {  1,   0, false}, // launchd / init
      {100,   1, false}, // a shell
      {200, 100,  true}, // self (lhd)
      {201, 200, false}, // yosys exec'd by self
      {202, 200,  true}, // a forked prover of self
      {300, 100,  true}, // another lhd
      {301, 300, false}, // its yosys
      {302, 300, false}, // its python wrapper ...
      {303, 302,  true}, //   ... running an lhd worker
      {400, 100, false}, // unrelated
      {600, 601, false}, // ppid loop, not lhd
      {601, 600, false},
  };
  const auto roles = livehd::cost::classify_lhd_processes(rows, 200);
  const std::vector<Lhd_role> want{Lhd_role::none,  Lhd_role::none,  Lhd_role::mine,  Lhd_role::mine, Lhd_role::mine, Lhd_role::other,
                                   Lhd_role::other, Lhd_role::other, Lhd_role::other, Lhd_role::none, Lhd_role::none, Lhd_role::none};
  EXPECT_EQ(want, roles);

  // self exec'd by an lhd (a route worker): the parent is other, self is mine.
  const std::vector<Process_row> nested{
      {500,   1, true},
      {501, 500, true},
  };
  EXPECT_EQ((std::vector<Lhd_role>{Lhd_role::other, Lhd_role::mine}), livehd::cost::classify_lhd_processes(nested, 501));
}

TEST(HostBudget, AllowanceIsTheBudgetLessTheOthersWithAFloor) {
  const uint64_t b = 1000 * kMiB;
  EXPECT_EQ(b, livehd::cost::host_allowance(b, usage_of(0, 10 * kMiB)));
  EXPECT_EQ(700 * kMiB, livehd::cost::host_allowance(b, usage_of(300 * kMiB, 10 * kMiB)));
  // floor = min(512 MiB, budget / 4): a tiny run can still start
  EXPECT_EQ(250 * kMiB, livehd::cost::host_floor_bytes(b));
  EXPECT_EQ(250 * kMiB, livehd::cost::host_allowance(b, usage_of(990 * kMiB, 10 * kMiB)));
  EXPECT_EQ(250 * kMiB, livehd::cost::host_allowance(b, usage_of(5000 * kMiB, 10 * kMiB)));
  const uint64_t big = uint64_t{64} << 30;
  EXPECT_EQ(512 * kMiB, livehd::cost::host_floor_bytes(big));
  EXPECT_EQ(512 * kMiB, livehd::cost::host_allowance(big, usage_of(big, 0)));
  // an unreadable process table falls back to the static budget; no budget stays no budget
  Host_usage unread;
  EXPECT_EQ(b, livehd::cost::host_allowance(b, unread));
  EXPECT_EQ(0U, livehd::cost::host_allowance(0, usage_of(1, 1)));
}

// Host floor: whoever holds the rest of the machine, growth stops at the last
// 10% of RAM (available - ram/10 is all the subtree may still add).
TEST(HostBudget, HostFloorStopsGrowth) {
  const uint64_t gib = uint64_t{1} << 30;
  const uint64_t b = 8 * gib;
  // ram 10 GiB (reserve 1 GiB), 1.5 GiB available, mine 2 GiB: 2.5 GiB
  EXPECT_EQ(2 * gib + gib / 2, livehd::cost::host_allowance(b, usage_of(0, 2 * gib, gib + gib / 2, 10 * gib)));
  // under the reserve: no growth at all (allowance = what the subtree holds)
  EXPECT_EQ(2 * gib, livehd::cost::host_allowance(b, usage_of(0, 2 * gib, gib / 2, 10 * gib)));
  // plenty available: the budget arithmetic decides
  EXPECT_EQ(b - gib, livehd::cost::host_allowance(b, usage_of(gib, 2 * gib, 9 * gib, 10 * gib)));
}

TEST(HostBudget, SoftLimitRaisesLowersAndNeverCreeps) {
  const uint64_t vsz = 400 * kMiB, ceiling = 2000 * kMiB;
  // room 400 MiB -> vsz + 500 MiB
  EXPECT_EQ(vsz + 500 * kMiB, livehd::cost::next_soft_limit(vsz, 600 * kMiB, 200 * kMiB, 0, ceiling));
  // others grew: room 80 MiB -> lowered to vsz + 100 MiB
  EXPECT_EQ(vsz + 100 * kMiB, livehd::cost::next_soft_limit(vsz, 280 * kMiB, 200 * kMiB, vsz + 500 * kMiB, ceiling));
  // others shrank: raised again, but never above the startup backstop
  EXPECT_EQ(ceiling, livehd::cost::next_soft_limit(vsz, 4000 * kMiB, 200 * kMiB, vsz + 100 * kMiB, ceiling));
  // over the allowance: the minimum headroom (64 MiB * 1.25) ...
  EXPECT_EQ(vsz + 80 * kMiB, livehd::cost::next_soft_limit(vsz, 100 * kMiB, 300 * kMiB, vsz + 500 * kMiB, ceiling));
  // ... but never more than the limit in force: no creeping 64 MiB per sample
  EXPECT_EQ(vsz + 10 * kMiB, livehd::cost::next_soft_limit(vsz + 20 * kMiB, 100 * kMiB, 300 * kMiB, vsz + 10 * kMiB, ceiling));
  // no backstop installed: unbounded by a ceiling
  EXPECT_EQ(vsz + 500 * kMiB, livehd::cost::next_soft_limit(vsz, 600 * kMiB, 200 * kMiB, 0, 0));
}

TEST(HostBudget, ChildShareComesFromTheCurrentAllowance) {
  EXPECT_EQ(0U, livehd::cost::child_share_bytes(1000 * kMiB, 1));
  EXPECT_EQ(0U, livehd::cost::child_share_bytes(0, 4));
  EXPECT_EQ(250 * kMiB, livehd::cost::child_share_bytes(1000 * kMiB, 4));

  // End to end in a child: a 1 GiB budget with 512 MiB held by other lhd
  // processes gives four racers 128 MiB each -- a 300 MiB allocation that the
  // STATIC share (1 GiB / 4, +25% VA slack) would admit is refused. (Not 256 MiB:
  // the parent's allocator may hold a freed 256 MiB block from an earlier test,
  // which a forked child reuses without new address space.)
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(1024 * kMiB);
    livehd::cost::set_host_share(true);  // the opt-in host-wide allowance (lhd.ram_host_share)
    (void)livehd::cost::apply_host_usage(usage_of(512 * kMiB, livehd::cost::process_footprint_bytes()));
    if (livehd::cost::configured_budget_bytes() != 512 * kMiB) {
      _exit(10);
    }
    if (livehd::cost::arm_child_share(4) == 0) {
      _exit(11);
    }
    void* p = ::malloc(uint64_t{300} << 20);
    keep_alive(p);  // an unobserved malloc may be elided and its null check folded to "succeeded"
    if (p != nullptr) {
      _exit(12);
    }
    _exit(42);
  }
  EXPECT_EQ(42, wait_child(pid)) << "10=allowance not published, 11=share not armed, 12=static share used";
}

// The re-arm: others grow -> the soft RLIMIT_AS drops and a large allocation
// fails cleanly; others shrink -> it is raised back (within the backstop) and
// the same allocation succeeds.
TEST(HostBudget, ApplyLowersAndRaisesTheSoftLimit) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(1024 * kMiB);
    livehd::cost::set_host_share(true);  // the opt-in host-wide allowance (lhd.ram_host_share)
    const uint64_t backstop = livehd::cost::install_memory_backstop();
    if (backstop == 0) {
      _exit(10);
    }
    const uint64_t mine = livehd::cost::process_footprint_bytes();
    (void)livehd::cost::apply_host_usage(usage_of(800 * kMiB, mine));  // 224 MiB left
    const uint64_t low = livehd::cost::address_space_limit_bytes();
    if (low == 0 || low >= backstop) {
      _exit(11);
    }
    void* refused = ::malloc(uint64_t{384} << 20);
    keep_alive(refused);
    if (refused != nullptr) {
      _exit(12);
    }
    (void)livehd::cost::apply_host_usage(usage_of(0, mine));
    const uint64_t high = livehd::cost::address_space_limit_bytes();
    if (high <= low || high > backstop) {
      _exit(13);
    }
    auto* p = static_cast<char*>(::malloc(uint64_t{384} << 20));
    if (p == nullptr) {
      _exit(14);
    }
    for (size_t i = 0; i < (size_t{384} << 20); i += 4096) {
      p[i] = 1;
    }
    keep_alive(p);
    _exit(42);
  }
  EXPECT_EQ(42, wait_child(pid)) << "10=no backstop, 11=not lowered, 12=lowered limit not enforced, 13=not raised, "
                                    "14=raised limit still refuses";
}

// Default (lhd.ram_host_share=false): other lhd processes holding memory never
// shrink this process's ceiling, its child shares, or its soft RLIMIT_AS
// (owner rule 2026-12-02: admission must not depend on what else runs).
TEST(HostBudget, FixedCeilingIgnoresOtherProcessesByDefault) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    livehd::cost::set_host_share(false);
    livehd::cost::set_ram_max_bytes(1024 * kMiB);
    const uint64_t before = livehd::cost::address_space_limit_bytes();
    (void)livehd::cost::apply_host_usage(usage_of(900 * kMiB, livehd::cost::process_footprint_bytes()));
    if (livehd::cost::configured_budget_bytes() != 1024 * kMiB) {
      _exit(10);
    }
    if (livehd::cost::address_space_limit_bytes() != before) {
      _exit(11);
    }
    if (!livehd::cost::host_budget_note().empty()) {
      _exit(12);
    }
    _exit(42);
  }
  EXPECT_EQ(42, wait_child(pid)) << "10=ceiling shrank, 11=soft limit re-armed, 12=host note printed";
}

TEST(HostBudget, NoteNamesTheOtherLhdProcesses) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    livehd::cost::set_ram_max_bytes(1024 * kMiB);
    livehd::cost::set_host_share(true);  // the opt-in host-wide allowance (lhd.ram_host_share)
    (void)livehd::cost::apply_host_usage(usage_of(0, 10 * kMiB));
    if (!livehd::cost::host_budget_note().empty()) {
      _exit(10);  // nothing shared: no note
    }
    auto u = usage_of(700 * kMiB, 10 * kMiB);
    u.nothers = 2;
    u.peers[0] = {4242, 600 * kMiB};
    u.peers[1] = {4343, 100 * kMiB};
    (void)livehd::cost::apply_host_usage(u);
    const auto note = livehd::cost::host_budget_note();
    const bool ok = note.find("pid 4242 600 MiB") != std::string::npos && note.find("pid 4343 100 MiB") != std::string::npos
                    && note.find("host-wide") != std::string::npos && note.find("lhd.ram_max_gb") != std::string::npos
                    && note.find("fewer lhd") != std::string::npos && note.find("left this run 324 MiB") != std::string::npos;
    _exit(ok ? 42 : 11);
  }
  EXPECT_EQ(42, wait_child(pid));
}

// Without lhd.ram_host_share only this process and its descendants are measured: also those that another thread started, and
// their children.
TEST(HostBudget, TheOwnTreeHasEveryDescendant) {
  const auto alone = livehd::cost::own_tree_bytes();
  if (!alone) {
    GTEST_SKIP() << "no lists of children on this system";
  }
  EXPECT_GE(*alone, livehd::cost::process_footprint_bytes() / 2);
  constexpr size_t kHeld = 64 * kMiB;
  int up[2], down[2];
  ASSERT_EQ(0, ::pipe(up));
  ASSERT_EQ(0, ::pipe(down));
  const auto hold = [&] {
    auto* p = static_cast<char*>(::mmap(nullptr, kHeld, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0));
    for (size_t i = 0; p != MAP_FAILED && i < kHeld; i += 4096) {
      p[i] = 1;
    }
    char c = p == MAP_FAILED ? 'n' : 'y';
    (void)!::write(up[1], &c, 1);
    (void)!::read(down[0], &c, 1);
  };
  bool ended = false;
  std::thread starter([&] {
    const pid_t child = ::fork();
    if (child == 0) {
      if (const pid_t grandchild = ::fork(); grandchild == 0) {
        hold();
        ::_exit(0);
      } else {
        hold();
        ::_exit(wait_child(grandchild));
      }
    }
    ended = wait_child(child) == 0;
  });
  char c[2] = {};
  EXPECT_EQ(1, ::read(up[0], &c[0], 1));
  EXPECT_EQ(1, ::read(up[0], &c[1], 1));
  EXPECT_EQ("yy", std::string(c, 2));
  EXPECT_GE(livehd::cost::own_tree_bytes().value_or(0), *alone + 2 * kHeld);
  // The budget is for the whole tree.
  livehd::cost::set_ram_max_bytes(*alone + kHeld);
  (void)livehd::cost::refresh_memory_allowance();
  EXPECT_TRUE(livehd::cost::process_tree_over_budget());
  EXPECT_EQ(2, ::write(down[1], "xx", 2));
  starter.join();
  EXPECT_TRUE(ended);
  (void)livehd::cost::refresh_memory_allowance();
  EXPECT_FALSE(livehd::cost::process_tree_over_budget());
  livehd::cost::set_ram_max_bytes(0);
  (void)livehd::cost::refresh_memory_allowance();
}

// The live probe: it reads this process (mine >= own footprint) and the host.
TEST(HostBudget, SampleReadsTheHost) {
  const auto u = livehd::cost::sample_host_usage();
  ASSERT_TRUE(u.ok) << "process table unreadable";
  EXPECT_GT(u.mine, uint64_t{1} * kMiB);
  EXPECT_EQ(u.ram, livehd::cost::physical_ram_bytes());
  EXPECT_GT(u.available, 0U);
  EXPECT_LE(u.available, u.ram + u.ram / 4);
}
