//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// lnast_llvm_run DIR CYCLES [CALLS]: load the kernel objects DIR/kernel.json lists and print one
// `TRACE <cycle> name=value ...` line per cycle, driven by the same closed-form
// stimulus the Pyrope testbench uses:
//   input i, cycle c:  (((c+1)*P_i + (c+1)*(c+1)*Q_i) >> 3) masked to the width
//   P_i = 2654435761 + 1234567*i,  Q_i = 40503 + 2*i   (i = index among the inputs)
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "inou/cgen/sim_native_rt.hpp"
#include "wide_decimal.hpp"

namespace {

struct Field {
  std::string name;
  uint32_t    bits = 0;
  bool        sign = false;
  size_t      word = 0;
  uint64_t    init = 0;
  std::vector<uint32_t> marks;  // activity gating: the kernel bits to set when this input changes
};

// kernel.json is written by lnast_llvm.cpp in a fixed shape; read it with a scanner, not a JSON library.
std::string slurp(const std::string& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

std::vector<Field> parse_list(const std::string& js, const std::string& key) {
  std::vector<Field> out;
  auto               at = js.find("\"" + key + "\"");
  if (at == std::string::npos) {
    return out;
  }
  auto open  = js.find('[', at);
  auto close = js.find(']', open);
  auto body  = js.substr(open + 1, close - open - 1);
  size_t pos = 0;
  auto   num = [&](const std::string& obj, const std::string& k) -> uint64_t {
    auto p = obj.find("\"" + k + "\":");
    return p == std::string::npos ? 0 : std::strtoull(obj.c_str() + p + k.size() + 3, nullptr, 10);
  };
  while ((pos = body.find('{', pos)) != std::string::npos) {
    auto end = body.find('}', pos);
    auto obj = body.substr(pos, end - pos + 1);
    Field f;
    auto  n = obj.find("\"name\":\"") + 8;
    f.name  = obj.substr(n, obj.find('"', n) - n);
    f.bits  = static_cast<uint32_t>(num(obj, "bits"));
    f.sign  = num(obj, "sign") != 0;
    f.word  = num(obj, "word");
    f.init  = num(obj, "init");
    if (auto m = obj.find("\"marks\":\""); m != std::string::npos) {
      std::istringstream bits(obj.substr(m + 9, obj.find('"', m + 9) - m - 9));
      for (uint32_t bit; bits >> bit;) {
        f.marks.push_back(bit);
      }
    }
    out.push_back(f);
    pos = end + 1;
  }
  return out;
}

uint64_t mask_of(uint32_t bits) { return bits >= 64 ? ~uint64_t{0} : ((uint64_t{1} << bits) - 1); }

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: lnast_llvm_run DIR CYCLES\n");
    return 2;
  }
  const std::string dir    = argv[1];
  const uint64_t    cycles = std::strtoull(argv[2], nullptr, 10);
  const auto        js     = slurp(dir + "/kernel.json");
  auto              ins    = parse_list(js, "inputs");
  auto              outs   = parse_list(js, "outputs");
  auto              regs   = parse_list(js, "regs");
  auto              pos    = js.find("\"words\":");
  const size_t      words  = std::strtoull(js.c_str() + pos + 8, nullptr, 10);
  // "key": ["a", "b"] (and "commit": "name")
  const auto        strings = [&](const std::string& key) {
    std::vector<std::string> out;
    auto                     at = js.find("\"" + key + "\":");
    if (at == std::string::npos) {
      return out;
    }
    at               = js.find_first_of("[\"", at + key.size() + 3);
    const bool list  = js[at] == '[';
    const auto close = list ? js.find(']', at) : js.find('"', at + 1) + 1;
    for (auto q = js.find('"', at); q != std::string::npos && q < close; q = js.find('"', q + 1)) {
      const auto e = js.find('"', q + 1);
      if (e > q + 1) {
        out.push_back(js.substr(q + 1, e - q - 1));
      }
      q = e;
    }
    return out;
  };

