// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bench.hpp"

#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach.h>
#endif
#ifdef __linux__
#include <dirent.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/node_hash_set.h"

namespace livehd::bench {

namespace detail {
std::atomic<bool> recording{false};

struct Hw {
  uint64_t instructions = 0, cycles = 0, cache_misses = 0, branch_misses = 0;
};

// What a phase needs from its start until its end. Owned by its Scope; the recorder's list of open phases points
// at it so the sampler can raise its peak.
struct Phase_open {
  Phase_open* parent       = nullptr;
  unsigned    depth        = 0;
  bool        has_child    = false;
  uint64_t    process_cpu0 = 0, children_cpu0 = 0, mem0 = 0;
  uint64_t    peak = 0;  // under Recorder::mu
  double      busy = 0;  // most threads busy at once (a 100 ms average); under Recorder::mu
  Hw          hw0;
};
}  // namespace detail

namespace {
using detail::Hw;
using detail::Phase_open;

constexpr uint64_t kSampleNs    = 20'000'000;   // memory and peaks
constexpr uint64_t kCpuWindowNs = 100'000'000;  // busy threads, instructions per cycle
constexpr uint64_t kFlushNs     = 500'000'000;  // events reach the file: a killed run loses at most this much

// One clock for every process of a run (a child's events are merged into its parent's trace).
uint64_t wall_ns() noexcept {
#ifdef __APPLE__
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
  timespec ts{};
  ::clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

uint64_t cpu_ns(clockid_t id) noexcept {
  timespec ts{};
  if (::clock_gettime(id, &ts) != 0) {
    return 0;
  }
  return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

// CPU of the children this process has waited for.
uint64_t children_cpu_ns() noexcept {
  rusage ru{};
  if (::getrusage(RUSAGE_CHILDREN, &ru) != 0) {
    return 0;
  }
  const auto ns = [](const timeval& tv) {
    return static_cast<uint64_t>(tv.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(tv.tv_usec) * 1000ULL;
  };
  return ns(ru.ru_utime) + ns(ru.ru_stime);
}

enum class Kind : uint8_t { slice, phase_begin, phase_end, counter, thread_name, process_name };

struct Event {
  Kind        kind     = Kind::slice;
  uint32_t    lane     = 0;
  const char* category = nullptr;
  const char* name     = nullptr;
  uint64_t    ts_ns = 0, dur_ns = 0, cpu_ns = 0;
  double      value = 0;  // counter
  std::string text;       // slice: its detail; phase_end: JSON members; *_name: the name
};

struct Agg {
  uint64_t n = 0, wall_ns = 0, cpu_ns = 0;
};

struct Row {  // one finished phase
  const char* name  = nullptr;
  unsigned    depth = 0;
  bool        leaf  = true;
  uint64_t    ts_ns = 0, wall_ns = 0, cpu_ns = 0, children_ns = 0;
  uint64_t    mem0 = 0, mem1 = 0, peak = 0;
  double      busy = 0;
  Hw          hw;
};

struct Thread_state {
  std::mutex                                         mu;  // events, slices: this thread and the flusher
  std::vector<Event>                                 events;
  absl::flat_hash_map<const char*, Agg>              slices;  // by name, every slice (also the ones too short to keep)
  absl::flat_hash_map<std::string_view, const char*> names;
  uint64_t                                           generation = 0;
  bool                                               attached   = false;
  uint32_t                                           lane       = 0;
  const char*                                        current    = nullptr;
  Phase_open*                                        phase      = nullptr;
};

struct Probe {
  uint64_t mem = 0;
  Hw       hw;
};

struct Recorder {
  std::mutex                            mu;
  std::condition_variable               cv;
  Config                                cfg;
  int                                   fd     = -1;
  pid_t                                 pid    = 0;
  bool                                  active = false, stop = false;
  uint64_t                              start_ns = 0, start_cpu = 0, start_children = 0, min_slice_ns = 0;
  std::thread                           sampler;
  std::vector<Thread_state*>            live;
  std::vector<char>                     lane_busy, lane_named;
  std::vector<Event>                    pending;  // of threads that ended, and the counters
  absl::flat_hash_map<const char*, Agg> slices;   // of threads that ended
  std::vector<Phase_open*>              open;
  std::vector<Row>                      rows;
  uint64_t                              mem_peak    = 0;
  uint64_t                              main_thread = 0;  // the system's id of the thread that started the recording
  bool                                  hw_ok = false, hw_misses = false;
#ifdef __linux__
  int  statm_fd = -1;
  int  hw_fd[4] = {-1, -1, -1, -1};
  long page     = 4096;
#endif
};

// Never destroyed: threads may end (and hand in their events) after main returned.
Recorder& rec() {
  static auto* r = new Recorder;
  return *r;
}
std::atomic<uint64_t> g_generation{0};  // changes when a recording starts and when it ends
std::atomic<bool>     g_forked{false};  // this is a forked child: the recorder belongs to the parent

std::mutex                        g_names_mu;
absl::node_hash_set<std::string>& all_names() {
  static auto* names = new absl::node_hash_set<std::string>;
  return *names;
}

const char* intern(Thread_state& t, std::string_view s) {
  if (const auto it = t.names.find(s); it != t.names.end()) {
    return it->second;
  }
  const std::string* stored = nullptr;
  {
    std::lock_guard lock(g_names_mu);
    stored = &*all_names().emplace(s).first;
  }
  t.names.emplace(std::string_view(*stored), stored->c_str());
  return stored->c_str();
}

Probe probe(const Recorder& r) noexcept {
  Probe p;
#if defined(__APPLE__)
  rusage_info_v4 info{};
  if (::proc_pid_rusage(r.pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&info)) == 0) {
    p.mem             = info.ri_phys_footprint;  // what Activity Monitor shows: resident plus compressed
    p.hw.instructions = info.ri_instructions;
    p.hw.cycles       = info.ri_cycles;
  }
#elif defined(__linux__)
  char          buf[128];
  const ssize_t n = ::pread(r.statm_fd, buf, sizeof(buf) - 1, 0);  // "size resident shared ...", in pages
  if (n > 0) {
    buf[n]    = 0;
    char* end = nullptr;
    (void)std::strtoull(buf, &end, 10);
    p.mem = std::strtoull(end, nullptr, 10) * static_cast<uint64_t>(r.page);
  }
  if (r.hw_ok) {
    uint64_t* const slot[4] = {&p.hw.instructions, &p.hw.cycles, &p.hw.cache_misses, &p.hw.branch_misses};
    for (int i = 0; i < 4; ++i) {
      uint64_t value = 0;
      if (r.hw_fd[i] >= 0 && ::read(r.hw_fd[i], &value, sizeof(value)) == static_cast<ssize_t>(sizeof(value))) {
        *slot[i] = value;
      }
    }
  }
#else
  (void)r;
#endif
  return p;
}

// Every thread of the process, also the ones no instrumented region ever ran on (a library's own pool), with the
// CPU each has used so far. Empty where the host does not say.
struct Os_thread {
  uint64_t id = 0, cpu_ns = 0;
};

uint64_t this_thread_id() noexcept {
#if defined(__APPLE__)
  uint64_t id = 0;
  ::pthread_threadid_np(nullptr, &id);
  return id;
#elif defined(__linux__)
  return static_cast<uint64_t>(::syscall(SYS_gettid));
#else
  return 0;
#endif
}

void os_threads(std::vector<Os_thread>& out) noexcept {
  out.clear();
#if defined(__APPLE__)
  thread_act_array_t     list  = nullptr;
  mach_msg_type_number_t count = 0;
  if (::task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) {
    return;
  }
  for (mach_msg_type_number_t i = 0; i < count; ++i) {
    thread_basic_info_data_t      basic{};
    thread_identifier_info_data_t ident{};
    mach_msg_type_number_t        basic_count = THREAD_BASIC_INFO_COUNT, ident_count = THREAD_IDENTIFIER_INFO_COUNT;
    if (::thread_info(list[i], THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&basic), &basic_count) == KERN_SUCCESS
        && ::thread_info(list[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&ident), &ident_count) == KERN_SUCCESS) {
      const auto seconds = static_cast<uint64_t>(basic.user_time.seconds) + static_cast<uint64_t>(basic.system_time.seconds);
      const auto micros
          = static_cast<uint64_t>(basic.user_time.microseconds) + static_cast<uint64_t>(basic.system_time.microseconds);
      out.push_back({ident.thread_id, seconds * 1'000'000'000ULL + micros * 1000ULL});
    }
    ::mach_port_deallocate(mach_task_self(), list[i]);
  }
  ::vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), count * sizeof(thread_act_t));
#elif defined(__linux__)
  DIR* dir = ::opendir("/proc/self/task");
  if (dir == nullptr) {
    return;
  }
  while (const dirent* entry = ::readdir(dir)) {
    if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
      continue;
    }
    char path[300];  // d_name is up to 255 bytes (gcc 14 -Wformat-truncation)
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/schedstat", entry->d_name);  // "run_ns wait_ns slices"
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      continue;  // the thread ended, or the kernel keeps no scheduler statistics
    }
    char          buf[64];
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n > 0) {
      buf[n] = 0;
      out.push_back({std::strtoull(entry->d_name, nullptr, 10), std::strtoull(buf, nullptr, 10)});
    }
  }
  ::closedir(dir);
#endif
}

