// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "job_manager.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <unordered_set>
#include <utility>

#include "host_mem.hpp"
#ifdef __linux__
#include <sched.h>
#else
#include <libproc.h>
#include <mach/mach.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#endif

namespace livehd {
namespace {
constexpr unsigned classes = static_cast<unsigned>(Job_class::count);
constexpr uint64_t job_base_bytes = 64ull << 20;  // of every job, whatever its units
constexpr double prior_units = 1 << 17;           // the weight of the initial bytes_per_unit
constexpr double most_learned_units = 1 << 20;    // later jobs keep some weight
constexpr unsigned slots = 4096;
struct Ticket {
  Job_manager* manager;
  unsigned id;
  uint64_t generation;
};
thread_local std::vector<Ticket> held;
[[maybe_unused]] uint64_t read_number(const char* file) {
  std::ifstream f(file);
  uint64_t v = 0;
  f >> v;
  return v;
}
bool process_alive(pid_t pid) {
  if (pid <= 0 || (kill(pid, 0) != 0 && errno == ESRCH)) {
    return false;
  }
#ifdef __linux__
  std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
  std::string row;
  std::getline(f, row);
  const auto pos = row.rfind(')');
  if (pos != std::string::npos && pos + 2 < row.size() && (row[pos + 2] == 'Z' || row[pos + 2] == 'X')) {
    return false;
  }
#elif defined(__APPLE__)
  // kill(pid, 0) succeeds for a zombie. A portfolio can release one lease
  // while a different, not-yet-reaped worker still owns the admission lock.
  // Ask for exited processes too, without consuming anyone's wait status.
  proc_bsdinfo info{};
  if (proc_pidinfo(pid, PROC_PIDTBSDINFO, /*include zombies=*/1, &info, sizeof(info)) == sizeof(info) && info.pbi_status == SZOMB) {
    return false;
  }
#endif
  return true;
}
uint64_t rss_of(pid_t pid) {
#ifdef __linux__
  std::ifstream f("/proc/" + std::to_string(pid) + "/statm");
  uint64_t vm = 0, rss = 0;
  f >> vm >> rss;
  return rss * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
#else
  proc_taskinfo info{};
  return proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info)) == sizeof(info) ? info.pti_resident_size : 0;
#endif
}
uint64_t sat_add(uint64_t a, uint64_t b) { return b > UINT64_MAX - a ? UINT64_MAX : a + b; }
struct Lock {
  std::atomic<unsigned>& word;
  explicit Lock(std::atomic<unsigned>& w) : word(w) {
    const auto owner = static_cast<unsigned>(getpid());
    unsigned expected = 0;
    while (!word.compare_exchange_weak(expected, owner, std::memory_order_acquire)) {
      // A forked solver may be SIGKILLed while updating admission state.
      // Recover its lock after process death instead of wedging every class.
      if (expected && expected != owner && !process_alive(static_cast<pid_t>(expected))) {
        word.compare_exchange_strong(expected, 0, std::memory_order_release);
      }
      expected = 0;
      std::this_thread::yield();
    }
  }
  ~Lock() { word.store(0, std::memory_order_release); }
};
static_assert(std::atomic<unsigned>::is_always_lock_free);
}  // namespace
uint64_t process_rss(pid_t pid) { return rss_of(pid); }
uint64_t process_tree_rss(pid_t root) {
  std::vector<pid_t> pending{root};
  std::unordered_set<pid_t> visited;
  uint64_t rss = 0;
  while (!pending.empty()) {
    const auto pid = pending.back();
    pending.pop_back();
    if (pid <= 0 || !visited.insert(pid).second) {
      continue;
    }
    rss = sat_add(rss, rss_of(pid));
#ifdef __linux__
    // A child spawned by a non-leader thread belongs to that thread's list.
    std::error_code ec;
    std::filesystem::directory_iterator threads("/proc/" + std::to_string(pid) + "/task", ec);
    for (std::filesystem::directory_iterator end; !ec && threads != end; threads.increment(ec)) {
      std::ifstream children(threads->path() / "children");
      for (pid_t child; children >> child;) {
        pending.push_back(child);
      }
    }
#elif defined(__APPLE__)
    const int needed = proc_listchildpids(pid, nullptr, 0);
    if (needed > 0) {
      std::vector<pid_t> children(static_cast<size_t>(needed) + 16);
      const int count = proc_listchildpids(pid, children.data(), static_cast<int>(children.size() * sizeof(pid_t)));
      if (count > 0) {
        pending.insert(pending.end(), children.begin(), children.begin() + std::min<size_t>(count, children.size()));
      }
    }
#endif
  }
  return rss;
}
static unsigned affinity_cpus() {
  unsigned count = std::max(1u, std::thread::hardware_concurrency());
#ifdef __linux__
  cpu_set_t cpus;
  CPU_ZERO(&cpus);
  if (!sched_getaffinity(0, sizeof(cpus), &cpus)) {
    count = std::max(1, CPU_COUNT(&cpus));
  }
#endif
  return count;
}
unsigned available_cpus() {
  unsigned count = affinity_cpus();
  if (std::getenv("TEST_SRCDIR")) {
    count = std::min(count, 2u);
  }
  return count;
}
Host_resources host_resources() {
  Host_resources h;
  h.cpus = affinity_cpus();
  getloadavg(&h.load, 1);
  if (std::getenv("TEST_SRCDIR")) {
    // A test must not depend on what else the machine is running: the host load average would keep a job queued for as
    // long as the rest of the test suite saturates the machine (a fork waited past its watchdog in a full run).
    h.load = 0;
  }
#ifdef __linux__
  const auto online = sysconf(_SC_NPROCESSORS_ONLN);
  if (online > 0) {
    h.online_cpus = static_cast<unsigned>(online);
  }
  h.ram = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  for (const char* file : {"/sys/fs/cgroup/memory.max", "/sys/fs/cgroup/memory/memory.limit_in_bytes"}) {
    const auto cap = read_number(file);
    if (cap && cap < h.ram) {
      h.ram = cap;
    }
  }
  std::ifstream mem("/proc/meminfo");
  std::string line;
  while (std::getline(mem, line)) {
    if (line.starts_with("MemAvailable:")) {
      unsigned long long kb = 0;
      std::sscanf(line.c_str(), "MemAvailable: %llu", &kb);
      h.available = kb * 1024;
      break;
    }
  }
  const auto cap = read_number("/sys/fs/cgroup/memory.max"), used = read_number("/sys/fs/cgroup/memory.current");
  if (cap && used) {
    h.available = std::min(h.available, cap > used ? cap - used : 0);
  }
#else
  size_t n = sizeof(h.ram);
  sysctlbyname("hw.memsize", &h.ram, &n, nullptr, 0);
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (host_statistics64(mach_host_self(), HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS) {
    h.available = static_cast<uint64_t>(vm.free_count + vm.inactive_count) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
  }
#endif
  // Compressed pages disappear from macOS RSS while still charging the process.
  h.rss = std::max(rss_of(getpid()), livehd::cost::process_footprint_bytes());
  h.budget = livehd::cost::configured_budget_bytes();  // net of the other lhd processes on the host
  return h;
}
struct Job_manager::Shared {
  std::atomic<unsigned> lock{0};
  unsigned ceiling = 1, active = 0;
  uint64_t generation = 0, reserved = 0, baseline = 0;
  pid_t root = 0;
  std::array<Job_stats, classes> stats{};
  struct Entry {
    std::atomic<bool> active{false}, paused{false};
    Job_class cls{};
    unsigned threads = 1;
    uint64_t units = 0, predicted = 0, baseline = 0, generation = 0;
    pid_t owner = 0, parent = 0;
  };
  std::array<Entry, slots> entries{};
  // A helper can run a nested race on inherited capacity without owning
  // any slot. Its process group must stay runnable to reap the racers,
  // including an exited racer whose reservation still blocks admission.
  struct Dispatcher {
    pid_t group = 0, owner = 0;
  };
  std::array<Dispatcher, slots> dispatchers{};
  unsigned untracked_dispatchers = 0;
  void reap_dead() {
    active = 0;
    reserved = 0;
    for (auto& stat : stats) {
      stat.active = 0;
    }
    for (auto& e : entries) {
      if ((e.active || e.paused) && e.owner != getpid() && !process_alive(e.owner) && !process_alive(e.parent)) {
        e.active = e.paused = false;
      }
      if (e.active) {
        active += e.threads;
        ++stats[static_cast<unsigned>(e.cls)].active;
        reserved = sat_add(reserved, e.predicted);
      }
    }
  }
  bool fits_cpu(const Host_resources& h, uint64_t additional) const {
    // Affinity bounds our own work. Compare the machine-wide load to
    // machine-wide capacity, counting active slots only once.
    return active + additional <= std::min(h.cpus, ceiling) && std::max(h.load, double(active)) + additional <= std::max(h.cpus, h.online_cpus);
  }
  bool fits(const Host_resources& h, uint64_t prediction, bool& memory, unsigned threads) const {
    if (threads > ceiling) {
      return false;
    }
    if (!active && threads == 1) {
      return true;  // one job globally, even if its prediction exceeds RAM
    }
    if (!fits_cpu(h, threads)) {
      return false;
    }
    uint64_t actual = getpid() == root ? h.rss : rss_of(root);
    std::vector<pid_t> seen;
    for (const auto& e : entries) {
      if ((e.active || e.paused) && e.owner != root && e.owner > 0 && std::find(seen.begin(), seen.end(), e.owner) == seen.end()) {
        seen.push_back(e.owner);
        actual = sat_add(actual, rss_of(e.owner));
      }
    }
    const uint64_t allocated = actual > baseline ? actual - baseline : 0;
    const uint64_t remainder = reserved > allocated ? reserved - allocated : 0;
    const uint64_t projected = sat_add(sat_add(actual, remainder), prediction);
    memory = !h.ram || !h.available || projected > h.ram / 2 || sat_add(remainder, prediction) > h.available
             || (h.budget != 0 && projected > h.budget);  // the host-wide lhd budget left to this process
    return !memory;
  }
};
Job_manager::Job_manager(Probe probe) : Job_manager(std::move(probe), -1, false) {}
Job_manager::Job_manager(Probe probe, int inherited_fd, bool share_across_exec) : probe_(std::move(probe)) {
  if (inherited_fd >= 0) {
    fd_ = inherited_fd;
    fcntl(fd_, F_SETFD, FD_CLOEXEC);
  } else if (share_across_exec) {
    auto* backing = std::tmpfile();  // unlinked; dies with the session, including after a crash
    if (!backing) {
      throw std::runtime_error("cannot create placement admission table");
    }
    if (ftruncate(fileno(backing), sizeof(Shared)) == 0) {
      fd_ = fcntl(fileno(backing), F_DUPFD_CLOEXEC, 3);
    }
    std::fclose(backing);
    if (fd_ < 0) {
      throw std::runtime_error("cannot allocate placement admission table");
    }
  }
  void* p = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | (fd_ < 0 ? MAP_ANONYMOUS : 0), fd_, 0);
  if (p == MAP_FAILED) {
    if (fd_ >= 0) {
      close(fd_);
    }
    throw std::bad_alloc();
  }
  if (inherited_fd >= 0) {
    shared_ = static_cast<Shared*>(p);
    return;
  }
  shared_ = new (p) Shared{};
  shared_->root = getpid();
  shared_->ceiling = std::min(slots, available_cpus());
  shared_->stats[0].bytes_per_unit = 256;
  shared_->stats[1].bytes_per_unit = 2048;
  shared_->stats[2].bytes_per_unit = 4096;
  shared_->stats[static_cast<unsigned>(Job_class::place_explore)].bytes_per_unit = 4096;
  shared_->stats[static_cast<unsigned>(Job_class::formal_prepare)].bytes_per_unit = 256;
  for (auto& stat : shared_->stats) {
    stat.learned_units = prior_units;
  }
}
Job_manager::~Job_manager() {
  munmap(shared_, sizeof(Shared));
  if (fd_ >= 0) {
    close(fd_);
  }
}
Job_manager& Job_manager::global(int inherited_fd, bool share_across_exec) {
  static Job_manager manager(host_resources, inherited_fd, share_across_exec);
  return manager;
}
void Job_manager::configure(unsigned n) {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  shared_->ceiling = std::min(slots, n ? n : available_cpus());
}
Job_manager::Probe Job_manager::exchange_probe(Probe probe) {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  if (shared_->active) {
    throw std::logic_error("cannot change resource probes while jobs are active");
  }
  return std::exchange(probe_, std::move(probe));
}
unsigned Job_manager::ceiling() const {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  return shared_->ceiling;
}
bool Job_manager::nested() const { return getpid() != shared_->root; }
bool Job_manager::owns_slot() const {
  Lock lock(shared_->lock);
  const auto self = getpid();
  for (const auto& ticket : held) {
    if (ticket.manager == this) {
      const auto& entry = shared_->entries[ticket.id];
      if (entry.active && entry.generation == ticket.generation && entry.owner == self) {
        return true;
      }
    }
  }
  if (self != shared_->root) {
    // A nested process is single-purpose: every slot it owns is its own, even
    // one handed to it by time slicing (never in this thread's tickets).
    for (const auto& entry : shared_->entries) {
      if (entry.active && entry.owner == self) {
        return true;
      }
    }
  }
  return false;
}
Job_slot::Job_slot(Job_manager* manager, unsigned id, uint64_t generation) : manager_(manager), id_(id), generation_(generation) {
  held.push_back({manager, id, generation});
}
Job_slot::~Job_slot() { complete(); }
Job_slot::Job_slot(Job_slot&& o) noexcept : manager_(std::exchange(o.manager_, nullptr)), id_(o.id_), generation_(o.generation_) {}
Job_slot& Job_slot::operator=(Job_slot&& o) noexcept {
  if (this != &o) {
    complete();
    manager_ = std::exchange(o.manager_, nullptr);
    id_ = o.id_;
    generation_ = o.generation_;
  }
  return *this;
}
void Job_slot::adopt(pid_t child, uint64_t units) {
  if (manager_) {
    manager_->adopt(id_, generation_, child, units);
  }
}
void Job_slot::detach() {
  std::erase_if(held, [&](const Ticket& t) { return t.manager == manager_ && t.id == id_ && t.generation == generation_; });
}
void Job_slot::attach() {
  if (manager_) {
    held.push_back({manager_, id_, generation_});
  }
}
void Job_slot::complete(uint64_t peak, bool finished) {
  if (auto* manager = std::exchange(manager_, nullptr)) {
    manager->release(id_, generation_, peak, finished);
  }
}
uint64_t Job_stats::predicted_bytes(uint64_t units) const {
  return static_cast<uint64_t>(std::min<double>(static_cast<double>(UINT64_MAX / 2), job_base_bytes + std::max<uint64_t>(1, units) * bytes_per_unit));
}
void Job_stats::learn(uint64_t bytes, uint64_t units, bool finished) {
  const double extra = bytes > job_base_bytes ? static_cast<double>(bytes - job_base_bytes) : 0;
  if (!finished && extra <= bytes_per_unit * static_cast<double>(units)) {
    return;
  }
  const double total = learned_units + static_cast<double>(units);
  bytes_per_unit = (bytes_per_unit * learned_units + extra) / total;
  learned_units = std::min(total, most_learned_units);
}
Job_slot Job_manager::try_acquire(Job_class cls, uint64_t units, uint64_t prediction, bool record_queue, unsigned reserve_cpus, unsigned threads) {
  return try_admit(probe_(), cls, units, prediction, record_queue, reserve_cpus, threads);
}
Job_slot Job_manager::try_admit(const Host_resources& host, Job_class cls, uint64_t units, uint64_t prediction, bool record_queue, unsigned reserve_cpus,
                                unsigned threads) {
  if (!threads || threads > slots) {
    return {};
  }
  Lock lock(shared_->lock);
  shared_->reap_dead();
  auto& stat = shared_->stats[static_cast<unsigned>(cls)];
  if (!prediction) {
    prediction = stat.predicted_bytes(units);
  }
  bool memory = false;
  const bool reserved
      = reserve_cpus
        && (!shared_->fits_cpu(host, uint64_t(reserve_cpus) + threads) || prediction > host.available || sat_add(host.rss, prediction) > host.ram / 2);
  if (reserved || !shared_->fits(host, prediction, memory, threads)) {
    if (record_queue) {
      ++stat.queued;
    }
    if (memory) {
      ++stat.memory_waits;
    } else {
      ++stat.cpu_waits;
    }
    return {};
  }
  for (unsigned id = 0; id < slots; ++id) {
    auto& e = shared_->entries[id];
    if (e.active || e.paused) {
      continue;
    }
    if (!shared_->active) {
      shared_->baseline = host.rss;
    }
    e.cls = cls;
    e.threads = threads;
    e.units = std::max<uint64_t>(1, units);
    e.predicted = prediction;
    e.baseline = host.rss;
    e.generation = ++shared_->generation;
    e.owner = getpid();
    e.parent = getppid();
    // Publish only after metadata is complete; killed owners cannot leave
    // a half-filled reservation visible to lock recovery.
    e.active.store(true, std::memory_order_release);
    shared_->active += e.threads;
    shared_->reserved = sat_add(shared_->reserved, prediction);
    ++stat.admitted;
    ++stat.active;
    stat.peak = std::max(stat.peak, stat.active);
    return Job_slot(this, id, e.generation);
  }
  return {};
}
uint64_t Host_resources::batch_room(uint64_t target_bytes) const {
  const auto reserve = cost::host_floor_reserve(ram);
  const auto cap = std::min({ram / 2, budget ? budget : ram, target_bytes ? target_bytes : ram});
  // The watchdog grants a minimum for forward progress. Speculation has no such exemption.
  return rss && rss < cap && available > reserve ? std::min(cap - rss, available - reserve) : 0;
}
std::vector<Job_slot> Job_manager::try_batch(Job_class cls, unsigned count, uint64_t units, uint64_t bytes_each, uint64_t target_bytes) {
  if (count < 2 || !bytes_each || owns_slot()) {
    return {};
  }
  auto h = probe_();
  const auto room = h.batch_room(target_bytes);
  const auto limit = std::min<uint64_t>(count, room / bytes_each);
  if (limit < 2) {
    return {};
  }
  // Every slot goes through the same locked reservation table, including
  // other job classes. A first job may always run alone. Never use that
  // exception to launch parallel work, or wait while holding a partial set.
  std::vector<Job_slot> result;
  h.budget = h.rss + room;  // include other reservations when testing the group's tighter target
  for (size_t i = 0; i < limit; ++i) {
    auto slot = try_admit(h, cls, units, bytes_each, false, 0, 1);
    if (!slot) {
      break;
    }
    slot.detach();
    result.push_back(std::move(slot));
    // This batch takes one load sample before dispatch. Its new slots
    // cannot yet be part of that sample, even though they are active.
    h.load += 1;
  }
  if (result.size() < 2) {
    result.clear();
  }
  return result;
}

