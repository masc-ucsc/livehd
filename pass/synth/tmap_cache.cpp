// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "tmap_cache.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "file_utils.hpp"
#include "hash_util.hpp"
#include "worker_pool.hpp"

namespace livehd::synth {
namespace fs = std::filesystem;
namespace {
bool generation_name(std::string_view name) {
  return name.starts_with("entry-") && name.size() == 12
         && name.substr(6).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string_view::npos;
}

std::string small_file(const fs::path& path, uint64_t cap) {
  if (!fs::is_regular_file(fs::symlink_status(path))) {
    throw std::runtime_error("invalid mapping cache metadata");
  }
  const auto size = fs::file_size(path);
  if (size > cap) {
    throw std::runtime_error("oversized mapping cache metadata");
  }
  std::ifstream in(path, std::ios::binary);
  std::string value(size, '\0');
  in.read(value.data(), static_cast<std::streamsize>(value.size()));
  if (!in || in.peek() != std::char_traits<char>::eof()) {
    throw std::runtime_error("incomplete mapping cache metadata");
  }
  return value;
}
}  // namespace

// HHDS reads bodies lazily. Pin the directory until the last lookup, even when several
// other runs publish in the meantime. A collector must never wait for a reader.
struct Tmap_cache::Generation_lock {
  int fd;
  explicit Generation_lock(const fs::path& path, int mode) : fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {
    if (fd >= 0 && ::flock(fd, mode | LOCK_NB) != 0) {
      ::close(fd);
      fd = -1;
    }
  }
  Generation_lock(const Generation_lock&) = delete;
  Generation_lock& operator=(const Generation_lock&) = delete;
  ~Generation_lock() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
};

bool Tmap_cache::admit() {
  if (resource_refused || (admission && !admission("mapping-cache"))) {
    resource_refused = true;
    return false;
  }
  return true;
}
fs::path Tmap_cache::make_generation() {
  if (!admit()) {
    throw std::runtime_error("mapping cache process admission");
  }
  fs::create_directories(root);
  auto pattern = (root / "entry-XXXXXX").string();
  if (!mkdtemp(pattern.data())) {
    throw std::runtime_error("cannot create mapping cache generation");
  }
  return pattern;
}
std::string Tmap_cache::inventory(const fs::path& directory) {
  struct File {
    fs::path name;
    uint64_t size = 0, hash = 0;
  };
  std::vector<File> files;
  uint64_t total = 0, entries = 0;
  for (const auto name : {"mapped", "mapped_pre"}) {
    const auto path = directory / name;
    if (fs::is_symlink(fs::symlink_status(path)) || !fs::is_directory(path)) {
      throw std::runtime_error("missing mapping cache library");
    }
    for (const auto& entry : fs::recursive_directory_iterator(path)) {
      if (!admit() || ++entries > 100000 || fs::is_symlink(entry.symlink_status())) {
        throw std::runtime_error("mapping cache inventory admission");
      }
      if (entry.is_directory()) {
        continue;
      }
      if (!entry.is_regular_file()) {
        throw std::runtime_error("invalid mapping cache file");
      }
      const auto size = entry.file_size();
      if (size > byte_limit - total) {
        throw std::runtime_error("mapping cache byte admission");
      }
      total += size;
      files.push_back({entry.path().lexically_relative(directory), size});
    }
  }
  std::ranges::sort(files, {}, &File::name);
  // Thousands of small files: opening and reading them is most of the time, and that overlaps well.
  constexpr size_t kFilesPerThread = 64;
  std::mutex admission_mutex;
  parallel_for_each(files.size(), std::min<size_t>(threads, files.size() / kFilesPerThread + 1), [&] {
    return [&, bytes = std::vector<char>(65536)](size_t i) mutable {
      auto& file = files[i];
      std::ifstream in(directory / file.name, std::ios::binary);
      file.hash = hash_util::kFnv1a64_offset;
      uint64_t read = 0;
      while (in && read < file.size) {
        if (const std::lock_guard guard(admission_mutex); !admit()) {
          throw std::runtime_error("mapping cache process admission");
        }
        in.read(bytes.data(), static_cast<std::streamsize>(std::min<uint64_t>(bytes.size(), file.size - read)));
        const auto count = static_cast<size_t>(in.gcount());
        file.hash = hash_util::fnv1a64(std::string_view(bytes.data(), count), file.hash);
        read += count;
      }
      if (!in || read != file.size || in.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("incomplete mapping cache body");
      }
    };
  });
  uint64_t hash = hash_util::fnv1a64("tmap-cache-v2");
  for (const auto& file : files) {
    hash = hash_util::fnv1a64(file.name.generic_string(), hash);
    hash = hash_util::fnv1a64_u64(file.size, hash);
    hash = hash_util::fnv1a64_u64(file.hash, hash);
  }
  // Also bound the JSON parser's allocation separately from graph storage.
  const auto manifest = directory / "mapped" / "abc_cache.json";
  if (!fs::is_regular_file(manifest) || fs::file_size(manifest) > (64ULL << 20)) {
    throw std::runtime_error("mapping cache manifest admission");
  }
  return "tmap-cache-v2 " + std::to_string(files.size()) + " " + std::to_string(total) + " " + std::to_string(hash) + "\n";
}

Tmap_cache::Tmap_cache(std::string directory, uint64_t salt, uint64_t max_bytes, std::function<bool(std::string_view)> callback, unsigned readers)
    : root(std::move(directory)), byte_limit(max_bytes), admission(std::move(callback)), threads(std::max(1U, readers)) {
  if (root.empty() || !admit()) {
    return;
  }
  try {
    if (fs::exists(root / "current")) {
      const auto name = small_file(root / "current", 64);
      if (!generation_name(name)) {
        throw std::runtime_error("invalid mapping cache generation");
      }
      const auto generation = root / name;
      auto pin = std::make_unique<Generation_lock>(generation, LOCK_SH);
      if (pin->fd < 0 || small_file(generation / "integrity", 128) != inventory(generation)) {
        throw std::runtime_error("mapping cache integrity mismatch");
      }
      if (!admit()) {
        return;
      }
      cache = std::make_unique<Region_cache>((generation / "mapped").string(), salt, true);
      reading = std::move(pin);
      return;
    }
  } catch (const std::exception&) {
    invalid_snapshot = !resource_refused;
  }
  try {
    pending = make_generation();
    reading = std::make_unique<Generation_lock>(pending, LOCK_SH);
    if (reading->fd < 0) {
      return;
    }
    cache = std::make_unique<Region_cache>((pending / "mapped").string(), salt, true);
  } catch (const std::exception&) {
    // Ordinary cache I/O failure leaves technology mapping available.
  }
}

// Under the publication lock, a generation without an integrity record can still be under construction.
void Tmap_cache::drop_generations(const std::array<std::string, 2>& keep) const {
  std::error_code ec;
  std::vector<fs::path> old;
  for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
    const auto name = it->path().filename().string();
    if (generation_name(name) && !std::ranges::contains(keep, name) && !it->is_symlink(ec) && fs::is_regular_file(it->path() / "integrity", ec)) {
      old.push_back(it->path());
    }
  }
  for (const auto& path : old) {
    if (const Generation_lock unused(path, LOCK_EX); unused.fd >= 0) {
      fs::remove_all(path, ec);
    }
  }
}

