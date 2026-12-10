// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "abc_scl.hpp"

#include <unistd.h>

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <mutex>

#include "abc_flow.hpp"
#include "abc_salt.hpp"
#include "diag.hpp"
#include "fnv1a.hpp"
#include "liberty_abc_view.hpp"

// clang-format off
// ABC headers must stay in dependency order. Do not sort.
extern "C" {
#include "base/abc/abc.h"
#include "base/main/main.h"
#include "base/main/mainInt.h"  // Abc_Frame_t::pLibScl, Err
#include "map/mio/mio.h"
#include "map/scl/sclLib.h"
// The two halves of Abc_SclReadLiberty (map/scl/sclLiberty.c), which no ABC header declares: the Liberty text as
// a tree of items, and the SCL image of that tree.
struct Scl_Tree_t_;
struct Scl_Tree_t_* Scl_LibertyParse(char* pFileName, int fVerbose);
Vec_Str_t*          Scl_LibertyReadSclStr(struct Scl_Tree_t_* p, int fVerbose, int fVeryVerbose, SC_DontUse dont_use,
                                          int fSkipMultiOuts);
void                Scl_LibertyStop(struct Scl_Tree_t_* p, int fVerbose);
// map/scl/scl.c, likewise: the frame's SCL library replaced.
void                Abc_SclLoad(SC_Lib* pLib, SC_Lib** ppScl);
}
// clang-format on

