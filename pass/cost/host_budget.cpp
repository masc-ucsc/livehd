// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The HOST-WIDE memory budget (see host_mem.hpp, "HOST-WIDE BUDGET"): every
// live lhd process of this user shares one lhd.ram_max_gb. Measured from the
// process table directly (no shared files), published by a watchdog thread.

#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

#include "host_mem.hpp"

#if defined(__APPLE__)
#include <libproc.h>
#include <mach/mach.h>
#include <sys/proc_info.h>
#else
#include <dirent.h>
#include <fcntl.h>
#endif

namespace livehd::cost {
namespace {
constexpr uint64_t kMiB = uint64_t{1} << 20;
constexpr uint64_t kMinHeadroom = 64 * kMiB;  // soft RLIMIT_AS growth always left to report cleanly
constexpr uint64_t kFloorCap = 512 * kMiB;    // the allowance floor: min(this, budget / 4)
constexpr auto kInterval = std::chrono::milliseconds(400);
constexpr size_t kPeers = std::tuple_size_v<decltype(Host_usage::peers)>;

uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

// Published by apply_host_usage(). Atomics only: a forked child may read them
// (arm_child_share, the crash handler) while the watchdog that wrote them does
// not exist there.
std::atomic<uint64_t> g_allowance{0};  // 0 = never sampled: configured_budget_bytes() is the static budget
std::atomic<uint64_t> g_budget{0};     // the budget the allowance was computed from
std::atomic<uint64_t> g_others{0}, g_mine{0}, g_available{0}, g_ram{0};
std::atomic<int> g_nothers{0};
std::atomic<int> g_sample_pid{0};
std::array<std::atomic<int>, kPeers> g_peer_pid{};
std::array<std::atomic<uint64_t>, kPeers> g_peer_bytes{};
std::atomic<uint64_t> g_ceiling{0};  // the soft RLIMIT_AS install_memory_backstop left (0 = none)
std::atomic<bool> g_watchdog{false};
std::atomic<int> g_watchdog_pid{0};  // a forked child has no watchdog thread (and must not take its mutex)
std::atomic<int> g_test_root{0};
// lhd.ram_host_share (default false, owner rule 2026-12-02): the host-wide
// allowance below shrank as OTHER lhd processes grew, so what a run could
// admit -- and whether a racer died at its RLIMIT_AS share -- depended on what
// else ran on the host. Off, every admission and child share uses the FIXED
// per-process ceiling (host_budget_bytes, lhd.ram_max_gb) and the watchdog only
// measures this process and what it started (process_tree_over_budget()); on
// restores the old shrinking allowance.
std::atomic<bool> g_host_share{false};

std::mutex& apply_mutex() {
  static auto* m = new std::mutex;  // leaked: the detached watchdog may run during exit
  return *m;
}

#if defined(__APPLE__)
uint64_t host_available_bytes() {
  static const mach_port_t host = ::mach_host_self();
  vm_statistics64_data_t vm{};
  mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
  if (::host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) != KERN_SUCCESS) {
    return 0;
  }
  // What can still be used without swapping: free + inactive + purgeable
  // (free_count already includes speculative pages; vm_stat prints free -
  // speculative), or -- when clean file cache sits in the active queue -- RAM
  // minus what cannot be reclaimed (Activity Monitor's "memory used": app
  // memory = internal - purgeable, wired, compressed), whichever is larger.
  const uint64_t page = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
  const uint64_t loose = (static_cast<uint64_t>(vm.free_count) + vm.inactive_count + vm.purgeable_count) * page;
  const uint64_t app = vm.internal_page_count > vm.purgeable_count ? vm.internal_page_count - vm.purgeable_count : 0;
  const uint64_t pinned = (app + vm.wire_count + vm.compressor_page_count) * page;
  const uint64_t ram = physical_ram_bytes();
  return std::max(loose, ram > pinned ? ram - pinned : 0);
}
#else
uint64_t read_u64_file(const char* path) {
  std::FILE* f = std::fopen(path, "r");
  if (f == nullptr) {
    return 0;
  }
  unsigned long long v = 0;
  const int n = std::fscanf(f, "%llu", &v);
  std::fclose(f);
  return n == 1 ? v : 0;
}
uint64_t host_available_bytes() {
  uint64_t avail = 0;
  std::FILE* f = std::fopen("/proc/meminfo", "r");
  if (f != nullptr) {
    char line[256];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
      unsigned long long kb = 0;
      if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
        avail = kb * 1024;
        break;
      }
    }
    std::fclose(f);
  }
  // Confined by a cgroup: what is left of ITS limit is what can be used.
  const uint64_t cap = read_u64_file("/sys/fs/cgroup/memory.max"), used = read_u64_file("/sys/fs/cgroup/memory.current");
  if (cap != 0 && used != 0 && cap < (uint64_t{1} << 62)) {
    avail = std::min(avail, cap > used ? cap - used : 0);
  }
  return avail;
}
// Small /proc reads with open/read (no stdio buffers per process).
ssize_t read_small(const char* path, char* buf, size_t len) {
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  const ssize_t n = ::read(fd, buf, len - 1);
  ::close(fd);
  if (n >= 0) {
    buf[n] = '\0';
  }
  return n;
}
#endif

