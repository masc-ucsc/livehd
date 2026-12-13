// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// ELF-loading DPI helpers used by ariane_tb.cpp and rvfi_tracer.sv.
//
// CVA6 takes these from its Spike fork (verif/core-v-verif/vendor/riscv/
// riscv-isa-sim/fesvr/fesvr_dpi.cc), which is compiled into that fork's
// libfesvr.  The libfesvr.a used here comes from upstream Spike (chipyard
// toolchain), which has no fesvr_dpi.cc and a different load_elf() signature.
// This file re-implements the same five entry points on top of upstream
// fesvr's load_elf().  Semantics follow the fork:
//   - every memif write done by load_elf() (file bytes and .bss padding) is
//     recorded as one "section" (address -> length, ordered by address);
//   - read_section_void(addr, buf, size) fills buf with `size` bytes of the
//     loaded image starting at addr (zero where nothing was loaded);
//   - read_symbol() looks up the ELF symbol table.
// Unlike the fork it keeps a plain byte image per write instead of a
// byte-granular std::map (htif_hexwriter_t), so preloading 16 MB is cheap.

#include <fesvr/elfloader.h>
#include <fesvr/memif.h>
#include <svdpi.h>

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

std::string loaded_binary;
std::map<uint64_t, uint64_t> sections;               // address -> length
std::map<uint64_t, std::vector<uint8_t>> mems;       // address -> bytes
std::map<std::string, uint64_t> symbols;
size_t section_index = 0;

class null_chunked_memif_t : public chunked_memif_t {
 public:
  void read_chunk(addr_t, size_t len, void* dst) override { memset(dst, 0, len); }
  void write_chunk(addr_t, size_t, const void*) override {}
  void clear_chunk(addr_t, size_t) override {}
  size_t chunk_align() override { return 1; }
  size_t chunk_max_size() override { return SIZE_MAX; }
};

class capture_memif_t : public memif_t {
 public:
  explicit capture_memif_t(chunked_memif_t* c) : memif_t(c) {}
  void write(addr_t taddr, size_t len, const void* src) override {
    const uint8_t* p = static_cast<const uint8_t*>(src);
    sections[taddr] = len;
    // like the fork: the first write to an address wins
    mems.insert(std::make_pair(taddr, std::vector<uint8_t>(p, p + len)));
  }
  void read(addr_t addr, size_t len, void* bytes) override {
    uint8_t* dst = static_cast<uint8_t*>(bytes);
    memset(dst, 0, len);
    const uint64_t lo = addr, hi = addr + len;
    for (const auto& m : mems) {
      const uint64_t s = m.first, e = m.first + m.second.size();
      if (e <= lo || s >= hi) continue;
      const uint64_t a = s > lo ? s : lo;
      const uint64_t b = e < hi ? e : hi;
      memcpy(dst + (a - lo), m.second.data() + (a - s), b - a);
    }
  }
};

null_chunked_memif_t null_cmemif;
capture_memif_t capture_memif(&null_cmemif);

}  // namespace

extern "C" void read_elf(const char* filename) {
  if (!loaded_binary.empty() && loaded_binary == filename) return;  // idempotent
  loaded_binary = filename;
  sections.clear();
  mems.clear();
  section_index = 0;
  reg_t entry = 0;
  symbols = load_elf(filename, &capture_memif, &entry, /*load_offset=*/0);
}

extern "C" char get_section(long long* address, long long* len) {
  if (section_index < sections.size()) {
    auto it = sections.begin();
    std::advance(it, section_index);
    *address = it->first;
    *len = it->second;
    section_index++;
    return 1;
  }
  return 0;
}

extern "C" void read_section_void(long long address, void* buffer, uint64_t size = 0) {
  assert(mems.count(address) > 0);
  capture_memif.read(address, (size == 0) ? sections[address] : size, buffer);
}

extern "C" void read_section_sv(long long address, const svOpenArrayHandle buffer) {
  void* buf = svGetArrayPtr(buffer);
  assert(mems.count(address) > 0);
  const auto& v = mems.find(address)->second;
  memcpy(buf, v.data(), v.size());
}

extern "C" char read_symbol(const char* symbol_name, long long* address) {
  auto it = symbols.find(symbol_name);
  if (it != symbols.end()) {
    *address = it->second;
    return 0;
  }
  return 1;
}