Hw operator-(const Hw& a, const Hw& b) {
  return {a.instructions - b.instructions, a.cycles - b.cycles, a.cache_misses - b.cache_misses, a.branch_misses - b.branch_misses};
}

void note_mem(Recorder& r, uint64_t mem) {  // r.mu held
  r.mem_peak = std::max(r.mem_peak, mem);
  for (auto* p : r.open) {
    p->peak = std::max(p->peak, mem);
  }
}

double mb(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }
double ms(uint64_t ns) { return static_cast<double>(ns) / 1e6; }
double sec(uint64_t ns) { return static_cast<double>(ns) / 1e9; }

void append_escaped(std::string& out, std::string_view s) {
  for (const char c : s) {
    switch (c) {
      case '"' : out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          std::format_to(std::back_inserter(out), "\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
        } else {
          out += c;
        }
    }
  }
}

// Microseconds with the nanoseconds as decimals.
void append_us(std::string& out, uint64_t ns) { std::format_to(std::back_inserter(out), "{}.{:03}", ns / 1000, ns % 1000); }

void append_event(std::string& out, pid_t pid, const Event& e) {
  const auto head = [&](std::string_view ph) {
    std::format_to(std::back_inserter(out), ",\n{{\"ph\":\"{}\",\"pid\":{},\"tid\":{}", ph, static_cast<long>(pid), e.lane);
  };
  const auto ts = [&] {
    out += ",\"ts\":";
    append_us(out, e.ts_ns);
  };
  const auto named = [&] {
    out += ",\"cat\":\"";
    append_escaped(out, e.category ? e.category : "");
    out += "\",\"name\":\"";
    append_escaped(out, e.name ? e.name : "");
    out += '"';
  };
  switch (e.kind) {
    case Kind::slice:
      head("X");
      ts();
      out += ",\"dur\":";
      append_us(out, e.dur_ns);
      named();
      std::format_to(std::back_inserter(out), ",\"args\":{{\"cpu_ms\":{:.3f}", ms(e.cpu_ns));
      if (!e.text.empty()) {
        out += ",\"detail\":\"";
        append_escaped(out, e.text);
        out += '"';
      }
      out += "}}";
      break;
    case Kind::phase_begin:
      head("B");
      ts();
      named();
      out += '}';
      break;
    case Kind::phase_end:
      head("E");
      ts();
      out += ",\"args\":{";
      out += e.text;
      out += "}}";
      break;
    case Kind::counter:
      head("C");
      ts();
      out += ",\"name\":\"";
      append_escaped(out, e.name);
      out += "\",\"args\":{\"";
      append_escaped(out, e.name);
      std::format_to(std::back_inserter(out), "\":{:.2f}}}}}", e.value);
      break;
    case Kind::thread_name:
      head("M");
      out += ",\"name\":\"thread_name\",\"args\":{\"name\":\"";
      append_escaped(out, e.text);
      out += "\"}}";
      head("M");
      std::format_to(std::back_inserter(out), ",\"name\":\"thread_sort_index\",\"args\":{{\"sort_index\":{}}}}}", e.lane);
      break;
    case Kind::process_name:
      head("M");
      out += ",\"name\":\"process_name\",\"args\":{\"name\":\"";
      append_escaped(out, e.text);
      out += "\"}}";
      break;
  }
}