Job_slot Job_manager::acquire(Job_class cls, uint64_t units, uint64_t prediction) {
  bool queued = false;
  for (;;) {
    auto slot = try_acquire(cls, units, prediction, !queued);
    if (slot) {
      return slot;
    }
    queued = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}
void Job_manager::adopt(unsigned id, uint64_t generation, pid_t pid, uint64_t units) {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  auto& e = shared_->entries[id];
  if (e.generation == generation) {
    e.parent = pid == getpid() ? getppid() : getpid();
    e.owner = pid;
    if (units != 0) {
      e.units = units;
    }
  }
}
void Job_manager::release(unsigned id, uint64_t generation, uint64_t peak, bool finished) {
  // A reaped entry may already be inactive; its thread-local ticket must still
  // disappear so a later manager/slot cannot inherit stale ownership.
  std::erase_if(held, [&](const Ticket& t) { return t.manager == this && t.id == id && t.generation == generation; });
  uint64_t observed_rss = peak;
  if (!observed_rss) {
    try {
      observed_rss = probe_().rss;
    } catch (...) { /* Measurement cannot prevent release. */
    }
  }
  Lock lock(shared_->lock);
  shared_->reap_dead();
  auto& e = shared_->entries[id];
  if (e.generation != generation || (!e.active && !e.paused)) {
    return;
  }
  auto& stat = shared_->stats[static_cast<unsigned>(e.cls)];
  if (e.active) {
    shared_->active -= e.threads;
    --stat.active;
    shared_->reserved -= e.predicted;
  }
  if (observed_rss) {
    const auto grown = observed_rss > e.baseline ? observed_rss - e.baseline : 0;
    // A peak is of the job alone. The growth of this process is of all its running jobs.
    stat.learn(peak ? grown : grown / (stat.active + 1), e.units, finished);
  }
  e.active = e.paused = false;
}
std::array<Job_stats, classes> Job_manager::stats() const {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  return shared_->stats;
}
void Job_manager::report() const {
  const auto all = stats();
  const char* names[] = {"formal", "sim_compile", "bsyn", "place_explore", "formal_prepare"};
  for (unsigned i = 0; i < classes; ++i) {
    if (all[i].admitted) {
      std::printf("jobs[stats]: %s %llu admitted, %u peak, %llu queued, %llu memory waits, %llu CPU waits, %.1f bytes/unit\n", names[i],
                  static_cast<unsigned long long>(all[i].admitted), all[i].peak, static_cast<unsigned long long>(all[i].queued),
                  static_cast<unsigned long long>(all[i].memory_waits), static_cast<unsigned long long>(all[i].cpu_waits), all[i].bytes_per_unit);
    }
  }
}
void Job_manager::reap_tree(pid_t pid) {
  Lock lock(shared_->lock);
  shared_->reap_dead();
  std::vector<pid_t> dead{pid};
  for (size_t i = 0; i < dead.size(); ++i) {
    for (auto& e : shared_->entries) {
      if ((e.active || e.paused) && (e.owner == dead[i] || e.parent == dead[i])) {
        if (e.owner != dead[i] && std::find(dead.begin(), dead.end(), e.owner) == dead.end()) {
          dead.push_back(e.owner);
        }
        if (e.active) {
          shared_->active -= e.threads;
          --shared_->stats[static_cast<unsigned>(e.cls)].active;
          shared_->reserved -= e.predicted;
        }
        e.active = e.paused = false;
      }
    }
  }
}
bool Job_manager::suspend_child(pid_t child) {
  if (child <= 0) {
    return false;
  }
  Lock lock(shared_->lock);
  if (shared_->untracked_dispatchers) {
    return false;
  }
  for (const auto& d : shared_->dispatchers) {
    if (d.group == child && process_alive(d.owner)) {
      return false;
    }
  }
  ::kill(-child, SIGSTOP);  // the child leads its own group (fork_race kill_tree)
  ::kill(child, SIGSTOP);   // and a child whose setpgid failed
  siginfo_t info{};
  // WNOWAIT: observe the stop (or an exit that beat it) without consuming it,
  // so the caller's later wait4 still reaps an exited child normally.
  while (::waitid(P_PID, static_cast<id_t>(child), &info, WSTOPPED | WEXITED | WNOWAIT) < 0) {
    if (errno != EINTR) {
      return false;
    }
  }
  return info.si_code == CLD_STOPPED;
}
Job_manager::Yield::Yield(Job_manager& manager) : manager_(manager) {
  Lock lock(manager_.shared_->lock);
  manager_.shared_->reap_dead();
  const auto self = getpid();
  if (self != manager_.shared_->root) {
    // Serialize registration with suspend_child, before yielding or
    // acquiring any reservation. A cancelled dispatcher may never unwind.
    auto& table = manager_.shared_->dispatchers;
    auto it = std::find_if(table.begin(), table.end(), [](const auto& d) { return !d.owner; });
    if (it == table.end()) {
      it = std::find_if(table.begin(), table.end(), [](const auto& d) { return !process_alive(d.owner); });
    }
    if (it == table.end()) {
      // Inherited work can exceed the number of reservations. Defer
      // preemption until every dispatcher is accounted for again.
      ++manager_.shared_->untracked_dispatchers;
    } else {
      *it = {getpgrp(), self};
      dispatcher_ = static_cast<int>(it - table.begin());
    }
  }
  auto pause = [&](unsigned id) {
    auto& e = manager_.shared_->entries[id];
    e.active = false;
    e.paused = true;
    manager_.shared_->active -= e.threads;
    --manager_.shared_->stats[static_cast<unsigned>(e.cls)].active;
    manager_.shared_->reserved -= e.predicted;
    tickets_.push_back({id, e.generation});
  };
  for (const auto& t : held) {
    if (t.manager == &manager_) {
      auto& e = manager_.shared_->entries[t.id];
      if (e.active && e.generation == t.generation && e.owner == self) {
        pause(t.id);
      }
    }
  }
  if (self != manager_.shared_->root) {
    // Nested: also the slots time slicing handed this process (see nested()).
    for (unsigned id = 0; id < slots; ++id) {
      const auto& e = manager_.shared_->entries[id];
      if (e.active && e.owner == self) {
        pause(id);
      }
    }
  }
}
bool Job_manager::resume(unsigned id, uint64_t generation) {
  const auto h = probe_();
  Lock lock(shared_->lock);
  shared_->reap_dead();
  auto& e = shared_->entries[id];
  if (e.generation != generation || !e.paused) {
    return true;
  }
  bool memory = false;
  if (!shared_->fits(h, e.predicted, memory, e.threads)) {
    return false;
  }
  e.paused = false;
  e.active = true;
  shared_->active += e.threads;
  auto& stat = shared_->stats[static_cast<unsigned>(e.cls)];
  ++stat.active;
  stat.peak = std::max(stat.peak, stat.active);
  shared_->reserved = sat_add(shared_->reserved, e.predicted);
  return true;
}
Job_manager::Yield::~Yield() {
  for (const auto& [id, generation] : tickets_) {
    while (!manager_.resume(id, generation)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  if (manager_.nested()) {
    Lock lock(manager_.shared_->lock);
    if (dispatcher_ >= 0) {
      manager_.shared_->dispatchers[dispatcher_] = {};
    } else {
      --manager_.shared_->untracked_dispatchers;
    }
  }
}
}  // namespace livehd
