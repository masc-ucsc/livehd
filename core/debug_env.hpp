// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace livehd::debug {

// A literal template argument gives every name one process-wide snapshot,
// shared across translation units and call sites. Copy the value: setenv and
// unsetenv may invalidate the pointer returned by getenv. Unset and empty are
// distinct, since most diagnostic switches test presence rather than truth.
template <size_t N>
struct Env_name {
  char text[N];
  constexpr Env_name(const char (&name)[N]) {
    for (size_t i = 0; i < N; ++i) {
      text[i] = name[i];
    }
  }
};

template <Env_name Name>
[[nodiscard]] const char* env() {
  static_assert(sizeof(Name.text) > 4 && Name.text[0] == 'L' && Name.text[1] == 'H' && Name.text[2] == 'D' && Name.text[3] == '_',
                "LiveHD debug environment controls must use the LHD_ prefix");
  // A forked proof worker can inherit libc++'s static initialization lock
  // from another thread. Publish a complete snapshot without a guard or
  // an in-progress state that would require that thread to finish.
  static_assert(std::atomic<const char*>::is_always_lock_free);
  static constinit std::atomic<const char*> snapshot{nullptr};
  static constexpr char absent = '\0';
  const char* value = snapshot.load(std::memory_order_acquire);
  if (!value) {
    char* copy = nullptr;
    if (const char* text = std::getenv(Name.text)) {
      const size_t bytes = std::strlen(text) + 1;
      copy = new char[bytes];
      std::memcpy(copy, text, bytes);
    }
    // The winner owns the copy for the process lifetime, including shutdown.
    const char* candidate = copy ? copy : &absent;
    if (snapshot.compare_exchange_strong(value, candidate, std::memory_order_acq_rel, std::memory_order_acquire)) {
      value = candidate;
    } else {
      delete[] copy;
    }
  }
  return value == &absent ? nullptr : value;
}

}  // namespace livehd::debug
