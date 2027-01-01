// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// Process-wide results of whole-library Liberty scans. One synthesis run asks
// the same question of the same library from several passes (mapping, sizing,
// coloring, BSYN), and each scan reads every cell of a file that can be tens
// of megabytes. Each scanning function keeps its own few results, keyed by
// what it reads: the text (length and hash), or the files (path, size and
// modification time). A key that cannot be formed computes without caching.
// A thread that asks for a scan that another one is running waits for it, so
// a command can start its scans ahead of the steps that need them.
namespace livehd::liberty {

namespace memo_detail {
constexpr size_t kEntries = 4;  // libraries alive in one process: corners, a test's variants

template <class T>
struct Entry {
  std::string key;
  std::shared_future<std::shared_ptr<const T>> value;
};

template <class T, class Compute>
T remember(std::mutex& mutex, std::vector<Entry<T>>& entries, const std::string& key, Compute&& compute) {
  std::promise<std::shared_ptr<const T>> promise;
  std::shared_future<std::shared_ptr<const T>> known;
  {
    const std::lock_guard lock(mutex);
    if (const auto at = std::ranges::find(entries, key, &Entry<T>::key); at != entries.end()) {
      known = at->value;
    } else {
      if (entries.size() >= kEntries) {
        entries.erase(entries.begin());
      }
      entries.push_back({key, promise.get_future().share()});
    }
  }
  if (known.valid()) {
    return *known.get();
  }
  // Scans run outside the lock.
  try {
    auto value = std::make_shared<const T>(compute());
    promise.set_value(value);
    return *value;
  } catch (...) {
    // A thread that waits gets the same error, and a later call scans again.
    promise.set_exception(std::current_exception());
    const std::lock_guard lock(mutex);
    std::erase_if(entries, [&](const auto& entry) { return entry.key == key; });
    throw;
  }
}

inline std::string file_key(const std::string& file) {
  namespace fs = std::filesystem;
  std::string key;
  std::error_code ec;
  const auto path = fs::canonical(file, ec);
  const auto size = ec ? 0 : fs::file_size(path, ec);
  const auto modified = ec ? fs::file_time_type{} : fs::last_write_time(path, ec);
  if (ec) {
    return {};
  }
  key += path.string();
  key += '\0';
  key += std::to_string(size);
  key += ':';
  // libc++ uses a 128-bit file clock. Keep the native ticks for this in-process key.
  const auto ticks = modified.time_since_epoch().count();
  key.append(reinterpret_cast<const char*>(&ticks), sizeof(ticks));
  key += '\0';
  return key;
}
}  // namespace memo_detail

// `tag` names the parameters that select the result besides the text. Line ends after the last group mean nothing: a caller
// that joins files adds them.
template <class T, class Compute>
T memo_text(std::string_view tag, std::string_view text, Compute&& compute) {
  static std::mutex mutex;
  static std::vector<memo_detail::Entry<T>> entries;
  text = text.substr(0, text.find_last_not_of('\n') + 1);
  auto key = std::string(tag);
  key += '\0';
  key += std::to_string(text.size());
  key += ':';
  key += std::to_string(std::hash<std::string_view>{}(text));
  return memo_detail::remember(mutex, entries, key, std::forward<Compute>(compute));
}

// `files` is a whitespace-separated list of Liberty paths.
template <class T, class Compute>
T memo_files(std::string_view tag, const std::string& files, Compute&& compute) {
  static std::mutex mutex;
  static std::vector<memo_detail::Entry<T>> entries;
  auto key = std::string(tag);
  key += '\0';
  for (size_t at = 0; at < files.size();) {
    const auto from = files.find_first_not_of(" \t\r\n\f\v", at);
    if (from == std::string::npos) {
      break;
    }
    const auto to = files.find_first_of(" \t\r\n\f\v", from);
    at = to == std::string::npos ? files.size() : to;
    const auto part = memo_detail::file_key(files.substr(from, at - from));
    if (part.empty()) {
      return compute();
    }
    key += part;
  }
  return memo_detail::remember(mutex, entries, key, std::forward<Compute>(compute));
}

}  // namespace livehd::liberty
