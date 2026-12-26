// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "host_mem.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#endif

#include <sys/resource.h>

namespace livehd::cost {

#if !defined(__APPLE__)
// A cgroup memory limit, if this process is confined by one. _SC_PHYS_PAGES
// reports the HOST's RAM, so inside a 4 GiB container on a 256 GiB machine the
// budget would compute to ~204 GiB and the guard would never fire before the
// cgroup OOM killer -- i.e. exactly the CI case this exists for. 0 = no limit.
static uint64_t cgroup_limit_bytes() {
  // cgroup v2 first, then v1. "max" means unlimited.
  for (const char* path : {"/sys/fs/cgroup/memory.max", "/sys/fs/cgroup/memory/memory.limit_in_bytes"}) {
    std::FILE* f = std::fopen(path, "r");
    if (f == nullptr) {
      continue;
    }
    unsigned long long v = 0;
    const int got = std::fscanf(f, "%llu", &v);
    std::fclose(f);
    // A v1 "unlimited" is a sentinel near UINT64_MAX rather than a word, so
    // treat an implausibly large reading as no limit.
    if (got == 1 && v != 0 && v < (uint64_t{1} << 62)) {
      return static_cast<uint64_t>(v);
    }
  }
  return 0;
}
#endif

uint64_t physical_ram_bytes() {
#if defined(__APPLE__)
  uint64_t bytes = 0;
  size_t len = sizeof(bytes);
  if (::sysctlbyname("hw.memsize", &bytes, &len, nullptr, 0) != 0) {
    return 0;
  }
  return bytes;
#else
  const long pages = ::sysconf(_SC_PHYS_PAGES);
  const long page_size = ::sysconf(_SC_PAGE_SIZE);
  if (pages <= 0 || page_size <= 0) {
    return 0;
  }
  const uint64_t host = static_cast<uint64_t>(pages) * static_cast<uint64_t>(page_size);
  // Whatever actually kills us first is the real "physical" memory here.
  const uint64_t cg = cgroup_limit_bytes();
  return cg != 0 && cg < host ? cg : host;
#endif
}

uint64_t process_rss_bytes() {
#if defined(__APPLE__)
  // getrusage's ru_maxrss is the PEAK, so it cannot answer "how much am I using
  // now" -- it never goes down after a network is freed. mach task_info does.
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return info.resident_size;
#else
  // statm field 2 is resident pages.
  std::FILE* f = std::fopen("/proc/self/statm", "r");
  if (f == nullptr) {
    return 0;
  }
  unsigned long total = 0, resident = 0;
  const int got = std::fscanf(f, "%lu %lu", &total, &resident);
  std::fclose(f);
  if (got != 2) {
    return 0;
  }
  const long page_size = ::sysconf(_SC_PAGE_SIZE);
  return page_size <= 0 ? 0 : static_cast<uint64_t>(resident) * static_cast<uint64_t>(page_size);
#endif
}

uint64_t process_peak_rss_bytes() {
  struct rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) != 0 || usage.ru_maxrss <= 0) {
    return 0;
  }
#if defined(__APPLE__)
  return static_cast<uint64_t>(usage.ru_maxrss);  // bytes on Darwin
#else
  // Linux's rusage high-water counter can lag the current RSS (observable
  // immediately after faults). /proc reports max(high-water, current RSS),
  // so prefer its VmHWM while retaining rusage when procfs is unavailable.
  uint64_t peak = static_cast<uint64_t>(usage.ru_maxrss) * 1024;  // KiB on Linux
  if (auto* status = std::fopen("/proc/self/status", "r")) {
    char line[256];
    while (std::fgets(line, sizeof(line), status) != nullptr) {
      unsigned long kb = 0;
      if (std::sscanf(line, "VmHWM: %lu kB", &kb) == 1) {
        peak = std::max(peak, static_cast<uint64_t>(kb) * 1024);
        break;
      }
    }
    std::fclose(status);
  }
  return peak;
#endif
}