void write_all(int fd, std::string_view text) noexcept {
  while (!text.empty()) {
    const ssize_t n = ::write(fd, text.data(), text.size());
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return;  // a full disk loses the trace, never the run
    }
    text.remove_prefix(static_cast<size_t>(n));
  }
}

void flush_locked(Recorder& r) {  // r.mu held
  std::vector<Event> batch;
  batch.swap(r.pending);
  for (auto* t : r.live) {
    std::lock_guard lock(t->mu);
    batch.insert(batch.end(), std::make_move_iterator(t->events.begin()), std::make_move_iterator(t->events.end()));
    t->events.clear();
  }
  if (batch.empty() || r.fd < 0) {
    return;
  }
  std::string out;
  out.reserve(batch.size() * 160);
  for (const auto& e : batch) {
    append_event(out, r.pid, e);
  }
  write_all(r.fd, out);
}

void counter(Recorder& r, const char* name, uint64_t ts, double value) {  // r.mu held
  Event e;
  e.kind  = Kind::counter;
  e.name  = name;
  e.ts_ns = ts;
  e.value = value;
  r.pending.push_back(std::move(e));
}

const char* thread_counter_name(uint32_t slot) {
  const auto      text = slot == 0 ? std::string{"cpu main"} : std::format("cpu thread {}", slot);
  std::lock_guard lock(g_names_mu);
  return all_names().emplace(text).first->c_str();
}

void sampler_main(Recorder& r) {
  std::unique_lock lock(r.mu);
  uint64_t         window_ns = wall_ns(), window_cpu = cpu_ns(CLOCK_PROCESS_CPUTIME_ID), last_flush = window_ns;
  Hw               window_hw  = probe(r).hw;
  uint64_t         mem_shown  = 0;
  double           busy_shown = -1, ipc_shown = -1;
  // One counter track per thread of the process: how busy it was in each window. A track is handed to the next
  // new thread once its thread has ended; track 0 is the thread that started the recording.
  struct Seen {
    uint64_t    cpu_ns = 0;
    uint32_t    slot   = 0;
    double      shown  = 0;
    bool        alive  = false;
    const char* name   = nullptr;
  };
  absl::flat_hash_map<uint64_t, Seen> seen;
  std::vector<char>                   slot_busy{1};  // slot 0 waits for the main thread
  std::vector<Os_thread>              threads;
  bool                                first_window = true;
  while (!r.stop) {
    r.cv.wait_for(lock, std::chrono::nanoseconds(kSampleNs));
    const auto now = wall_ns();
    const auto p   = probe(r);
    note_mem(r, p.mem);
    // a change of 1 MiB or 1%, whichever is larger: an hour of a steady run is a handful of points
    const auto step = std::max<uint64_t>(1ULL << 20, mem_shown / 100);
    if (p.mem > mem_shown + step || p.mem + step < mem_shown || r.stop) {
      counter(r, "mem_mb", now, mb(p.mem));
      mem_shown = p.mem;
    }
    if (now - window_ns >= kCpuWindowNs || r.stop) {
      const auto   cpu  = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
      const double busy = now > window_ns ? static_cast<double>(cpu - window_cpu) / static_cast<double>(now - window_ns) : 0;
      if (std::abs(busy - busy_shown) >= 0.05 || r.stop) {
        counter(r, "threads_busy", now, busy);
        busy_shown = busy;
      }
      for (auto* phase : r.open) {
        phase->busy = std::max(phase->busy, busy);
      }
      os_threads(threads);
      for (auto& [id, s] : seen) {
        s.alive = false;
      }
      for (const auto& t : threads) {
        auto [it, fresh] = seen.try_emplace(t.id);
        auto& s          = it->second;
        if (fresh) {
          if (t.id != r.main_thread) {
            s.slot = 1;
            while (s.slot < slot_busy.size() && slot_busy[s.slot] != 0) {
              ++s.slot;
            }
            if (s.slot == slot_busy.size()) {
              slot_busy.push_back(0);
            }
            slot_busy[s.slot] = 1;
          }
          // a thread first seen in the first window was running before the recording: only its later CPU counts
          s.cpu_ns = first_window ? t.cpu_ns : 0;
        }
        s.alive = true;
        const double use
            = std::min(1.0, static_cast<double>(t.cpu_ns - std::min(t.cpu_ns, s.cpu_ns)) / static_cast<double>(now - window_ns));
        s.cpu_ns = t.cpu_ns;
        if (std::abs(use - s.shown) >= 0.05) {
          if (s.name == nullptr) {
            s.name = thread_counter_name(s.slot);
          }
          counter(r, s.name, now, use);
          s.shown = use;
        }
      }
      for (auto it = seen.begin(); it != seen.end();) {
        if (it->second.alive) {
          ++it;
          continue;
        }
        if (it->second.shown != 0) {
          counter(r, it->second.name, now, 0);
        }
        if (it->second.slot != 0) {
          slot_busy[it->second.slot] = 0;
        }
        seen.erase(it++);
      }
      first_window = false;
      if (r.hw_ok) {
        const auto d = p.hw - window_hw;
        if (d.cycles != 0) {
          const double ipc = static_cast<double>(d.instructions) / static_cast<double>(d.cycles);
          if (std::abs(ipc - ipc_shown) >= 0.05) {
            counter(r, "ipc", now, ipc);
            ipc_shown = ipc;
          }
        }
        window_hw = p.hw;
      }
      window_ns  = now;
      window_cpu = cpu;
    }
    if (now - last_flush >= kFlushNs) {
      flush_locked(r);
      last_flush = now;
    }
  }
}