uint64_t other_footprint(int pid) {
#if defined(__APPLE__)
  rusage_info_v4 usage{};
  if (::proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&usage)) != 0) {
    return 0;
  }
  return usage.ri_phys_footprint;
#else
  char path[64], buf[128];
  std::snprintf(path, sizeof(path), "/proc/%d/statm", pid);
  if (read_small(path, buf, sizeof(buf)) <= 0) {
    return 0;
  }
  unsigned long long size = 0, resident = 0;
  if (std::sscanf(buf, "%llu %llu", &size, &resident) != 2) {
    return 0;
  }
  return resident * static_cast<uint64_t>(::sysconf(_SC_PAGE_SIZE));
#endif
}

#if !defined(__APPLE__)
// Appends the processes that the threads of `pid` started and that still run. False when the kernel keeps no such lists.
bool append_children(int pid, std::vector<int>& out) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/%d/task", pid);
  DIR* dir = ::opendir(path);
  if (dir == nullptr) {
    return false;
  }
  bool listed = false;
  while (const dirent* e = ::readdir(dir)) {
    const int tid = std::atoi(e->d_name);
    if (tid <= 0) {
      continue;  // "." and ".."
    }
    std::snprintf(path, sizeof(path), "/proc/%d/task/%d/children", pid, tid);
    std::FILE* f = std::fopen(path, "r");
    if (f == nullptr) {
      continue;  // the thread has just ended
    }
    listed = true;
    for (int child = 0; std::fscanf(f, "%d", &child) == 1;) {
      out.push_back(child);
    }
    std::fclose(f);
  }
  ::closedir(dir);
  return listed;
}
#endif

// Every process of this uid: pid, ppid, named lhd.
void read_process_table(std::vector<Process_row>& rows, bool& ok) {
  rows.clear();
  const int test_root = g_test_root.load(std::memory_order_relaxed);
  const auto named
      = [&](int pid, int ppid, const char* comm) { return test_root != 0 ? ppid == test_root && pid != test_root : std::strcmp(comm, "lhd") == 0; };
#if defined(__APPLE__)
  // Leaked like apply_mutex(): the detached watchdog may sample during exit, after static destructors ran.
  static auto& pids = *new std::vector<int>;  // touched only under apply_mutex()
  const uid_t uid = ::getuid();
  for (int attempt = 0; attempt < 3; ++attempt) {
    pids.resize(std::max<size_t>(pids.size(), 4096));
    const int bytes = ::proc_listpids(PROC_UID_ONLY, uid, pids.data(), static_cast<int>(pids.size() * sizeof(int)));
    if (bytes <= 0) {
      ok = false;
      return;
    }
    const size_t n = static_cast<size_t>(bytes) / sizeof(int);
    if (n >= pids.size()) {
      pids.resize(pids.size() * 2);
      continue;
    }
    for (size_t i = 0; i < n; ++i) {
      if (pids[i] <= 0) {
        continue;
      }
      proc_bsdshortinfo info{};
      if (::proc_pidinfo(pids[i], PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) != static_cast<int>(sizeof(info))) {
        continue;  // exited meanwhile
      }
      info.pbsi_comm[sizeof(info.pbsi_comm) - 1] = '\0';
      const int ppid = static_cast<int>(info.pbsi_ppid);
      rows.push_back({pids[i], ppid, named(pids[i], ppid, info.pbsi_comm)});
    }
    ok = true;
    return;
  }
  ok = false;
#else
  DIR* dir = ::opendir("/proc");
  if (dir == nullptr) {
    ok = false;
    return;
  }
  const uid_t uid = ::getuid();
  while (const dirent* e = ::readdir(dir)) {
    if (e->d_name[0] < '1' || e->d_name[0] > '9') {
      continue;
    }
    struct stat st{};
    if (::fstatat(::dirfd(dir), e->d_name, &st, 0) != 0 || st.st_uid != uid) {
      continue;
    }
    char path[300], buf[512];  // d_name is up to 255 bytes: gcc rejects a smaller buffer under -Werror
    std::snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
    if (read_small(path, buf, sizeof(buf)) <= 0) {
      continue;
    }
    // "pid (comm) S ppid ...": comm may contain spaces and ')'.
    char* lpar = std::strchr(buf, '(');
    char* rpar = std::strrchr(buf, ')');
    if (lpar == nullptr || rpar == nullptr || rpar < lpar) {
      continue;
    }
    *rpar = '\0';
    char state = 0;
    int ppid = 0;
    if (std::sscanf(rpar + 1, " %c %d", &state, &ppid) != 2) {
      continue;
    }
    const int pid = std::atoi(e->d_name);
    rows.push_back({pid, ppid, named(pid, ppid, lpar + 1)});
  }
  ::closedir(dir);
  ok = true;
#endif
}