uint64_t process_footprint_bytes() {
#if defined(__APPLE__)
  // phys_footprint is what jetsam kills on, and it counts compressed/paged pages
  // that resident_size drops -- so it does not undercount under pressure.
  task_vm_info_data_t info{};
  mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
  if (::task_info(::mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return info.phys_footprint;
#else
  // No separate footprint on Linux; the OOM killer scores on RSS.
  return process_rss_bytes();
#endif
}

#if defined(__APPLE__)
// Current virtual_size (total mapped VA, mostly PROT_NONE reservation on arm64).
// This is the FLOOR that RLIMIT_AS cannot be set below on Darwin.
static uint64_t process_virtual_size() {
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (::task_info(::mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return info.virtual_size;
}
#endif

uint64_t process_virtual_bytes() {
#if defined(__APPLE__)
  return process_virtual_size();
#else
  // statm field 1 is the total program size in pages. open/read only: this runs
  // inside the fatal-signal handler too, where stdio may not be used.
  const int fd = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return 0;
  }
  char buf[64];
  const ssize_t n = ::read(fd, buf, sizeof(buf));
  ::close(fd);
  uint64_t pages = 0;
  bool any = false;
  for (ssize_t i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; ++i) {
    pages = pages * 10 + static_cast<uint64_t>(buf[i] - '0');
    any = true;
  }
  const long page_size = ::sysconf(_SC_PAGE_SIZE);
  return !any || page_size <= 0 ? 0 : pages * static_cast<uint64_t>(page_size);
#endif
}

uint64_t address_space_limit_bytes() {
  struct rlimit rl{};
  if (::getrlimit(RLIMIT_AS, &rl) != 0 || rl.rlim_cur == RLIM_INFINITY) {
    return 0;
  }
  return static_cast<uint64_t>(rl.rlim_cur);
}

uint64_t arm_address_space_limit(uint64_t budget, bool replace) {
  if (budget == 0) {
    return 0;  // nothing to enforce
  }

#if defined(__APPLE__)
  // RLIMIT_AS's floor on Darwin is the current virtual_size, so an absolute small
  // limit EINVALs. Read virtual_size NOW -- never hardcode the ~415 GiB arm64
  // baseline. Real allocator growth is not exactly 1:1 with physical footprint:
  // xzone reservations and holes made Backend exhaust (virtual_size + budget)
  // while its physical footprint was still 15-20% below budget. Give VA 25%
  // accounting headroom; the sampled physical-footprint gate remains pinned to
  // `budget`. With the default 80%-of-RAM budget, even 1:1 committed growth is
  // still bounded to approximately installed RAM rather than unbounded swap.
  const uint64_t vsz = process_virtual_size();
  if (vsz == 0) {
    return 0;
  }
  const uint64_t allocator_slack = budget / 4;
  if (allocator_slack > UINT64_MAX - budget) {
    return 0;
  }
  const uint64_t va_budget = budget + allocator_slack;
  // Guard the addition against overflow (vsz is already ~415 GiB).
  if (va_budget > UINT64_MAX - vsz) {
    return 0;
  }
  const uint64_t limit = vsz + va_budget;
#else
  const uint64_t limit = budget;  // Linux: absolute VA cap, baseline VA is a few MB
#endif

  struct rlimit rl{};
  if (::getrlimit(RLIMIT_AS, &rl) != 0) {
    return 0;
  }
  // Do not raise a lower hard limit we cannot exceed, and do not fight an already
  // tighter cap (a container / a caller's ulimit).
  if (rl.rlim_max != RLIM_INFINITY && limit > static_cast<uint64_t>(rl.rlim_max)) {
    return 0;
  }
  if (!replace && rl.rlim_cur != RLIM_INFINITY && static_cast<uint64_t>(rl.rlim_cur) <= limit) {
    return 0;  // an existing cap is already at least as strict
  }
  rl.rlim_cur = static_cast<rlim_t>(limit);
  if (::setrlimit(RLIMIT_AS, &rl) != 0) {
    return 0;
  }
  return limit;
}

namespace {
std::atomic<uint64_t> ram_max_bytes{0};
}  // namespace

void set_ram_max_bytes(uint64_t bytes) { ram_max_bytes.store(bytes, std::memory_order_relaxed); }

std::optional<uint64_t> gib_to_bytes(std::string_view text) {
  const std::string copy(text);
  char* end = nullptr;
  const double gib = std::strtod(copy.c_str(), &end);
  if (copy.empty() || end != copy.c_str() + copy.size() || !std::isfinite(gib) || gib < 0 || gib >= 0x1p34) {
    return std::nullopt;
  }
  return gib > 0 ? std::max<uint64_t>(1, static_cast<uint64_t>(gib * 0x1p30)) : 0;
}

uint64_t host_budget_bytes() {
  const uint64_t requested = ram_max_bytes.load(std::memory_order_relaxed);
  if (requested == 0) {
    return default_ram_max_bytes();
  }
  const uint64_t phys = physical_ram_bytes();
  return phys == 0 ? requested : std::min(requested, phys);
}

// configured_budget_bytes, install_memory_backstop and arm_child_share live in
// host_budget.cpp: they see the host-wide allowance.

uint64_t default_ram_max_bytes() {
  const uint64_t phys = physical_ram_bytes();
  // 80% of RAM, capped at a FIXED per-process ceiling so a run on a large host
  // admits the same work as anywhere else; 0 when unknown (unenforceable).
  return std::min(phys / 5 * 4, kDefaultProcessCeilingBytes);
}

uint64_t parallel_ram_bytes(uint64_t requested, uint64_t physical) {
  return std::min(physical / 2, requested != 0 ? requested / 4 * 3 : kDefaultParallelBytes);
}

uint64_t parallel_ram_bytes() { return parallel_ram_bytes(ram_max_bytes.load(std::memory_order_relaxed), physical_ram_bytes()); }

uint64_t parallel_ram_room(uint64_t target, uint64_t footprint, uint64_t address_limit, uint64_t mapped) {
  const auto left = [](uint64_t limit, uint64_t used) { return limit == 0 ? UINT64_MAX : limit > used ? limit - used : 0; };
  return std::min(left(target, footprint), left(address_limit, mapped) / 4 * 3);
}

uint64_t parallel_ram_room() {
  return parallel_ram_room(parallel_ram_bytes(), process_footprint_bytes(), address_space_limit_bytes(), process_virtual_bytes());
}

}  // namespace livehd::cost