void attach(Thread_state& t, uint64_t generation) {
  auto&           r = rec();
  std::lock_guard lock(r.mu);
  t.events.clear();
  t.slices.clear();
  t.current    = nullptr;
  t.phase      = nullptr;
  t.generation = generation;
  t.attached   = false;
  if (!r.active || generation != g_generation.load(std::memory_order_relaxed)) {
    return;
  }
  uint32_t lane = 0;
  while (lane < r.lane_busy.size() && r.lane_busy[lane] != 0) {
    ++lane;
  }
  if (lane == r.lane_busy.size()) {
    r.lane_busy.push_back(0);
    r.lane_named.push_back(0);
  }
  r.lane_busy[lane] = 1;
  t.lane            = lane;
  t.attached        = true;
  r.live.push_back(&t);
  if (r.lane_named[lane] == 0) {
    r.lane_named[lane] = 1;
    Event e;
    e.kind = Kind::thread_name;
    e.lane = lane;
    e.text = lane == 0 ? std::string{"main"} : std::format("thread {}", lane);
    r.pending.push_back(std::move(e));
  }
}

struct Thread_handle {
  Thread_state* state = nullptr;
  ~Thread_handle() {
    if (state == nullptr) {
      return;
    }
    if (!g_forked.load(std::memory_order_relaxed)) {
      auto&           r = rec();
      std::lock_guard lock(r.mu);
      if (r.active && state->attached && state->generation == g_generation.load(std::memory_order_relaxed)) {
        std::lock_guard mine(state->mu);
        r.pending.insert(r.pending.end(),
                         std::make_move_iterator(state->events.begin()),
                         std::make_move_iterator(state->events.end()));
        for (const auto& [name, agg] : state->slices) {
          auto& sum    = r.slices[name];
          sum.n       += agg.n;
          sum.wall_ns += agg.wall_ns;
          sum.cpu_ns  += agg.cpu_ns;
        }
        r.lane_busy[state->lane] = 0;
        std::erase(r.live, state);
      }
    }
    delete state;
  }
};

Thread_state& me() {
  thread_local Thread_handle handle;
  if (handle.state == nullptr) {
    handle.state = new Thread_state;
  }
  auto&      t          = *handle.state;
  const auto generation = g_generation.load(std::memory_order_relaxed);
  if (t.generation != generation) {
    attach(t, generation);
  }
  return t;
}

void forked_child() {  // pthread_atfork: async-signal-safe stores only
  g_forked.store(true, std::memory_order_relaxed);
  detail::recording.store(false, std::memory_order_relaxed);
}

#ifdef __linux__
int open_counter(uint64_t config) {
  perf_event_attr attr;
  std::memset(&attr, 0, sizeof(attr));
  attr.type           = PERF_TYPE_HARDWARE;
  attr.size           = sizeof(attr);
  attr.config         = config;
  attr.exclude_kernel = 1;
  attr.exclude_hv     = 1;
  attr.inherit        = 1;  // the threads (and forked children) started from now on count too
  return static_cast<int>(::syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC));
}
#endif

struct Child_total {
  uint64_t n = 0, wall_ns = 0, cpu_ns = 0, peak = 0;
};