void install_soft_limit(uint64_t target) {
  struct rlimit rl{};
  if (target == 0 || ::getrlimit(RLIMIT_AS, &rl) != 0) {
    return;
  }
  if (rl.rlim_max != RLIM_INFINITY && target > static_cast<uint64_t>(rl.rlim_max)) {
    target = static_cast<uint64_t>(rl.rlim_max);
  }
  if (rl.rlim_cur != RLIM_INFINITY && static_cast<uint64_t>(rl.rlim_cur) == target) {
    return;
  }
  rl.rlim_cur = static_cast<rlim_t>(target);
  (void)::setrlimit(RLIMIT_AS, &rl);  // Darwin refuses below the current virtual_size: keep the old one
}

// async-signal-safe decimal
size_t put_u64(char* out, uint64_t v) {
  char tmp[24];
  size_t n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + v % 10);
    v /= 10;
  } while (v != 0 && n < sizeof(tmp));
  for (size_t i = 0; i < n; ++i) {
    out[i] = tmp[n - 1 - i];
  }
  return n;
}
}  // namespace

std::vector<Lhd_role> classify_lhd_processes(const std::vector<Process_row>& rows, int self) {
  std::unordered_map<int, size_t> index;
  index.reserve(rows.size() * 2);
  for (size_t i = 0; i < rows.size(); ++i) {
    index.emplace(rows[i].pid, i);
  }
  // Per row: bit0 = known, bit1 = mine (self on the ancestor chain), bit2 = family (an lhd on the chain).
  std::vector<uint8_t> state(rows.size(), 0);
  std::vector<size_t> chain;
  for (size_t start = 0; start < rows.size(); ++start) {
    chain.clear();
    size_t i = start;
    uint8_t inherit = 0;
    for (int depth = 0; depth < 256; ++depth) {
      if (state[i] & 1) {
        inherit = state[i] & 6;
        break;
      }
      chain.push_back(i);
      const auto& row = rows[i];
      const auto up = row.ppid > 0 && row.ppid != row.pid ? index.find(row.ppid) : index.end();
      if (up == index.end() || std::find(chain.begin(), chain.end(), up->second) != chain.end()) {
        break;  // a root (launchd/init, or a parent of another uid), or a ppid loop from pid reuse
      }
      i = up->second;
    }
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
      const auto& row = rows[*it];
      inherit |= (row.pid == self ? 2 : 0) | (row.lhd ? 4 : 0);
      state[*it] = static_cast<uint8_t>(inherit | 1);
    }
  }
  std::vector<Lhd_role> roles(rows.size(), Lhd_role::none);
  for (size_t i = 0; i < rows.size(); ++i) {
    roles[i] = (state[i] & 2) ? Lhd_role::mine : (state[i] & 4) ? Lhd_role::other : Lhd_role::none;
  }
  return roles;
}

