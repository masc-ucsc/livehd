// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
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
namespace livehd::liberty {

namespace memo_detail {
constexpr size_t kEntries = 4;  // libraries alive in one process: corners, a test's variants

template <class T>
struct Entry {
  std::string key;
  std::shared_ptr<const T> value;
};

template <class T, class Compute>
T remember(std::mutex& mutex, std::vector<Entry<T>>& entries, std::string key, Compute&& compute) {
  {
    const std::lock_guard lock(mutex);
    for (const auto& e : entries) {
      if (e.key == key) {
        return *e.value;
      }
    }
  }
  // Scans run outside the lock. Two threads may both compute one key: the results are equal.
  auto value = std::make_shared<const T>(compute());
  const std::lock_guard lock(mutex);
  if (entries.size() >= kEntries) {
    entries.erase(entries.begin());
  }
  entries.push_back({std::move(key), value});
  return *value;
}
}  // namespace memo_detail

// `tag` names the parameters that select the result besides the text.
template <class T, class Compute>
T memo_text(std::string_view tag, std::string_view text, Compute&& compute) {
  static std::mutex mutex;
  static std::vector<memo_detail::Entry<T>> entries;
  auto key = std::string(tag);
  key += '\0';
  key += std::to_string(text.size());
  key += ':';
  key += std::to_string(std::hash<std::string_view>{}(text));
  return memo_detail::remember(mutex, entries, std::move(key), std::forward<Compute>(compute));
}

// `files` is a whitespace-separated list of Liberty paths.
template <class T, class Compute>
T memo_files(std::string_view tag, const std::string& files, Compute&& compute) {
  static std::mutex mutex;
  static std::vector<memo_detail::Entry<T>> entries;
  namespace fs = std::filesystem;
  auto key = std::string(tag);
  key += '\0';
  for (size_t at = 0; at < files.size();) {
    const auto from = files.find_first_not_of(" \t\r\n\f\v", at);
    if (from == std::string::npos) {
      break;
    }
    const auto to = files.find_first_of(" \t\r\n\f\v", from);
    at = to == std::string::npos ? files.size() : to;
    std::error_code ec;
    const auto path = fs::canonical(files.substr(from, at - from), ec);
    const auto size = ec ? 0 : fs::file_size(path, ec);
    const auto modified = ec ? fs::file_time_type{} : fs::last_write_time(path, ec);
    if (ec) {
      return compute();
    }
    key += path.string();
    key += '\0';
    key += std::to_string(size);
    key += ':';
    // libc++ uses a 128-bit file clock. Keep the native ticks for this in-process key.
    const auto ticks = modified.time_since_epoch().count();
    key.append(reinterpret_cast<const char*>(&ticks), sizeof(ticks));
    key += '\0';
  }
  return memo_detail::remember(mutex, entries, std::move(key), std::forward<Compute>(compute));
}

}  // namespace livehd::liberty
