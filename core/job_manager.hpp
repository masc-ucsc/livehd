// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <sys/types.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace livehd {
unsigned available_cpus();
struct Host_resources {
  unsigned cpus = 1;  // allowed by this process's affinity
  double load = 0;
  uint64_t ram = 0, available = 0, rss = 0;
  uint64_t budget = 0;  // this process's host-wide lhd.ram_max_gb allowance (cost::configured_budget_bytes), 0 = none
  unsigned online_cpus = 0;  // machine-wide, like loadavg. Zero uses cpus.
  uint64_t batch_room(uint64_t target_bytes) const;
};
Host_resources host_resources();
uint64_t process_rss(pid_t pid);
// Resident bytes of a local process and its descendants, shared pages counted per mapping.
uint64_t process_tree_rss(pid_t root);
// formal_prepare: what a definition needs before its solver starts (state pairing), in the process that asks for it.
enum class Job_class : unsigned { formal_arm, sim_compile, bsyn_region, place_explore, formal_prepare, count };
struct Job_stats {
  uint64_t admitted = 0, queued = 0, memory_waits = 0, cpu_waits = 0;
  unsigned active = 0, peak = 0;
  double bytes_per_unit = 0;
  double learned_units = 0;  // how much work stands behind bytes_per_unit
  uint64_t predicted_bytes(uint64_t units) const;
  // A job of `units` had this much memory of its own. A sample counts by its units: what a small job spends beyond the fixed part
  // of a prediction says little about a job a thousand times its size. A job that was stopped (`!finished`) needed at least this
  // much: it can raise the estimate, never lower it.
  void learn(uint64_t bytes, uint64_t units, bool finished = true);
};
class Job_manager;
class Job_slot {
public:
  Job_slot() = default;
  ~Job_slot();
  Job_slot(Job_slot&&) noexcept;
  Job_slot& operator=(Job_slot&&) noexcept;
  Job_slot(const Job_slot&) = delete;
  Job_slot& operator=(const Job_slot&) = delete;
  explicit operator bool() const { return manager_ != nullptr; }
  // `units` != 0: the slot is for a job of that size now (time slicing hands it from one racer to another).
  void adopt(pid_t child, uint64_t units = 0);
  // Explicit ownership handoff for a reservation queued to another thread.
  void detach();
  void attach();
  // peak_bytes: measured for this job alone, 0 = use the growth of this process. finished = false: the job was stopped before its end.
  void complete(uint64_t peak_bytes = 0, bool finished = true);

private:
  friend class Job_manager;
  Job_slot(Job_manager* manager, unsigned id, uint64_t generation);
  Job_manager* manager_ = nullptr;
  unsigned id_ = 0;
  uint64_t generation_ = 0;
};
class Job_manager {
public:
  using Clock = std::chrono::steady_clock;
  using Probe = std::function<Host_resources()>;
  explicit Job_manager(Probe probe = host_resources);
  ~Job_manager();
  Job_manager(const Job_manager&) = delete;
  Job_manager& operator=(const Job_manager&) = delete;
  // An exec child can attach the same admission table using an inherited fd.
  // The coordinator opts into file-backed storage before any workers start.
  static Job_manager& global(int inherited_fd = -1, bool share_across_exec = false);
  int shared_fd() const { return fd_; }
  void configure(unsigned ceiling);
  Probe exchange_probe(Probe probe);  // change injected measurements only while idle
  Host_resources resources() const { return probe_(); }
  unsigned ceiling() const;
  // NESTED work: a process forked below the one that created this manager
  // (a racer, an isolated worker, a helper a racer forked) runs on behalf of a
  // parent that is blocked until it finishes, so it already runs on that
  // parent's admitted capacity. Such a process finds its slots by owner (a
  // time-sliced racer may be resumed on a lease its thread never acquired),
  // and its own first unit of work never waits for admission: the slots it
  // would wait for can be held by the very callers waiting on it.
  bool nested() const;
  bool owns_slot() const;
  Job_slot try_acquire(Job_class cls, uint64_t units = 1, uint64_t prediction = 0, bool record_queue = true, unsigned reserve_cpus = 0, unsigned threads = 1);
  // Reserve a nonblocking group before creating any workers. Detached slots
  // are attached on their worker threads. Empty means use the serial path.
  std::vector<Job_slot> try_batch(Job_class cls, unsigned count, uint64_t units, uint64_t bytes_each, uint64_t target_bytes);
  // Blocks until admitted (a counted wait: no wall deadline decides anything;
  // owner rule 2026-12-02). A run stuck here is caught by its process watchdog.
  Job_slot acquire(Job_class cls, uint64_t units = 1, uint64_t prediction = 0);
  std::array<Job_stats, static_cast<unsigned>(Job_class::count)> stats() const;
  void report() const;
  // Used by a parent after killing/reaping a worker, including its nested arms.
  void reap_tree(pid_t root);
  // Time slicing (fork_race): SIGSTOP the process group led by `child` (a
  // direct child of the caller) and wait until the leader has stopped. The stop
  // is sent and observed while holding the admission lock, so a stopped child
  // can never be holding that lock (a stopped holder would wedge every process
  // sharing this manager). Returns false if the group is dispatching nested
  // work or the child exited (left unreaped for the caller's normal wait).
  bool suspend_child(pid_t child);
  class Yield {
  public:
    explicit Yield(Job_manager& manager);
    ~Yield();
    Yield(const Yield&) = delete;
    Yield& operator=(const Yield&) = delete;

  private:
    Job_manager& manager_;
    int dispatcher_ = -1;
    std::vector<std::pair<unsigned, uint64_t>> tickets_;
  };

private:
  friend class Job_slot;
  struct Shared;
  Job_manager(Probe, int inherited_fd, bool share_across_exec);
  int fd_ = -1;
  Shared* shared_;
  Probe probe_;
  Job_slot try_admit(const Host_resources& host, Job_class cls, uint64_t units, uint64_t prediction, bool record_queue, unsigned reserve_cpus,
                     unsigned threads);
  void release(unsigned id, uint64_t generation, uint64_t peak, bool finished);
  void adopt(unsigned id, uint64_t generation, pid_t pid, uint64_t units);
  bool resume(unsigned id, uint64_t generation);
};
}  // namespace livehd