  livehd::sim::Native_objects objects;
  std::string                 error;
  for (const auto& object : strings("objects")) {
    if (!objects.load(object, error)) {
      std::fprintf(stderr, "load %s: %s\n", object.c_str(), error.c_str());
      return 1;
    }
  }
  // Activity gating (lnast_llvm.hpp): `gate_bits` dirty bits from state word `gate_word`, one per
  // kernel in edge, fall, settle order; a kernel runs when its bit is set, cleared before the call.
  const auto number = [&](const std::string& key) {
    const auto at = js.find("\"" + key + "\":");
    return at == std::string::npos ? 0ull : std::strtoull(js.c_str() + at + key.size() + 3, nullptr, 10);
  };
  const size_t gate_word = number("gate_word");
  const size_t gate_bits = number("gate_bits");
  struct Call {
    livehd::sim::Native_function fn;
    long                         bit;  // -1: always (a commit kernel, or no gating)
    // 3f-fluid TG: a token-region kernel (lnast_llvm.hpp edge_guards) runs exactly when bits [shift, shift +
    // width) of state word `guard` are non-zero (zero when `neg`); its dirty bit is ignored.
    long                         guard = -1;
    unsigned                     shift = 0, width = 0;
    bool                         neg   = false;
    std::string                  name;
    uint64_t                     runs = 0;
  };
  // "edge_guards": [word,shift,width,neg, ...] (3f-fluid TG; absent: no region kernel)
  std::vector<long long> guards;
  if (auto at = js.find("\"edge_guards\":"); at != std::string::npos) {
    const char* p   = js.c_str() + js.find('[', at) + 1;
    const char* end = js.c_str() + js.find(']', at);
    while (p < end) {
      char* next = nullptr;
      guards.push_back(std::strtoll(p, &next, 10));
      if (next == p) {
        break;
      }
      p = next;
      while (p < end && (*p == ',' || *p == ' ')) {
        ++p;
      }
    }
  }
  std::vector<Call> calls;
  long              next_bit = 0;
  const auto        resolve  = [&](const std::string& key, bool gated) {
    for (const auto& fn : strings(key)) {
      auto entry = objects.lookup(fn, error);
      if (entry == nullptr) {
        std::fprintf(stderr, "lookup %s: %s\n", fn.c_str(), error.c_str());
        return false;
      }
      Call call{entry, gated && gate_bits != 0 ? next_bit : -1};
      call.name = fn;
      // 3f-fluid TG: the edge kernels are numbered first, so next_bit is the edge index here
      if (key == "edge" && static_cast<size_t>(next_bit) * 4 + 3 < guards.size() && guards[next_bit * 4] >= 0) {
        call.guard = static_cast<long>(guards[next_bit * 4]);
        call.shift = static_cast<unsigned>(guards[next_bit * 4 + 1]);
        call.width = static_cast<unsigned>(guards[next_bit * 4 + 2]);
        call.neg   = guards[next_bit * 4 + 3] != 0;
      }
      calls.push_back(call);
      next_bit += gated ? 1 : 0;
    }
    return true;
  };
  if (!resolve("edge", true) || !resolve("commit", false) || !resolve("fall", true) || !resolve("fall_commit", false)
      || !resolve("settle", true)) {
    return 1;
  }
  uint64_t   kernel_runs = 0;
  const auto entry       = [&](uint64_t* state, void** resources) {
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
        auto&          word = state[gate_word + static_cast<size_t>(call.bit) / 64];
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
  const char*           dump = std::getenv("LNAST_LLVM_DUMP");
  // LNAST_LLVM_EVERY=N: print only cycles with c % N == N-1 (speed runs; the testbench matches).
  const uint64_t every = std::getenv("LNAST_LLVM_EVERY") != nullptr ? std::strtoull(std::getenv("LNAST_LLVM_EVERY"), nullptr, 10) : 1;
  std::vector<uint64_t> state(words + 1, 0);
  auto                  store = [&](const Field& f, uint64_t v) {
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
  for (const auto& r : regs) {
    store(r, r.init);
  }
  for (size_t bit = 0; bit < gate_bits; ++bit) {  // power-on: every kernel runs
    state[gate_word + bit / 64] |= uint64_t{1} << (bit % 64);
  }
  for (uint64_t c = 0; c < cycles; ++c) {
    for (size_t i = 0; i < ins.size(); ++i) {
      const uint64_t p = 2654435761ull + 1234567ull * i;
      const uint64_t q = 40503ull + 2ull * i;
      store(ins[i], ((((c + 1) * p) + (c + 1) * (c + 1) * q) >> 3));
    }
    entry(state.data(), nullptr);
    if (every > 1 && c % every != every - 1) {
      continue;
    }
    std::printf("TRACE %llu", static_cast<unsigned long long>(c));
    for (const auto& o : outs) {
      if (o.bits > 64) {
        std::printf(" %s=%s", o.name.c_str(), livehd::wide_decimal(&state[o.word], o.bits, o.sign).c_str());
        continue;
      }
      uint64_t v = state[o.word] & mask_of(o.bits);
      if (o.sign && o.bits != 0 && ((v >> (o.bits - 1)) & 1)) {
        std::printf(" %s=%lld", o.name.c_str(), static_cast<long long>(v | ~mask_of(o.bits)));
      } else {
        std::printf(" %s=%llu", o.name.c_str(), static_cast<unsigned long long>(v));
      }
    }
    std::printf("\n");
    if (dump != nullptr) {  // LNAST_LLVM_DUMP=name1,name2: registers/memories as hex words (debug aid)
      std::printf("STATE %llu", static_cast<unsigned long long>(c));
      for (const auto& r : regs) {
        if ((std::string(",") + dump + ",").find("," + r.name + ",") == std::string::npos) {
          continue;
        }
        std::printf(" %s=", r.name.c_str());
        for (size_t w = (r.bits + 63) / 64; w-- > 0;) {
          std::printf("%016llx", static_cast<unsigned long long>(state[r.word + w]));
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
    std::fprintf(stderr,
                 "lnast_llvm_run: %llu kernel calls of %llu\n",
                 static_cast<unsigned long long>(kernel_runs),
                 static_cast<unsigned long long>(cycles * calls.size()));
  }
  return 0;
}