uint64_t host_floor_bytes(uint64_t budget) { return std::min(kFloorCap, budget / 4); }

uint64_t host_allowance(uint64_t budget, const Host_usage& usage) {
  if (budget == 0 || !usage.ok) {
    return budget;
  }
  uint64_t allowance = budget > usage.others ? budget - usage.others : 0;
  if (usage.available != 0 && usage.ram != 0) {
    // Host floor: never grow into the last 10% of RAM, whoever holds the rest.
    const uint64_t reserve = host_floor_reserve(usage.ram);
    allowance = std::min(allowance, sat_add(usage.mine, usage.available > reserve ? usage.available - reserve : 0));
  }
  return std::clamp(allowance, host_floor_bytes(budget), budget);
}

uint64_t next_soft_limit(uint64_t vsz, uint64_t allowance, uint64_t mine, uint64_t prev, uint64_t ceiling) {
  const uint64_t room = allowance > mine ? allowance - mine : 0;
  const uint64_t grant = std::max(room, kMinHeadroom);
  uint64_t target = sat_add(vsz, sat_add(grant, grant / 4));
  if (room < kMinHeadroom && prev != 0) {
    target = std::min(target, prev);  // out of room: lower or hold, never creep up
  }
  if (ceiling != 0) {
    target = std::min(target, ceiling);
  }
  return target;
}

uint64_t child_share_bytes(uint64_t allowance, int nsiblings) {
  if (nsiblings <= 1 || allowance == 0) {
    return 0;
  }
  return allowance / static_cast<uint64_t>(nsiblings);
}

Host_usage sample_host_usage() {
  Host_usage usage;
  // Leaked like apply_mutex(): the detached watchdog samples every kInterval and may run during exit. A
  // destructible static was freed by the exit-time destructors while the sampler still cleared and refilled
  // it, corrupting the heap ("free(): chunks in smallbin corrupted" after a successful lhd run).
  static auto& rows = *new std::vector<Process_row>;  // touched only under apply_mutex() or single-threaded tests
  bool ok = false;
  read_process_table(rows, ok);
  usage.ram = physical_ram_bytes();
  usage.available = host_available_bytes();
  usage.mine = process_footprint_bytes();
  if (!ok) {
    return usage;
  }
  const int self = ::getpid();
  const auto roles = classify_lhd_processes(rows, self);
  for (size_t i = 0; i < rows.size(); ++i) {
    if (roles[i] == Lhd_role::none || rows[i].pid == self) {
      continue;
    }
    const uint64_t bytes = other_footprint(rows[i].pid);
    if (roles[i] == Lhd_role::mine) {
      usage.mine = sat_add(usage.mine, bytes);
      continue;
    }
    if (bytes == 0) {
      continue;  // exited meanwhile, or a zombie
    }
    usage.others = sat_add(usage.others, bytes);
    ++usage.nothers;
    // keep the largest kPeers, descending
    Lhd_peer peer{rows[i].pid, bytes};
    for (auto& slot : usage.peers) {
      if (peer.bytes > slot.bytes) {
        std::swap(peer, slot);
      }
    }
  }
  usage.ok = true;
  return usage;
}

std::optional<uint64_t> own_tree_bytes() {
#if defined(__APPLE__)
  return std::nullopt;
#else
  std::vector<int> tree{::getpid()};
  if (!append_children(tree.front(), tree)) {
    return std::nullopt;
  }
  uint64_t bytes = process_footprint_bytes();
  for (size_t i = 1; i < tree.size(); ++i) {
    bytes = sat_add(bytes, other_footprint(tree[i]));
    (void)append_children(tree[i], tree);
  }
  return bytes;
#endif
}