std::string build_table(const Recorder& r, uint64_t wall, uint64_t cpu, uint64_t children, unsigned jobs,
                        const std::vector<std::pair<std::string, Child_total>>& child_rows) {
  struct Group {
    const char* name  = nullptr;
    unsigned    depth = 0;
    bool        leaf  = true;
    uint64_t    first = 0, n = 0, wall = 0, cpu = 0, children = 0, mem1 = 0, peak = 0;
    int64_t     delta = 0;
    double      busy  = 0;
    Hw          hw;
  };
  std::vector<Group>                       groups;
  absl::flat_hash_map<const char*, size_t> index;
  for (const auto& row : r.rows) {
    const auto [it, fresh] = index.try_emplace(row.name, groups.size());
    if (fresh) {
      groups.emplace_back();
      groups.back().name  = row.name;
      groups.back().depth = row.depth;
      groups.back().first = row.ts_ns;
    }
    auto& g             = groups[it->second];
    g.depth             = std::min(g.depth, row.depth);
    g.first             = std::min(g.first, row.ts_ns);
    g.leaf              = g.leaf && row.leaf;
    g.n                += 1;
    g.wall             += row.wall_ns;
    g.cpu              += row.cpu_ns;
    g.children         += row.children_ns;
    g.mem1              = row.mem1;
    g.peak              = std::max(g.peak, row.peak);
    g.busy              = std::max(g.busy, row.busy);
    g.delta            += static_cast<int64_t>(row.mem1) - static_cast<int64_t>(row.mem0);
    g.hw.instructions  += row.hw.instructions;
    g.hw.cycles        += row.hw.cycles;
    g.hw.cache_misses  += row.hw.cache_misses;
    g.hw.branch_misses += row.hw.branch_misses;
  }
  std::ranges::stable_sort(groups, {}, &Group::first);

  const auto threads = [](uint64_t cpu_ns_, uint64_t wall_ns_) {
    return wall_ns_ == 0 ? 0.0 : static_cast<double>(cpu_ns_) / static_cast<double>(wall_ns_);
  };
  std::string out;
  const auto  add = [&out]<typename... Args>(std::format_string<Args...> fmt, Args&&... args) {
    std::format_to(std::back_inserter(out), fmt, std::forward<Args>(args)...);
  };
  add("lhd bench: {}: {:.3f} s wall, {:.3f} s cpu ({:.2f} threads",
      r.cfg.process,
      sec(wall),
      sec(cpu + children),
      threads(cpu + children, wall));
  if (jobs != 0) {
    add(", lhd.jobs={}", jobs);
  }
  add("), peak memory {:.0f} MB\n", mb(r.mem_peak));

  size_t width = 5;
  for (const auto& g : groups) {
    width = std::max(width, 2 * static_cast<size_t>(g.depth) + std::strlen(g.name));
  }
  width = std::min<size_t>(width, 56);
  if (!groups.empty()) {
    add("  {:<{}} {:>6} {:>10} {:>6} {:>8} {:>8} {:>9} {:>9} {:>9} {:>9}",
        "phase",
        width,
        "n",
        "wall s",
        "%",
        "threads",
        "max thr",
        "child s",
        "mem MB",
        "peak MB",
        "delta MB");
    if (r.hw_ok) {
      add(" {:>6}", "ipc");
      if (r.hw_misses) {
        add(" {:>10} {:>11}", "cache MPKI", "branch MPKI");
      }
    }
    out += '\n';
  }
  for (const auto& g : groups) {
    const std::string label = std::string(2 * static_cast<size_t>(g.depth), ' ') + g.name;
    add("  {:<{}} {:>6} {:>10.3f} {:>6.1f} {:>8.2f}",
        label,
        width,
        g.n,
        sec(g.wall),
        wall == 0 ? 0.0 : 100.0 * sec(g.wall) / sec(wall),
        threads(g.cpu + g.children, g.wall));
    // the busiest 100 ms; a phase shorter than that never saw a whole one
    add(" {:>8.2f}", std::max(g.busy, std::min(threads(g.cpu, g.wall), static_cast<double>(std::thread::hardware_concurrency()))));
    if (g.children != 0) {
      add(" {:>9.3f}", sec(g.children));
    } else {
      add(" {:>9}", "");
    }
    add(" {:>9.0f} {:>9.0f} {:>+9.0f}", mb(g.mem1), mb(g.peak), static_cast<double>(g.delta) / (1024.0 * 1024.0));
    if (r.hw_ok) {
      if (g.hw.cycles != 0) {
        add(" {:>6.2f}", static_cast<double>(g.hw.instructions) / static_cast<double>(g.hw.cycles));
      } else {
        add(" {:>6}", "");
      }
      if (r.hw_misses && g.hw.instructions != 0) {
        const double kilo = static_cast<double>(g.hw.instructions) / 1000.0;
        add(" {:>10.2f} {:>11.2f}", static_cast<double>(g.hw.cache_misses) / kilo, static_cast<double>(g.hw.branch_misses) / kilo);
      }
    }
    out += '\n';
    // what the run's own phase spent in none of the steps below it
    if (g.depth == 0) {
      uint64_t inside = 0;
      for (const auto& step : groups) {
        inside += step.depth == 1 ? step.wall : 0;
      }
      if (inside != 0 && inside < g.wall) {
        add("  {:<{}} {:>6} {:>10.3f} {:>6.1f}\n",
            "  (in no phase)",
            width,
            "",
            sec(g.wall - inside),
            wall == 0 ? 0.0 : 100.0 * sec(g.wall - inside) / sec(wall));
      }
    }
  }

  std::vector<std::pair<const char*, Agg>> slices(r.slices.begin(), r.slices.end());
  std::ranges::sort(slices, [](const auto& a, const auto& b) {
    return a.second.wall_ns != b.second.wall_ns ? a.second.wall_ns > b.second.wall_ns : std::strcmp(a.first, b.first) < 0;
  });
  if (!slices.empty()) {
    constexpr size_t kShown = 30;
    add("regions inside the phases, summed over the threads that ran them{}:\n",
        slices.size() > kShown ? std::format(" (the {} longest of {})", kShown, slices.size()) : std::string{});
    size_t region_width = 6;
    for (size_t i = 0; i < slices.size() && i < kShown; ++i) {
      region_width = std::max(region_width, std::strlen(slices[i].first));
    }
    add("  {:<{}} {:>8} {:>10} {:>10}\n", "region", region_width, "n", "wall s", "cpu s");
    for (size_t i = 0; i < slices.size() && i < kShown; ++i) {
      add("  {:<{}} {:>8} {:>10.3f} {:>10.3f}\n",
          slices[i].first,
          region_width,
          slices[i].second.n,
          sec(slices[i].second.wall_ns),
          sec(slices[i].second.cpu_ns));
    }
  }
  if (!child_rows.empty()) {
    add("child lhd processes (their events are in the trace):\n");
    size_t process_width = 7;
    for (const auto& [name, total] : child_rows) {
      process_width = std::max(process_width, name.size());
    }
    add("  {:<{}} {:>8} {:>10} {:>10} {:>9}\n", "process", process_width, "n", "wall s", "cpu s", "peak MB");
    for (const auto& [name, total] : child_rows) {
      add("  {:<{}} {:>8} {:>10.3f} {:>10.3f} {:>9.0f}\n",
          name,
          process_width,
          total.n,
          sec(total.wall_ns),
          sec(total.cpu_ns),
          mb(total.peak));
    }
  }
  // The steps worth a look when the run has jobs to give: long, and on one thread.
  if (jobs > 1) {
    bool first = true;
    for (const auto& g : groups) {
      if (!g.leaf || g.wall < 1'000'000'000ULL || 20 * g.wall < wall || threads(g.cpu + g.children, g.wall) >= 1.3) {
        continue;
      }
      if (first) {
        add("single-threaded steps (lhd.jobs={}):\n", jobs);
        first = false;
      }
      add("  {}: {:.3f} s ({:.1f}% of the run) on {:.2f} threads\n",
          g.name,
          sec(g.wall),
          100.0 * sec(g.wall) / sec(wall),
          threads(g.cpu + g.children, g.wall));
    }
  }
  return out;
}

}  // namespace