Tmap_cache::~Tmap_cache() {
  if (!pending.empty()) {
    std::error_code ec;
    fs::remove_all(pending, ec);
  }
}
bool Tmap_cache::save() {
  if (!cache || !admit()) {
    return false;
  }
  try {
    if (pending.empty()) {
      pending = make_generation();
    }
    if (!cache->stage_snapshot((pending / "mapped").string())) {
      return true;  // all hits: no new snapshot or pointer publication
    }
    const auto checksum = inventory(pending);
    if (!admit()) {
      return false;
    }
    // Serialize publication and collection, so no writer can collect a peer's
    // completed snapshot just before or just after its pointer becomes current.
    file_utils::File_lock publication;
    std::string why;
    if (!publication.open((root / ".publish.lock").string(), why) || !publication.exclusive()) {
      return false;
    }
    file_utils::write_staged_file(pending / "integrity", [&](auto& out) { out << checksum; });
    file_utils::write_staged_file(pending / "pointer", [&](auto& out) { out << pending.filename().string(); });
    std::string replaced;
    try {
      if (fs::exists(root / "current")) {
        replaced = small_file(root / "current", 64);
      }
    } catch (const std::runtime_error&) {
      // A damaged pointer is a cold miss. A successful mapping can repair it.
    }
    const auto published = pending.filename().string();
    fs::rename(pending / "pointer", root / "current");
    pending.clear();
    drop_generations({published, replaced});
    return true;
  } catch (const std::exception&) {
    return false;
  }
}
}  // namespace livehd::synth