uint64_t apply_host_usage(const Host_usage& usage) {
  const uint64_t budget = host_budget_bytes();
  const uint64_t allowance = host_allowance(budget, usage);
  g_others.store(usage.others, std::memory_order_relaxed);
  g_mine.store(usage.mine, std::memory_order_relaxed);
  g_available.store(usage.available, std::memory_order_relaxed);
  g_ram.store(usage.ram, std::memory_order_relaxed);
  g_nothers.store(usage.nothers, std::memory_order_relaxed);
  for (size_t i = 0; i < kPeers; ++i) {
    g_peer_pid[i].store(usage.peers[i].pid, std::memory_order_relaxed);
    g_peer_bytes[i].store(usage.peers[i].bytes, std::memory_order_relaxed);
  }
  g_budget.store(budget, std::memory_order_relaxed);
  g_allowance.store(allowance, std::memory_order_release);
  g_sample_pid.store(::getpid(), std::memory_order_release);
  const uint64_t ceiling = g_ceiling.load(std::memory_order_relaxed);
  if (g_host_share.load(std::memory_order_relaxed) && ceiling != 0 && allowance != 0) {
    install_soft_limit(next_soft_limit(process_virtual_bytes(), allowance, usage.mine, address_space_limit_bytes(), ceiling));
  }
  return allowance;
}

bool process_tree_over_budget() {
  if (g_sample_pid.load(std::memory_order_acquire) != ::getpid()) {
    return false;
  }
  // g_mine includes descendants, never unrelated jobs. Even when
  // host sharing is disabled the process tree has one fixed ceiling.
  const auto budget = g_budget.load(std::memory_order_relaxed);
  return budget && g_mine.load(std::memory_order_relaxed) > budget;
}

uint64_t refresh_memory_allowance() {
  std::lock_guard<std::mutex> lock(apply_mutex());
  // Only the shared budget asks what other processes hold. To read them all takes thousands of system calls on a busy host.
  if (const auto mine = g_host_share.load(std::memory_order_relaxed) ? std::nullopt : own_tree_bytes()) {
    Host_usage usage;
    usage.mine = *mine;
    usage.ok = true;
    return apply_host_usage(usage);
  }
  return apply_host_usage(sample_host_usage());
}

namespace {
// This process samples itself: a forked child has no watchdog thread, and the mutex it inherits may be held.
bool watched_here() { return g_watchdog.load() && g_watchdog_pid.load(std::memory_order_relaxed) == ::getpid(); }
}  // namespace

void start_memory_watchdog() {
  if (g_watchdog.exchange(true)) {
    return;
  }
  g_watchdog_pid.store(::getpid(), std::memory_order_relaxed);
  (void)refresh_memory_allowance();  // admission sees the host-wide number from the first pass on
  try {
    std::thread([] {
      // Signals belong to the threads that handle them, never to this sampler.
      sigset_t all;
      sigfillset(&all);
      ::pthread_sigmask(SIG_BLOCK, &all, nullptr);
      for (;;) {
        std::this_thread::sleep_for(kInterval);
        (void)refresh_memory_allowance();
      }
    }).detach();
  } catch (...) {  // NOLINT(bugprone-empty-catch) -- no thread: the first sample and the static backstop still hold
  }
}

void set_lhd_family_root_for_test(int root) { g_test_root.store(root, std::memory_order_relaxed); }

void set_host_share(bool on) {
  if (!g_host_share.exchange(on) && on && watched_here()) {
    (void)refresh_memory_allowance();  // the samples so far left the other processes out
  }
}
bool host_share() { return g_host_share.load(std::memory_order_relaxed); }

uint64_t configured_budget_bytes() {
  const uint64_t budget = host_budget_bytes();
  if (!g_host_share.load(std::memory_order_relaxed)) {
    return budget;  // the fixed per-process ceiling: results never depend on other processes
  }
  const uint64_t allowance = g_allowance.load(std::memory_order_acquire);
  return allowance != 0 && budget != 0 ? std::min(allowance, budget) : budget;
}

uint64_t install_memory_backstop(bool replace) {
  const uint64_t limit = arm_address_space_limit(host_budget_bytes(), replace);
  // The ceiling the watchdog re-arms under: ours, or a stricter cap already in
  // force (a caller's ulimit, a parent's share).
  g_ceiling.store(address_space_limit_bytes(), std::memory_order_relaxed);
  if (watched_here()) {
    (void)refresh_memory_allowance();  // a re-armed budget (lhd.ram_max_gb) applies the host-wide share at once
  }
  return limit;
}