bool start(const Config& config, std::string* children_dir) {
  static std::once_flag fork_hook;
  std::call_once(fork_hook, [] { ::pthread_atfork(nullptr, nullptr, forked_child); });

  auto& r = rec();
  {
    std::lock_guard lock(r.mu);
    if (r.active || g_forked.load(std::memory_order_relaxed)) {
      return false;
    }
    r.cfg = config;
    r.pid = ::getpid();
    std::error_code ec;
    if (r.cfg.fragment) {
      // the start time keeps a recycled pid from replacing an earlier worker's fragment
      r.cfg.path
          = (std::filesystem::path(r.cfg.children_dir) / std::format("{}_{}.json", static_cast<long>(r.pid), wall_ns())).string();
    } else {
      r.cfg.children_dir.clear();
    }
    if (const auto parent = std::filesystem::path(r.cfg.path).parent_path(); !parent.empty()) {
      std::filesystem::create_directories(parent, ec);
    }
    r.fd = ::open(r.cfg.path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (r.fd < 0) {
      return false;
    }
    if (children_dir != nullptr && !r.cfg.fragment) {
      const auto absolute = std::filesystem::absolute(r.cfg.path, ec);
      if (!ec) {
        auto directory = (absolute.parent_path() / ".lhd-bench-XXXXXX").string();
        if (::mkdtemp(directory.data()) != nullptr) {
          r.cfg.children_dir = std::move(directory);
        }
      }
      *children_dir = r.cfg.children_dir;
    }
    r.stop         = false;
    r.min_slice_ns = static_cast<uint64_t>(r.cfg.min_slice_us) * 1000ULL;
    r.live.clear();
    r.lane_busy.clear();
    r.lane_named.clear();
    r.pending.clear();
    r.slices.clear();
    r.open.clear();
    r.rows.clear();
    r.hw_ok = r.hw_misses = false;
#if defined(__APPLE__)
    r.hw_ok = r.cfg.hw;  // instructions and cycles of the process; this host exposes no miss counters to a user process
#elif defined(__linux__)
    r.page     = ::sysconf(_SC_PAGESIZE);
    r.statm_fd = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (r.cfg.hw) {
      r.hw_fd[0]  = open_counter(PERF_COUNT_HW_INSTRUCTIONS);
      r.hw_fd[1]  = open_counter(PERF_COUNT_HW_CPU_CYCLES);
      r.hw_fd[2]  = open_counter(PERF_COUNT_HW_CACHE_MISSES);
      r.hw_fd[3]  = open_counter(PERF_COUNT_HW_BRANCH_MISSES);
      r.hw_ok     = r.hw_fd[0] >= 0 && r.hw_fd[1] >= 0;
      r.hw_misses = r.hw_ok && r.hw_fd[2] >= 0 && r.hw_fd[3] >= 0;
    }
#endif
    r.start_ns       = wall_ns();
    r.start_cpu      = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
    r.start_children = children_cpu_ns();
    r.mem_peak       = probe(r).mem;
    r.main_thread    = this_thread_id();
    if (r.cfg.fragment) {
      Event e;
      e.kind = Kind::process_name;
      e.text = r.cfg.process;
      r.pending.push_back(std::move(e));
    } else {
      std::string head = std::format("[\n{{\"ph\":\"M\",\"pid\":{},\"tid\":0,\"name\":\"process_name\",\"args\":{{\"name\":\"",
                                     static_cast<long>(r.pid));
      append_escaped(head, r.cfg.process);
      head += "\"}}";
      write_all(r.fd, head);
    }
    r.active = true;
    g_generation.fetch_add(1, std::memory_order_relaxed);
  }
  detail::recording.store(true, std::memory_order_relaxed);
  (void)me();  // the starting thread is the "main" track
  r.sampler = std::thread([&r] { sampler_main(r); });
  return true;
}

Report finish(unsigned jobs) {
  auto& r = rec();
  {
    std::lock_guard lock(r.mu);
    if (!r.active || r.pid != ::getpid() || g_forked.load(std::memory_order_relaxed)) {
      return {};
    }
    r.stop = true;
  }
  detail::recording.store(false, std::memory_order_relaxed);
  r.cv.notify_all();
  if (r.sampler.joinable()) {
    r.sampler.join();  // its last turn records the final memory and busy-thread points
  }

  Report          report;
  std::lock_guard lock(r.mu);
  const auto      wall     = wall_ns() - r.start_ns;
  const auto      cpu      = cpu_ns(CLOCK_PROCESS_CPUTIME_ID) - r.start_cpu;
  const auto      children = children_cpu_ns() - r.start_children;
  note_mem(r, probe(r).mem);
  flush_locked(r);
  for (auto* t : r.live) {
    std::lock_guard mine(t->mu);
    for (const auto& [name, agg] : t->slices) {
      auto& sum    = r.slices[name];
      sum.n       += agg.n;
      sum.wall_ns += agg.wall_ns;
      sum.cpu_ns  += agg.cpu_ns;
    }
  }
  r.live.clear();
  r.open.clear();  // a phase still open belongs to its Scope, which now finds the recording over
  r.active = false;
  g_generation.fetch_add(1, std::memory_order_relaxed);
#ifdef __linux__
  if (r.statm_fd >= 0) {
    ::close(r.statm_fd);
    r.statm_fd = -1;
  }
  for (auto& fd : r.hw_fd) {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }
#endif

  report.trace = r.cfg.path;
  if (r.cfg.fragment) {
    ::close(r.fd);
    r.fd = -1;
    // the parent's table gets one line for this process
    std::ofstream sum(std::filesystem::path(r.cfg.path).replace_extension(".sum"));
    sum << r.cfg.process << '\t' << wall << '\t' << (cpu + children) << '\t' << r.mem_peak << '\n';
    return report;
  }

  std::vector<std::pair<std::string, Child_total>> child_rows;
  if (!r.cfg.children_dir.empty()) {
    std::error_code                    ec;
    std::vector<std::filesystem::path> files;
    for (std::filesystem::directory_iterator it(r.cfg.children_dir, ec), end; !ec && it != end; it.increment(ec)) {
      files.push_back(it->path());
    }
    std::ranges::sort(files);
    for (const auto& file : files) {
      std::ifstream in(file, std::ios::binary);
      if (file.extension() == ".json") {
        std::ostringstream text;
        text << in.rdbuf();
        write_all(r.fd, text.str());  // event lines, each led by its comma
      } else if (file.extension() == ".sum") {
        for (std::string line; std::getline(in, line);) {
          std::istringstream fields(line);
          std::string        name;
          Child_total        one;
          if (std::getline(fields, name, '\t') && (fields >> one.wall_ns >> one.cpu_ns >> one.peak)) {
            auto it = std::ranges::find(child_rows, name, [](const auto& row) -> const std::string& { return row.first; });
            if (it == child_rows.end()) {
              it = child_rows.insert(child_rows.end(), {name, Child_total{}});
            }
            it->second.n       += 1;
            it->second.wall_ns += one.wall_ns;
            it->second.cpu_ns  += one.cpu_ns;
            it->second.peak     = std::max(it->second.peak, one.peak);
          }
        }
      }
    }
    std::filesystem::remove_all(r.cfg.children_dir, ec);
  }
  write_all(r.fd, "\n]\n");
  ::close(r.fd);
  r.fd = -1;

  report.table   = build_table(r, wall, cpu, children, jobs, child_rows);
  report.summary = std::filesystem::path(r.cfg.path).replace_extension(".txt").string();
  if (report.summary == report.trace) {
    report.summary += ".txt";
  }
  std::ofstream summary(report.summary);
  summary << report.table;
  summary.close();
  if (!summary) {
    report.summary.clear();
  }
  r.rows.clear();
  r.slices.clear();
  return report;
}

const char* worker_label() noexcept {
  if (!on()) {
    return nullptr;
  }
  try {
    const auto* current = me().current;
    return current != nullptr ? current : "worker";
  } catch (...) {
    return nullptr;
  }
}

void Scope::begin(std::string_view category, std::string_view name, std::string_view detail) {
  if (open_ || !on()) {
    return;
  }
  auto& t = me();
  if (!t.attached) {
    return;
  }
  category_ = intern(t, category);
  name_     = intern(t, name);
  detail_.assign(detail);
  parent_      = t.current;
  t.current    = name_;
  generation_  = t.generation;
  phase_       = nullptr;
  thread_cpu0_ = cpu_ns(CLOCK_THREAD_CPUTIME_ID);
  start_ns_    = wall_ns();
  open_        = true;
}

void Scope::begin_phase(std::string_view name) {
  if (open_ || !on()) {
    return;
  }
  auto& t = me();
  if (!t.attached) {
    return;
  }
  auto& r   = rec();
  category_ = "phase";
  name_     = intern(t, name);
  detail_.clear();
  parent_     = t.current;
  t.current   = name_;
  generation_ = t.generation;

  auto* p   = new Phase_open;
  p->parent = t.phase;
  // a phase a worker thread starts belongs under the step that started the worker
  p->depth  = p->parent != nullptr ? p->parent->depth + 1 : (t.lane == 0 ? 0 : 1);
  if (p->parent != nullptr) {
    p->parent->has_child = true;
  }
  p->process_cpu0  = cpu_ns(CLOCK_PROCESS_CPUTIME_ID);
  p->children_cpu0 = children_cpu_ns();
  {
    std::lock_guard lock(r.mu);
    const auto      now = probe(r);
    p->mem0 = p->peak = now.mem;
    p->hw0            = now.hw;
    note_mem(r, now.mem);
    r.open.push_back(p);
  }
  t.phase      = p;
  phase_       = p;
  thread_cpu0_ = cpu_ns(CLOCK_THREAD_CPUTIME_ID);
  start_ns_    = wall_ns();
  open_        = true;
  Event e;
  e.kind     = Kind::phase_begin;
  e.lane     = t.lane;
  e.category = category_;
  e.name     = name_;
  e.ts_ns    = start_ns_;
  std::lock_guard mine(t.mu);
  t.events.push_back(std::move(e));
}

void Scope::end() noexcept {
  if (!open_) {
    return;
  }
  open_   = false;
  auto* p = phase_;
  phase_  = nullptr;
  if (g_forked.load(std::memory_order_relaxed)) {
    return;  // a forked child: the recorder (and its locks) belong to the parent
  }
  auto& r = rec();
  try {
    if (!on() || generation_ != g_generation.load(std::memory_order_relaxed)) {  // the recording ended first
      if (p != nullptr) {
        {
          std::lock_guard lock(r.mu);
          std::erase(r.open, p);
        }
        delete p;
      }
      return;
    }
    const auto end_ns     = wall_ns();
    const auto thread_cpu = cpu_ns(CLOCK_THREAD_CPUTIME_ID) - thread_cpu0_;
    const auto dur        = end_ns - start_ns_;
    auto&      t          = me();
    t.current             = parent_;
    if (p == nullptr) {
      std::lock_guard mine(t.mu);
      auto&           agg  = t.slices[name_];
      agg.n               += 1;
      agg.wall_ns         += dur;
      agg.cpu_ns          += thread_cpu;
      if (dur >= r.min_slice_ns) {
        Event e;
        e.lane     = t.lane;
        e.category = category_;
        e.name     = name_;
        e.ts_ns    = start_ns_;
        e.dur_ns   = dur;
        e.cpu_ns   = thread_cpu;
        e.text     = std::move(detail_);
        t.events.push_back(std::move(e));
      }
      return;
    }
    t.phase = p->parent;
    Row row;
    row.name        = name_;
    row.depth       = p->depth;
    row.leaf        = !p->has_child;
    row.ts_ns       = start_ns_;
    row.wall_ns     = dur;
    row.cpu_ns      = cpu_ns(CLOCK_PROCESS_CPUTIME_ID) - p->process_cpu0;
    row.children_ns = children_cpu_ns() - p->children_cpu0;
    row.mem0        = p->mem0;
    {
      std::lock_guard lock(r.mu);
      const auto      now = probe(r);
      note_mem(r, now.mem);
      row.mem1 = now.mem;
      row.peak = std::max(p->peak, now.mem);
      row.busy = p->busy;
      row.hw   = now.hw - p->hw0;
      std::erase(r.open, p);
      r.rows.push_back(row);
    }
    delete p;
    Event e;
    e.kind  = Kind::phase_end;
    e.lane  = t.lane;
    e.ts_ns = end_ns;
    std::format_to(std::back_inserter(e.text),
                   "\"wall_ms\":{:.3f},\"cpu_ms\":{:.3f},\"thread_cpu_ms\":{:.3f},\"threads\":{:.2f},\"mem_mb\":{:.1f},"
                   "\"mem_peak_mb\":{:.1f},\"mem_delta_mb\":{:.1f}",
                   ms(dur),
                   ms(row.cpu_ns),
                   ms(thread_cpu),
                   dur == 0 ? 0.0 : static_cast<double>(row.cpu_ns + row.children_ns) / static_cast<double>(dur),
                   mb(row.mem1),
                   mb(row.peak),
                   (static_cast<double>(row.mem1) - static_cast<double>(row.mem0)) / (1024.0 * 1024.0));
    if (row.children_ns != 0) {
      std::format_to(std::back_inserter(e.text), ",\"child_cpu_ms\":{:.3f}", ms(row.children_ns));
    }
    if (r.hw_ok && row.hw.cycles != 0) {
      std::format_to(std::back_inserter(e.text),
                     ",\"instructions\":{},\"cycles\":{},\"ipc\":{:.3f}",
                     row.hw.instructions,
                     row.hw.cycles,
                     static_cast<double>(row.hw.instructions) / static_cast<double>(row.hw.cycles));
      if (r.hw_misses) {
        std::format_to(std::back_inserter(e.text),
                       ",\"cache_misses\":{},\"branch_misses\":{}",
                       row.hw.cache_misses,
                       row.hw.branch_misses);
      }
    }
    std::lock_guard mine(t.mu);
    t.events.push_back(std::move(e));
  } catch (...) {  // NOLINT(bugprone-empty-catch) -- a lost event must never fail the run it describes
  }
}

}  // namespace livehd::bench
