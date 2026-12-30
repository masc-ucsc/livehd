// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Host memory facts for ABC memory admission: how much RAM this machine really
// has, and how much this process is really using, right now.
//
// PHYSICAL memory only -- never swap, never "available including compressed".
// The failure this guards against is the one that already happened: a
// whole-design XSCore ABC run grew to 221 GB on a 64 GiB host, which the OS
// absorbed by compressing and paging until it killed the process (macOS jetsam,
// exit 137) and dragged the machine down with it. Swap does not make an
// oversize run succeed; it makes it succeed slowly enough to take the host with
// it. So the budget is a fraction of INSTALLED RAM.
//
// NOTE ON THE TWO LAYERS. There is a hard backstop AND a sampled admission gate,
// because neither alone is both safe and diagnosable:
//
//  - HARD BACKSTOP -- arm_address_space_limit() below (setrlimit(RLIMIT_AS)).
//    This guarantees the *host survives* regardless of what allocates, and it is
//    inherited across fork+exec so one call covers every child. But it is not a
//    clean error: ABC never null-checks malloc (thousands of ABC_ALLOC sites),
//    so hitting the cap yields a SIGSEGV -- and on macOS the xzone allocator
//    SIGTRAPs on small allocations rather than returning NULL. A capped crash
//    kills only this process; today's uncapped run drags the whole machine
//    through swap/jetsam. That trade is the entire point of the backstop.
//
//  - SAMPLED ADMISSION -- process_footprint_bytes() + configured_budget_bytes(), sampled by
//    pass/abc while it bit-blasts. This is what produces a *diagnosable* refusal
//    before the backstop ever fires (see over_budget in pass/abc). It is sampled,
//    not predicted, because the ABC mapping peak is not a constant multiple of
//    the translated netlist (measured 2.5x-29.6x; read_lib's fixed cost dominates
//    small regions), so bytes-per-gate cannot be calibrated externally.
//
// setrlimit(RLIMIT_AS/RLIMIT_DATA/RLIMIT_RSS) is NOT unsupported on Darwin,
// despite the EINVAL an absolute small limit gets. RLIMIT_AS's floor on
// Darwin is the task's *current* virtual_size -- an arm64 process
// reserves ~415 GiB of PROT_NONE VA at startup, so an absolute small limit
// EINVALs for being BELOW the floor, not for being unsupported. Set it to
// (virtual_size + a bounded allocation allowance) and it enforces to the byte
// (verified: malloc->NULL, mmap->MAP_FAILED, new->bad_alloc). The allowance now
// includes explicit VA-only allocator headroom; see arm_address_space_limit().

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::cost {

// The memory that can actually kill us: installed physical RAM, or the cgroup
// limit when this process is confined by a smaller one (a container's limit is
// what the OOM killer enforces, not the host's RAM). 0 if it cannot be
// determined -- callers must treat 0 as "no budget can be computed" rather than
// "no memory".
[[nodiscard]] uint64_t physical_ram_bytes();

// This process's CURRENT resident set size (not the peak).
[[nodiscard]] uint64_t process_rss_bytes();

// Peak resident set reached by this process, normalized to bytes on every
// platform. Unlike process_rss_bytes(), this intentionally never decreases;
// pass.abc samples it at each completed color so its QoR report can separate
// the ABC high-water mark from later one-shot synthesis phases such as STA.
[[nodiscard]] uint64_t process_peak_rss_bytes();

// This process's CURRENT physical footprint -- the metric the OS actually acts
// on when it decides to kill a process (macOS jetsam charges phys_footprint; the
// Linux OOM killer scores on RSS). On Darwin this is TASK_VM_INFO.phys_footprint,
// which counts pages the allocator has compressed and paged out that
// resident_size no longer sees -- i.e. it does not undercount exactly when the
// machine is under the pressure this guard exists for. On Linux it equals
// process_rss_bytes(). 0 if it cannot be determined.
//
// MEASURED: like resident_size, phys_footprint is STICKY after free() -- a 2 GiB
// buffer freed leaves footprint at ~2 GiB until the allocator returns the pages
// (it typically does not; a re-alloc of the same size reuses them). So this is
// the right "am I about to be killed" number, but it is not a live-bytes count.
[[nodiscard]] uint64_t process_footprint_bytes();

// This process's CURRENT virtual address space: every mapping, reserved or
// committed -- the number RLIMIT_AS is enforced against, which is always above
// the resident set (glibc reserves a 64 MiB malloc arena per allocating thread,
// plus thread stacks and untouched reservations). On Linux it reads
// /proc/self/statm with open/read only (no allocation), so the fatal-signal
// handler may call it. 0 if it cannot be determined.
[[nodiscard]] uint64_t process_virtual_bytes();

// The RLIMIT_AS soft limit in force for THIS process (the backstop armed at
// startup, a forked child's tighter share, or a caller's ulimit), or 0 when
// none is set. A plain getrlimit: the fatal-signal handler may call it.
[[nodiscard]] uint64_t address_space_limit_bytes();

// Arm a hard address-space ceiling for THIS process using setrlimit(RLIMIT_AS),
// allowing roughly `budget` bytes of real allocation beyond what the process
// already maps. Returns the RLIMIT_AS value actually installed, or 0 if it could
// not be armed (budget == 0, virtual_size unknown, or setrlimit failed). The
// limit is inherited across fork() AND exec(), so arming once at startup also
// bounds every child (yosys, a re-invoked `lhd sim`, a forked prover).
//
// Darwin: RLIMIT_AS's floor is the task's current virtual_size, so the installed
// value is (virtual_size + 1.25*budget) read at call time -- never hardcode the
// ~415 GiB baseline, it is arm64- and OS-version-specific. The 25% VA-only
// allowance covers allocator reservations/holes; sampled admission still gates
// PHYSICAL footprint at `budget`. Linux: the value is `budget` absolute
// (baseline VA is a few MB). This is the HARD BACKSTOP described in the file
// header: it protects the host, it does not produce a clean error.
[[nodiscard]] uint64_t arm_address_space_limit(uint64_t budget, bool replace = false);

// lhd.ram_max_gb, the process RAM ceiling in bytes: 0 = auto (default_ram_max_bytes).
// The kernel sets it once, after option parsing, then re-installs the backstop.
void set_ram_max_bytes(uint64_t bytes);

// The bytes of a size limit spelled in GiB (every *_gb option: "8", "0.25"), nullopt when `text` is no finite number
// >= 0 below 2^34. A positive value is at least one byte.
[[nodiscard]] std::optional<uint64_t> gib_to_bytes(std::string_view text);

// The ceiling this process may use: host_budget_bytes() (lhd.ram_max_gb when
// set, clamped to physical RAM, else default_ram_max_bytes()), a FIXED
// per-process (process tree) ceiling, so admission never depends on what else
// runs (owner rule 2026-12-02). Only with lhd.ram_host_share=true
// (set_host_share) is it the old shrinking host-wide allowance: the budget
// minus what the other live lhd processes of this user hold, as last published
// by the watchdog (see HOST-WIDE BUDGET below). 0 means "unenforceable -- do
// not gate". It is checked against MEASURED footprint, never a projection.
[[nodiscard]] uint64_t configured_budget_bytes();
// lhd.ram_host_share (default false): re-enable the host-wide shrinking
// allowance and its soft RLIMIT_AS re-arm (load-dependent; see HOST-WIDE BUDGET).
void set_host_share(bool on);
[[nodiscard]] bool host_share();

// Resolve the ceiling (configured_budget_bytes) and arm the RLIMIT_AS
// backstop. Returns the installed limit (0 = not armed). Safe to call before
// any engine/diag init. `replace` lets a later call (after lhd.ram_max_gb is
// parsed) loosen the startup cap as well as tighten it, within the hard limit.
[[nodiscard]] uint64_t install_memory_backstop(bool replace = false);

// End the enforcement and keep a fixed reserve for the report: raise the soft
// RLIMIT_AS to this process's current address space plus 64 MiB (never lower
// it, never above the hard limit) and stop the watchdog from re-arming it.
// Building the diagnostic and the result envelope allocates too, so at a cap
// that just denied an allocation it would throw a second bad_alloc outside
// every handler and abort. The cap stays finite: a runaway report still fails.
// Call it once, when the work is over. No effect in a forked child (its parent
// reports) and without a cap. Returns the limit in force (0 = none).
uint64_t grant_report_reserve() noexcept;

// Re-arm THIS process (a just-forked child) at its 1/nsiblings share of the
// CURRENT allowance (configured_budget_bytes(), already net of the other lhd
// processes on the host). Returns the installed limit, or 0 if nothing was armed.
//
// WHY THIS EXISTS. RLIMIT_AS is PER-PROCESS, and it is inherited across fork --
// so N racing children each inherit a cap allowing the FULL budget. The backstop
// then guarantees nothing in aggregate: N children x budget = N x budget of real
// memory, which is exactly the "many parallel provers took the whole machine
// down" failure the backstop was meant to prevent (pass/lec forks one child per
// proof method, all live at once until the first trustworthy result kills the
// rest). Dividing restores the invariant that the SUM over the process tree
// stays within one budget.
//
// This TIGHTENS only: arm_address_space_limit never raises an existing cap, so a
// child whose inherited VA already grew past its share simply keeps the parent's
// limit. Call it in the child immediately after fork(), before the work starts.
//
// THE TRADE: a child gets budget/N rather than budget, so a solve that genuinely
// needed more now dies (SIGSEGV -- ABC/cvc5 do not null-check malloc) instead of
// taking the host with it. In pass/lec that surfaces as a dead child => a default
// result => Unknown, which is the safe direction for a verdict (never a false
// Proven). Host survival is worth a lost verdict; the reverse is not.
[[nodiscard]] uint64_t arm_child_share(int nsiblings);

// The fixed default per-process ceiling (owner rule 2026-12-02): 96 GiB, 2.5x
// the largest recorded peak (38.2 GiB parent_peak_rss_bytes over 2,089 runs).
inline constexpr uint64_t kDefaultProcessCeilingBytes = uint64_t{96} << 30;
// The default lhd.ram_max_gb: min(80% of physical (or cgroup) RAM,
// kDefaultProcessCeilingBytes), 0 when RAM is unknown.
[[nodiscard]] uint64_t default_ram_max_bytes();
// Synthesis starts no other region beside the running ones when the process would pass this size: 16 GiB, or three quarters of
// lhd.ram_max_gb when that is set (it ends the run, so what runs already needs some room below it), and at most half of the
// machine. It is a target. A smaller one takes longer and gives the same result, and the run goes on when a region alone needs
// more. 0 when the machine's RAM is unknown.
inline constexpr uint64_t kDefaultParallelBytes = uint64_t{16} << 30;
[[nodiscard]] uint64_t parallel_ram_bytes(uint64_t requested, uint64_t physical);
[[nodiscard]] uint64_t parallel_ram_bytes();
// What parallel work may add to a process of this footprint: the room below the target (0: no target), and three quarters of what
// the address-space limit (0: none) leaves beside what is mapped. That limit also counts the blocks that the allocator has freed
// and keeps, and new ones need not fit in them.
[[nodiscard]] uint64_t parallel_ram_room(uint64_t target, uint64_t footprint, uint64_t address_limit, uint64_t mapped);
[[nodiscard]] uint64_t parallel_ram_room();  // of this process, now

// ---------------------------------------------------------------------------
// HOST-WIDE BUDGET (only with lhd.ram_host_share=true since 2026-12-02; by
// default the ceiling is fixed per process and this section's sampler only
// feeds diagnostics). RLIMIT_AS and the sampled gates above are PER PROCESS, so
// N concurrent lhd processes (bazel running several bench tests, a `make -j18`
// of lhd runs) each got the whole 80%-of-RAM budget and together hung a 64 GiB
// host (2026-11-30). The configured budget (lhd.ram_max_gb, auto = 80% of RAM)
// is therefore HOST-WIDE: it is shared by every live lhd process of this user
// (and their descendants: a forked prover, an exec'd yosys or lhd worker).
//
// Each lhd measures the others DIRECTLY -- no shared file, because bazel's
// darwin sandbox may block writes outside the sandbox: macOS proc_listpids
// (this uid) + proc_pidinfo (comm "lhd", ppid) + proc_pid_rusage
// ri_phys_footprint; Linux /proc/<pid>/stat (comm, ppid) + statm RSS. A
// process is in the lhd family when it, or an ancestor, is named `lhd`; this
// process's own subtree is "mine", the rest of the family is "others".
//
//   allowance = clamp(budget - others, floor, budget)
//               and at most mine + (host available - 10% of RAM)   [host floor]
//   floor     = min(512 MiB, budget / 4)   (a tiny run can always start)
//
// A watchdog thread (start_memory_watchdog, ~every 400 ms, one process-table
// scan; without lhd.ram_host_share it reads this process's own subtree only)
// publishes the allowance -- configured_budget_bytes() returns it, so
// every sampled admission (pass/abc, synth/bsyn, Job_manager,
// fork_race child shares) refuses cleanly against the host-wide number -- and
// re-arms the SOFT RLIMIT_AS to vsz + 1.25 * (allowance - mine), never above
// the startup backstop (install_memory_backstop). Lowering happens when others
// grow, raising back when they shrink; the next oversized allocation then fails
// with bad_alloc / MAP_FAILED, which LiveHD already reports as the designed
// `memory-exhausted` TIMEOUT-memory error. Without a running watchdog (unit
// tests, tools) configured_budget_bytes() is the static budget.
//
// It is SAMPLED: two processes that both see the same free room and grow into
// it within one interval can overshoot by that room until the next sample.
// The host floor (growth stops while available memory is under 10% of RAM)
// and the per-process static backstop bound that window.

struct Lhd_peer {
  int pid = 0;
  uint64_t bytes = 0;
};
// One sample of the host. `ok` is false when the process table could not be
// read; host_allowance() then falls back to the static budget.
struct Host_usage {
  uint64_t others = 0;              // lhd family outside this process's subtree
  uint64_t mine = 0;                // this process + its descendants
  uint64_t available = 0;           // host available memory, 0 = unknown
  uint64_t ram = 0;                 // physical_ram_bytes() at sample time
  int nothers = 0;                  // how many processes `others` sums
  std::array<Lhd_peer, 6> peers{};  // the largest of them, descending
  bool ok = false;
};

// A process-table row for the family classifier (pure; unit tested).
struct Process_row {
  int pid = 0, ppid = 0;
  bool lhd = false;  // named lhd (or the test root)
};
enum class Lhd_role : uint8_t { none, mine, other };
// Role of each row: mine = `self` or a descendant of it; other = named lhd or a
// descendant of one, and not mine; none otherwise.
[[nodiscard]] std::vector<Lhd_role> classify_lhd_processes(const std::vector<Process_row>& rows, int self);

// The static budget: lhd.ram_max_gb when set (clamped to physical RAM), else
// default_ram_max_bytes(). This is the host-wide total; 0 = unenforceable.
[[nodiscard]] uint64_t host_budget_bytes();
// min(512 MiB, budget / 4): the allowance never drops below it.
[[nodiscard]] uint64_t host_floor_bytes(uint64_t budget);
// Leave this much host memory available when admitting speculative work.
[[nodiscard]] constexpr uint64_t host_floor_reserve(uint64_t ram) { return ram / 10; }
// This process's (and its subtree's) share of `budget` given `usage` (see the
// formula above). Pure.
[[nodiscard]] uint64_t host_allowance(uint64_t budget, const Host_usage& usage);
// The soft RLIMIT_AS to install: vsz + 1.25 * max(allowance - mine, 64 MiB),
// never above `ceiling` (the startup backstop; 0 = none), and -- while the
// subtree is at or over its allowance -- never above `prev` (the limit in
// force), so a process that is out of room cannot creep upward one minimum
// headroom per sample. Pure.
[[nodiscard]] uint64_t next_soft_limit(uint64_t vsz, uint64_t allowance, uint64_t mine, uint64_t prev, uint64_t ceiling);
// A forked child's slice of the CURRENT allowance (not the static budget).
[[nodiscard]] uint64_t child_share_bytes(uint64_t allowance, int nsiblings);

// Read the host now (the watchdog's probe with lhd.ram_host_share).
[[nodiscard]] Host_usage sample_host_usage();
// This process and its descendants alone (the probe without it). nullopt where the kernel keeps no lists of children.
[[nodiscard]] std::optional<uint64_t> own_tree_bytes();
// Publish `usage`: compute the allowance, store it for configured_budget_bytes()
// and the diagnostics, and re-arm the soft RLIMIT_AS when a backstop is
// installed. Returns the allowance. The watchdog calls it with
// sample_host_usage(); tests inject a usage directly.
uint64_t apply_host_usage(const Host_usage& usage);
// The probe + apply_host_usage(), synchronously.
uint64_t refresh_memory_allowance();
// Start the watchdog thread (idempotent; samples once synchronously first).
// Called by lhd's main next to install_memory_backstop().
void start_memory_watchdog();
// True only in the process that took the sample. Forked workers must
// never treat an inherited snapshot as a measurement of their own tree.
[[nodiscard]] bool process_tree_over_budget();
// Test hook: when non-zero, the lhd family is the strict descendants of
// `root` instead of processes named lhd (a test's helper processes).
void set_lhd_family_root_for_test(int root);

// One sentence for a memory failure: empty while the allowance is the whole
// budget; otherwise names the other lhd pids and footprints (and the host
// floor) plus the hint (run fewer lhd at once, --set lhd.ram_max_gb).
[[nodiscard]] std::string host_budget_note();
// The same, async-signal-safe (write(2) only, no allocation), for the fatal
// signal handler. Writes nothing when the note would be empty.
void write_host_budget_note(int fd);

}  // namespace livehd::cost
