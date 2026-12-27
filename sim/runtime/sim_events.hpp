// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>

#include "debug_env.hpp"

namespace livehd::sim {

inline const char* event_path() {
  const char* path = debug::env<"LHD_SIM_EVENTS">();
  return path && path[0] == '/' ? path : nullptr;
}

// Developer diagnostics only. A single append keeps records from replay threads
// and forked checkpoint writers separate. The harness owns the existing file.
inline void sim_event(const char* kind, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) {
  const char* path = event_path();
  if (!path) {
    return;
  }
  const int saved = errno;
  char line[160];
  const int n = std::snprintf(line, sizeof(line), "%s %ld %llu %llu %llu\n", kind, static_cast<long>(::getpid()), static_cast<unsigned long long>(a),
                              static_cast<unsigned long long>(b), static_cast<unsigned long long>(c));
  if (n > 0 && static_cast<size_t>(n) < sizeof(line)) {
    const int fd = ::open(path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
      struct stat info{};
      if (::fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
        ssize_t written;
        do {
          written = ::write(fd, line, static_cast<size_t>(n));
        } while (written < 0 && errno == EINTR);
      }
      ::close(fd);
    }
  }
  errno = saved;
}

}  // namespace livehd::sim