namespace livehd::abc {

namespace {
namespace fs = std::filesystem;

constexpr std::string_view kMagic = "lhd-scl1";  // 8 bytes, then the image size, its FNV-1a, the image

std::mutex g_mutex;
std::map<std::string, Scl_image> g_held;  // by identity()

// Which library, and which code read it: the file (its path, size and time of last write), the view pass/liberty
// writes of it, ABC and pass/abc (the mapper salt), and the image format.
std::string identity(const std::string& library) {
  std::error_code ec;
  const auto path = fs::weakly_canonical(library, ec);
  const auto size = fs::file_size(library, ec);
  const auto size2 = ec ? uintmax_t{0} : size;
  const auto time = fs::last_write_time(library, ec);
  const auto time2 = ec ? int64_t{0} : static_cast<int64_t>(time.time_since_epoch().count());
  return std::format("{}|{}|{}|{:016x}|{}|{}", path.empty() ? library : path.string(), size2, time2, kAbcSrcSalt, livehd::liberty::kAbcViewVersion,
                     ABC_SCL_CUR_VERSION);
}

fs::path cache_file(const std::string& cache_dir, const std::string& id) {
  return fs::path(cache_dir) / std::format("{:016x}.scl", livehd::hash_util::fnv1a64(id));
}

Scl_image read_cache(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  char magic[8];
  uint64_t size = 0, sum = 0;
  if (!in.read(magic, sizeof magic) || std::string_view(magic, sizeof magic) != kMagic || !in.read(reinterpret_cast<char*>(&size), sizeof size)
      || !in.read(reinterpret_cast<char*>(&sum), sizeof sum) || size == 0 || size > INT_MAX) {
    return nullptr;
  }
  auto image = std::make_shared<std::string>(size, '\0');
  if (!in.read(image->data(), static_cast<std::streamsize>(size)) || in.peek() != std::ifstream::traits_type::eof()
      || livehd::hash_util::fnv1a64(*image) != sum) {
    return nullptr;  // cut short or damaged: read the library again
  }
  return image;
}

// Best effort: a run that cannot keep the image still maps.
void write_cache(const fs::path& file, const std::string& image) {
  std::error_code ec;
  fs::create_directories(file.parent_path(), ec);
  // Another lhd process may write the same image: publish it with a rename.
  const auto partial = fs::path(file.string() + std::format(".{}.tmp", ::getpid()));
  {
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    const uint64_t size = image.size(), sum = livehd::hash_util::fnv1a64(image);
    out.write(kMagic.data(), static_cast<std::streamsize>(kMagic.size()));
    out.write(reinterpret_cast<const char*>(&size), sizeof size);
    out.write(reinterpret_cast<const char*>(&sum), sizeof sum);
    out.write(image.data(), static_cast<std::streamsize>(image.size()));
    out.close();
    if (!out) {
      fs::remove(partial, ec);
      return;
    }
  }
  fs::rename(partial, file, ec);
  if (ec) {
    fs::remove(partial, ec);
  }
}

// The view of `library` in a file of its own, read by ABC's reader, then removed.
Scl_image build(const std::string& library, const std::string& cache_dir, const std::string& id, std::string& why) {
  std::error_code ec;
  if (!cache_dir.empty()) {
    fs::create_directories(cache_dir, ec);
  }
  const auto dir = cache_dir.empty() || ec ? fs::temp_directory_path(ec) : fs::path(cache_dir);
  const auto view = dir / std::format("abc_view_{}_{:016x}.lib", ::getpid(), livehd::hash_util::fnv1a64(id));
  struct Remove {
    const fs::path& path;
    ~Remove() {
      std::error_code gone;
      fs::remove(path, gone);
    }
  } remove{view};
  std::FILE* out = std::fopen(view.c_str(), "wb");
  if (out == nullptr) {
    why = std::format("cannot write {}", view.string());
    return nullptr;
  }
  const bool viewed = livehd::liberty::write_abc_view(library, out, &why);
  if (std::fclose(out) != 0 && viewed) {
    why = std::format("cannot write {}", view.string());
    return nullptr;
  }
  if (!viewed) {
    return nullptr;
  }
  return scl_image_of_file(view.string(), why);
}
}  // namespace

Scl_image scl_image_of_file(const std::string& path, std::string& why) {
  std::string name = path;  // ABC rewrites the name in place
  auto* tree = Scl_LibertyParse(name.data(), 0);
  if (tree == nullptr) {
    why = "the file is empty or cannot be opened";
    return nullptr;
  }
  // `read_lib -s`: no dont_use list of its own, cells with several outputs skipped.
  auto* str = Scl_LibertyReadSclStr(tree, 0, 0, SC_DontUse{}, 1);
  Scl_LibertyStop(tree, 0);
  if (str == nullptr) {
    why = "ABC's Liberty reader rejected its timing tables";
    return nullptr;
  }
  auto image = std::make_shared<std::string>(Vec_StrArray(str), static_cast<size_t>(Vec_StrSize(str)));
  Vec_StrFree(str);
  return image;
}

Scl_image scl_image(const std::string& library, const std::string& cache_dir, std::string& why) {
  const auto id = identity(library);
  // One reader at a time: a lane that asks while another reads the library waits for that image.
  const std::scoped_lock lock(g_mutex);
  if (const auto it = g_held.find(id); it != g_held.end()) {
    return it->second;
  }
  Scl_image image;
  if (!cache_dir.empty()) {
    image = read_cache(cache_file(cache_dir, id));
  }
  if (image == nullptr) {
    image = build(library, cache_dir, id, why);
    if (image == nullptr) {
      return nullptr;
    }
    if (!cache_dir.empty()) {
      write_cache(cache_file(cache_dir, id), *image);
    }
  }
  g_held.emplace(id, image);
  return image;
}

uint64_t scl_image_bytes(const std::string& library) {
  const auto id = identity(library);
  const std::scoped_lock lock(g_mutex);
  const auto it = g_held.find(id);
  return it == g_held.end() ? 0 : it->second->size();
}

bool load_scl(void* frame_ptr, const std::string& image, const std::string& library, std::string& why, bool timed_cells) {
  auto* frame = static_cast<Abc_Frame_t*>(frame_ptr);
  if (image.empty() || image.size() > INT_MAX) {
    why = "the library image is empty or over 2 GB";
    return false;
  }
  // Abc_SclReadLiberty after its reader: the library of the image, named after the Liberty, in ps and fF.
  Vec_Str_t view;
  view.nCap = view.nSize = static_cast<int>(image.size());
  view.pArray = const_cast<char*>(image.data());  // read, never written
  auto* lib = Abc_SclReadFromStr(&view);
  if (lib == nullptr) {
    why = "ABC rejected the library image";
    return false;
  }
  lib->pFileName = Abc_UtilStrsav(const_cast<char*>(library.c_str()));
  Abc_SclLibNormalize(lib);
  // Scl_CommandReadLib after Abc_SclReadLiberty. Too few cell classes is not its failure either: it says so and
  // loads nothing, and the caller finds the library without the buffer and the inverter a mapper needs.
  if (Abc_SclLibClassNum(lib) < 3) {
    std::fprintf(frame->Err, "Library with only %d cell classes cannot be used.\n", Abc_SclLibClassNum(lib));
    Abc_SclLibFree(lib);
    return true;
  }
  Abc_SclLoad(lib, reinterpret_cast<SC_Lib**>(&frame->pLibScl));
  // ABC's gain-based GENLIB derivation can assert on scalar arcs with no positive delay estimate.
  const bool use_timed = timed_cells && lib_has_nldm_timing(lib);
  if (timed_cells && !use_timed) {
    diag::outcome("pass.abc", "timed-cells-fallback", "progress")
        .msg("using unit-delay mapping for '{}', which has no 2-D slew/load NLDM tables", library)
        .emit();
  }
  // Timed mapping uses the library's average slew and a load of kTimedGain percent of the pin capacitance.
  constexpr float kTimedGain = 100;
  Abc_SclInstallGenlib(frame->pLibScl, 0, use_timed ? kTimedGain : 0, use_timed ? 1 : 0, 0);
  Mio_LibraryTransferCellIds();
  return true;
}

void scl_forget() {
  const std::scoped_lock lock(g_mutex);
  g_held.clear();
}

}  // namespace livehd::abc
