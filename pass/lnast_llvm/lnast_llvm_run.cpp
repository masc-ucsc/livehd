// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// lnast_llvm_run DIR CYCLES [CALLS]: load the kernel objects DIR/kernel.dut.json lists (the descriptor
// `lhd pass lnast-llvm` writes, sim/formats/dut.md) and print one `TRACE <cycle> name=value ...` line per
// cycle, driven by the same closed-form stimulus the Pyrope testbench uses:
//   input i, cycle c:  (((c+1)*P_i + (c+1)*(c+1)*Q_i) >> 3) masked to the width
//   P_i = 2654435761 + 1234567*i,  Q_i = 40503 + 2*i   (i = index among the inputs)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "descriptor.hpp"
#include "sim_native_abi.hpp"
#include "sim_native_rt.hpp"
#include "wide_decimal.hpp"

namespace {

using livehd::sim::Dut_field;

uint64_t mask_of(uint32_t bits) { return bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1); }

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: lnast_llvm_run DIR CYCLES\n");
    return 2;
  }
  const std::string dir = argv[1];
  const uint64_t cycles = std::strtoull(argv[2], nullptr, 10);
  const auto read = livehd::sim::read_dut(dir, "kernel");
  if (!read) {
    std::fprintf(stderr, "lnast_llvm_run: %s\n", read.error().c_str());
    return 1;
  }
  const auto& dut = *read;
  // the inputs (in stimulus order), the outputs, then the registers and memories
  std::vector<const Dut_field*> ins, outs, regs;
  for (const auto& f : dut.fields) {
    (f.kind == Dut_field::input ? ins : f.kind == Dut_field::output ? outs : regs).push_back(&f);
  }
  const size_t words = dut.words;

  livehd::sim::Native_objects objects;
  std::string error;
  for (const auto& name : dut.objects) {
    const auto object = dir + "/" + name;
    if (!objects.load(object, error)) {
      std::fprintf(stderr, "load %s: %s\n", object.c_str(), error.c_str());
      return 1;
    }
  }
  // Activity gating (lnast_llvm.hpp): `gate_bits` dirty bits from state word `gate_word`, one per
  // kernel in edge, fall, settle order; a kernel runs when its bit is set, cleared before the call.
  const size_t gate_word = dut.gate_word;
  const size_t gate_bits = dut.gate_bits;
  struct Call {
    livehd::sim::Native_function fn;
    long bit;  // -1: always (a commit kernel, or no gating)
    // 3f-fluid TG: a token-region kernel (lnast_llvm.hpp edge_guards) runs exactly when bits [shift, shift +
    // width) of state word `guard` are non-zero (zero when `neg`); its dirty bit is ignored.
    long guard = -1;
    unsigned shift = 0, width = 0;
    bool neg = false;
    std::string name;
    uint64_t runs = 0;
  };
  std::vector<Call> calls;
  long next_bit = 0;
  const auto resolve = [&](const std::vector<std::string>& names, bool gated, bool edge = false) {
    for (const auto& fn : names) {
      auto entry = objects.lookup(fn, error);
      if (entry == nullptr) {
        std::fprintf(stderr, "lookup %s: %s\n", fn.c_str(), error.c_str());
        return false;
      }
      Call call{entry, gated && gate_bits != 0 ? next_bit : -1};
      call.name = fn;
      // 3f-fluid TG: the edge kernels are numbered first, so next_bit is the edge index here
      if (edge && static_cast<size_t>(next_bit) < dut.edge_guards.size() && dut.edge_guards[next_bit].word >= 0) {
        const auto& guard = dut.edge_guards[next_bit];
        call.guard = static_cast<long>(guard.word);
        call.shift = guard.shift;
        call.width = guard.width;
        call.neg = guard.neg;
      }
      calls.push_back(call);
      next_bit += gated ? 1 : 0;
    }
    return true;
  };
  const auto one = [](const std::string& name) { return name.empty() ? std::vector<std::string>{} : std::vector<std::string>{name}; };
  if (!resolve(dut.edge, true, true) || !resolve(one(dut.commit), false) || !resolve(dut.fall, true) || !resolve(one(dut.fall_commit), false)
      || !resolve(dut.settle, true)) {
    return 1;
  }
  uint64_t kernel_runs = 0;
  const auto entry = [&](uint64_t* state, void** resources) {
    for (auto& call : calls) {
      if (call.guard >= 0) {  // 3f-fluid TG
        uint64_t v = state[call.guard] >> call.shift;
        if (call.width < 64) {
          v &= (uint64_t{1} << call.width) - 1;
        }
        if ((v != 0) == call.neg) {
          continue;
        }
      } else if (call.bit >= 0) {
        auto& word = state[gate_word + static_cast<size_t>(call.bit) / 64];
        const uint64_t mask = uint64_t{1} << (call.bit % 64);
        if ((word & mask) == 0) {
          continue;
        }
        word &= ~mask;
      }
      ++kernel_runs;
      ++call.runs;
      call.fn(state, resources);
    }
  };
  const char* dump = std::getenv("LNAST_LLVM_DUMP");
  // LNAST_LLVM_EVERY=N: print only cycles with c % N == N-1 (speed runs; the testbench matches).
  const uint64_t every = std::getenv("LNAST_LLVM_EVERY") != nullptr ? std::strtoull(std::getenv("LNAST_LLVM_EVERY"), nullptr, 10) : 1;
  std::vector<uint64_t> state(words + 1, 0);
  auto store = [&](const Dut_field& f, uint64_t v) {
    v &= mask_of(f.bits);
    if (f.sign && f.bits < 64 && ((v >> (f.bits - 1)) & 1)) {
      v |= ~mask_of(f.bits);
    }
    if (state[f.word] != v) {
      for (const auto bit : f.marks) {
        state[gate_word + bit / 64] |= uint64_t{1} << (bit % 64);
      }
    }
    state[f.word] = v;
  };
  // power-on: a register with an initializer takes its low word; every other word, memories included, is zero
  for (const auto* r : regs) {
    if (r->kind == Dut_field::reg && r->has_init) {
      store(*r, r->init.front());
    }
  }
  for (size_t bit = 0; bit < gate_bits; ++bit) {  // power-on: every kernel runs
    state[gate_word + bit / 64] |= uint64_t{1} << (bit % 64);
  }
  for (uint64_t c = 0; c < cycles; ++c) {
    for (size_t i = 0; i < ins.size(); ++i) {
      const uint64_t p = 2654435761ull + 1234567ull * i;
      const uint64_t q = 40503ull + 2ull * i;
      store(*ins[i], ((((c + 1) * p) + (c + 1) * (c + 1) * q) >> 3));
    }
    entry(state.data(), nullptr);
    if (every > 1 && c % every != every - 1) {
      continue;
    }
    std::printf("TRACE %llu", static_cast<unsigned long long>(c));
    for (const auto* o : outs) {
      if (o->bits > 64) {
        std::printf(" %s=%s", o->name.c_str(), livehd::wide_decimal(&state[o->word], o->bits, o->sign).c_str());
        continue;
      }
      uint64_t v = state[o->word] & mask_of(o->bits);
      if (o->sign && o->bits != 0 && ((v >> (o->bits - 1)) & 1)) {
        std::printf(" %s=%lld", o->name.c_str(), static_cast<long long>(v | ~mask_of(o->bits)));
      } else {
        std::printf(" %s=%llu", o->name.c_str(), static_cast<unsigned long long>(v));
      }
    }
    std::printf("\n");
    if (dump != nullptr) {  // LNAST_LLVM_DUMP=name1,name2: registers/memories as hex words (debug aid)
      std::printf("STATE %llu", static_cast<unsigned long long>(c));
      for (const auto* r : regs) {
        if ((std::string(",") + dump + ",").find("," + r->name + ",") == std::string::npos) {
          continue;
        }
        std::printf(" %s=", r->name.c_str());
        // a memory's state words: Native_array_layout, as its `state_words` in the descriptor
        const size_t n = r->kind == Dut_field::memory ? livehd::sim::Native_array_layout(r->bits, r->entries).words() : (r->bits + 63) / 64;
        for (size_t w = n; w-- > 0;) {
          std::printf("%016llx", static_cast<unsigned long long>(state[r->word + w]));
        }
      }
      std::printf("\n");
    }
  }
  if (argc > 3) {  // 3f-fluid TG: lnast_llvm_run DIR CYCLES CALLS_FILE writes the calls per kernel
    std::ofstream out(argv[3]);
    for (const auto& call : calls) {
      out << call.name << " " << call.runs << (call.guard >= 0 ? " token" : "") << "\n";
    }
  }
  if (std::getenv("LNAST_LLVM_STATS") != nullptr) {  // how much the gating skipped
    std::fprintf(stderr, "lnast_llvm_run: %llu kernel calls of %llu\n", static_cast<unsigned long long>(kernel_runs),
                 static_cast<unsigned long long>(cycles * calls.size()));
  }
  return 0;
}