uint64_t grant_report_reserve() noexcept {
  const uint64_t cap = address_space_limit_bytes();
  if (cap == 0) {
    return 0;
  }
  const bool watched = g_watchdog.load();
  if (watched && g_watchdog_pid.load(std::memory_order_relaxed) != ::getpid()) {
    return cap;  // a forked child: its parent reports, and the inherited mutex may be held
  }
  std::unique_lock<std::mutex> lock;
  if (watched) {
    lock = std::unique_lock<std::mutex>(apply_mutex());  // a sample in flight must not lower the limit again
  }
  g_ceiling.store(0, std::memory_order_relaxed);  // apply_host_usage() re-arms nothing from here on
  const uint64_t vsz = process_virtual_bytes();
  if (vsz != 0) {
    install_soft_limit(std::max(cap, sat_add(vsz, kMinHeadroom)));
  }
  return address_space_limit_bytes();
}

uint64_t arm_child_share(int nsiblings) {
  const uint64_t share = child_share_bytes(configured_budget_bytes(), nsiblings);
  return share == 0 ? 0 : arm_address_space_limit(share);
}

std::string host_budget_note() {
  const uint64_t allowance = g_allowance.load(std::memory_order_acquire);
  const uint64_t budget = g_budget.load(std::memory_order_relaxed);
  if (!g_host_share.load(std::memory_order_relaxed) || allowance == 0 || allowance >= budget) {
    return {};
  }
  const uint64_t others = g_others.load(std::memory_order_relaxed), mine = g_mine.load(std::memory_order_relaxed);
  const uint64_t avail = g_available.load(std::memory_order_relaxed), ram = g_ram.load(std::memory_order_relaxed);
  const int n = g_nothers.load(std::memory_order_relaxed);
  std::string note = std::format(
      "the lhd.ram_max_gb budget of {} MiB is host-wide (shared by every lhd process of this user) "
      "and left this run {} MiB",
      budget >> 20, allowance >> 20);
  if (n > 0) {
    note += std::format(": {} other lhd process(es) hold {} MiB (", n, others >> 20);
    for (size_t i = 0; i < kPeers; ++i) {
      const int pid = g_peer_pid[i].load(std::memory_order_relaxed);
      if (pid == 0) {
        break;
      }
      note += std::format("{}pid {} {} MiB", i ? ", " : "", pid, g_peer_bytes[i].load(std::memory_order_relaxed) >> 20);
    }
    note += n > static_cast<int>(kPeers) ? ", ...)" : ")";
  }
  const uint64_t reserve = host_floor_reserve(ram);
  if (avail != 0 && ram != 0 && sat_add(mine, avail > reserve ? avail - reserve : 0) < (budget > others ? budget - others : 0)) {
    note += std::format("; the host has {} MiB available and lhd never grows into its last 10% ({} MiB)", avail >> 20, reserve >> 20);
  }
  note += "; run fewer lhd processes at once, or set --set lhd.ram_max_gb=<GiB>";
  return note;
}

void write_host_budget_note(int fd) {
  const uint64_t allowance = g_allowance.load(std::memory_order_acquire);
  const uint64_t budget = g_budget.load(std::memory_order_relaxed);
  if (!g_host_share.load(std::memory_order_relaxed) || allowance == 0 || allowance >= budget) {
    return;
  }
  char buf[512];
  size_t len = 0;
  const auto put = [&](const char* s) {
    const size_t n = std::min(std::strlen(s), sizeof(buf) - len);
    std::memcpy(buf + len, s, n);
    len += n;
  };
  const auto num = [&](uint64_t v) {
    if (len + 24 <= sizeof(buf)) {
      len += put_u64(buf + len, v);
    }
  };
  put("lhd: the lhd.ram_max_gb budget of ");
  num(budget >> 20);
  put(" MiB is host-wide and left this run ");
  num(allowance >> 20);
  put(" MiB");
  const int n = g_nothers.load(std::memory_order_relaxed);
  if (n > 0) {
    put("; other lhd processes:");
    for (size_t i = 0; i < kPeers; ++i) {
      const int pid = g_peer_pid[i].load(std::memory_order_relaxed);
      if (pid <= 0) {
        break;
      }
      put(" pid ");
      num(static_cast<uint64_t>(pid));
      put(" ");
      num(g_peer_bytes[i].load(std::memory_order_relaxed) >> 20);
      put(" MiB");
    }
  }
  put("; run fewer lhd processes at once, or set --set lhd.ram_max_gb=<GiB>\n");
  (void)!::write(fd, buf, len);
}

}  // namespace livehd::cost
