// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// `lhd_simrt SIMDIR [driver args]` loads the native DUT kernels and testbench object into one JIT dylib.
// It allocates each test's flat state, applies the power-on policy and runs the test function.
// The CLI reads the test verdicts, exit code and `--result-json` results.
//
// Supported driver arguments: --list-tests, --test NAME (repeatable), --seed N, --init-zero,
// --result-json PATH, --set KEY=VALUE (sim.unknown_zero, sim.warn_undefined, sim.tune.profile=on: others ignored),
// --no-checkpoint / --ckpt-dir DIR, --restart-cycle N, +param=VALUE.

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <ranges>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "debug_env.hpp"
#include "descriptor.hpp"
#include "file_utils.hpp"
#include "fnv1a.hpp"
#include "hlop/readmem.hpp"
#include "json_util.hpp"
#include "lhd_sim_observe.hpp"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "sim_events.hpp"
#include "sim_native_abi.hpp"
#include "sim_native_rt.hpp"
#include "sv_initial.hpp"
#include "tb_abi.hpp"
#include "tb_integer.hpp"
#include "wide_decimal.hpp"

namespace {

using livehd::sim::sim_event;
namespace obs = lhd::sim_observe;
namespace fs = std::filesystem;

std::string slurp(const std::string& path) { return livehd::file_utils::read_file(path).value_or(std::string{}); }

using livehd::hash_util::fnv1a64;
using livehd::json_util::escape;

using livehd::sim::Dut;
using Field = livehd::sim::Dut_field;

// Kernel objects in the order the step calls them (e2 before e10): the JIT places the objects in the order they are
// loaded, so consecutive kernels then sit in consecutive code pages instead of a random permutation of them.
bool natural_less(const std::string& a, const std::string& b) {
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    if (std::isdigit(static_cast<unsigned char>(a[i])) != 0 && std::isdigit(static_cast<unsigned char>(b[j])) != 0) {
      size_t i2 = i, j2 = j;
      while (i2 < a.size() && std::isdigit(static_cast<unsigned char>(a[i2])) != 0) {
        ++i2;
      }
      while (j2 < b.size() && std::isdigit(static_cast<unsigned char>(b[j2])) != 0) {
        ++j2;
      }
      const auto na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
      if (na.size() != nb.size()) {
        return na.size() < nb.size();
      }
      if (na != nb) {
        return na < nb;
      }
      i = i2;
      j = j2;
    } else {
      if (a[i] != b[j]) {
        return a[i] < b[j];
      }
      ++i;
      ++j;
    }
  }
  return a.size() - i < b.size() - j;
}

// ---- the state-word layout of one field (a memory's: Native_array_layout in core/sim_native_abi.hpp, as the kernels lay it out) ----
using livehd::sim::Native_array_layout;

void put(uint64_t* st, const Field& f, uint64_t e, const uint64_t* in) {
  const size_t n = (f.bits + 63) / 64;
  if (f.kind != 3) {
    std::memcpy(&st[f.word], in, n * 8);
    if (f.sign && f.bits % 64 != 0 && ((in[n - 1] >> ((f.bits - 1) % 64)) & 1) != 0) {
      st[f.word + n - 1] |= ~((uint64_t{1} << (f.bits % 64)) - 1);
    }
    return;
  }
  const Native_array_layout layout(f.bits, f.entries);
  const auto offset = layout.bit_offset(e);
  if (layout.packed) {
    const size_t bytes = layout.words() * sizeof(uint64_t);
    unsigned __int128 whole = 0;
    std::memcpy(&whole, &st[f.word], bytes);
    unsigned __int128 value = in[0];
    if (n > 1) {
      value |= static_cast<unsigned __int128>(in[1]) << 64;
    }
    const unsigned __int128 mask = ((static_cast<unsigned __int128>(1) << f.bits) - 1) << offset;
    whole = (whole & ~mask) | ((value << offset) & mask);
    std::memcpy(&st[f.word], &whole, bytes);
  } else {
    std::memcpy(reinterpret_cast<char*>(&st[f.word]) + offset / 8, in, layout.storage_bits / 8);
  }
}

// Power-on, defined here (each field's `fill` in <stem>.dut.json; sim/formats/dut.md): every word zero, a register with an initializer at that value,
// unknown state drawn from the seed and the field NAME (never the layout order).
void power_on(uint64_t* st, const Dut& d, bool zero_uninitialized, bool unknown_zero, uint64_t seed) {
  std::memset(st, 0, (d.words + 1) * sizeof(uint64_t));
  for (const auto& f : d.fields) {
    if (f.kind < 2 && !f.has_init) {
      continue;
    }
    if (f.kind != 3 && f.has_init) {
      for (size_t w = 0; w < (f.bits + 63) / 64 && w < f.init.size(); ++w) {
        st[f.word + w] = f.init[w];
      }
      continue;
    }
    if (f.kind == 3 && f.image.radix != 0) {
      // A `std.readmemh/b` preload: the file is read now, so a content-only change needs no rebuild, and a missing or
      // malformed file stops the run with its name (hlop's parser rejects the whole file before any entry is written).
      for (const auto& w : hlop::read_memory_image(f.image.path, f.image.radix, static_cast<int>(f.bits), f.entries)) {
        std::vector<uint64_t> words((f.bits + 63) / 64 + 1, 0);
        for (size_t i = 0; i < w.binary.size(); ++i) {  // MSB first; an x/z bit reads as 0
          if (w.binary[w.binary.size() - 1 - i] == '1') {
            words[i / 64] |= uint64_t{1} << (i % 64);
          }
        }
        put(st, f, w.address, words.data());
      }
      continue;
    }
    if (f.kind == 3 && f.has_init) {
      const size_t nw = (f.bits + 63) / 64;
      for (uint64_t e = 0; e < f.entries; ++e) {
        put(st, f, e, f.init.data() + e * nw);
      }
      continue;
    }
    if (f.fill == 0 || (f.fill == 1 && zero_uninitialized)) {
      continue;
    }
    if (unknown_zero && f.kind == 2 && f.name.starts_with("__unknown")) {
      continue;
    }
    const uint64_t named = fnv1a64(f.name, seed ^ 0x6c6e6173745f7369ULL);
    for (uint64_t e = 0; e < (f.kind == 3 ? f.entries : 1); ++e) {
      std::vector<uint64_t> words((f.bits + 63) / 64 + 1, 0);
      uint64_t s = named ^ (e * 0xD6E8FEB86659FD93ULL);
      for (size_t w = 0; w < (f.bits + 63) / 64; ++w) {
        s += 0x9E3779B97F4A7C15ULL;
        uint64_t r = s;
        r = (r ^ (r >> 30)) * 0xBF58476D1CE4E5B9ULL;
        r = (r ^ (r >> 27)) * 0x94D049BB133111EBULL;
        words[w] = r ^ (r >> 31);
      }
      if (f.bits % 64 != 0) {
        words[(f.bits - 1) / 64] &= (uint64_t{1} << (f.bits % 64)) - 1;
      }
      put(st, f, e, words.data());
    }
  }
}

struct Site {
  std::string loc, cond, lhs, op, rhs, msg;
  int line = 0;
  bool cmp = false, lhs_lit = false, rhs_lit = false;
  unsigned lhs_bits = 0, rhs_bits = 0;
};

struct Print_seg {
  bool hole = false;
  std::string text;
  char base = 'd';
  size_t width = 0;
  bool sep = false;
  unsigned bits = 0;  // the hole value's width (signed two's complement)
};

// A literal with `?` bits: known bits + the mask of the unknown ones (little-endian words), drawn once per run.
struct Unknown_site {
  unsigned bits = 0;
  bool sign = false;
  std::vector<uint64_t> known, mask;
  uint64_t key = 0;
};
struct Print_site {
  std::string prefix;
  bool newline = true;
  std::vector<Print_seg> segs;
};

std::vector<Print_seg> read_segments(const rapidjson::Value& site) {
  std::vector<Print_seg> segments;
  for (const auto& g : site["segs"].GetArray()) {
    Print_seg sg;
    sg.hole = g["hole"].GetBool();
    sg.text.assign(g["text"].GetString(), g["text"].GetStringLength());
    sg.base = g["base"].GetString()[0];
    sg.width = g["width"].GetUint64();
    sg.sep = g["sep"].GetBool();
    sg.bits = g["bits"].GetUint();
    segments.push_back(std::move(sg));
  }
  return segments;
}

struct Fail_info {
  bool has = false;
  int64_t cycle = 0;
  std::string cond, file, msg, loc;
  int line = 0;
};

struct Ckpt_cfg {
  bool enabled = false;
  std::string dir;  // <workdir>/ckpt
  double min_secs = 10.0, max_overhead = 0.10;
  long max = 10, every = 0;
};

// ---- VCD output from replayed native state ----------
struct Vcd_var {
  size_t field = 0;  // index in the DUT's fields
  std::string id;
};
struct Vcd_out {
  std::ofstream out;
  std::vector<Vcd_var> vars;
  std::vector<std::string> last;
  std::vector<std::string> clock_ids;
  bool started = false;
};

std::string vcd_id(size_t n) {
  std::string id;
  do {
    id += static_cast<char>('!' + n % 90);
    n /= 90;
  } while (n != 0);
  return id;
}

using Settle = void (*)(uint64_t*);
using Test_fn = int64_t (*)(prp_tb::Rt*, uint64_t*, const int64_t*);

struct Observed_field {
  const Field* field;
  size_t instance;
};

struct Replay_capture {
  const obs::Observer* observer = nullptr;
  const std::vector<Observed_field>* fields = nullptr;
  const std::vector<Settle>* settle = nullptr;
  const std::vector<std::string>* scopes = nullptr;
  std::ostream* samples = nullptr;
  obs::Observer* reducer = nullptr;
  std::vector<Vcd_out> vcds;
  std::vector<std::string> row;
  std::vector<uint64_t> scratch;
  std::vector<std::vector<size_t>> outputs;
  int64_t from = 0, to = -1;
  int64_t vcd_from = 0, vcd_to = -1;
  int64_t sample_cycle = -1;

  void flush_row() {
    if (sample_cycle < 0) {
      return;
    }
    if (reducer != nullptr) {
      reducer->sample(sample_cycle, row);
      return;
    }
    *samples << sample_cycle;
    for (const auto& hex : row) {
      *samples << ' ' << hex;
    }
    *samples << '\n';
  }
};

// The testbench ABI encodes a string as its one-based position in the checkpoint's string list.
class String_pool {
  std::vector<std::string> values_;
  std::map<std::string, int64_t> handles_;

public:
  const std::vector<std::string>& values() const { return values_; }
  int64_t intern(const std::string& text) {
    const auto [it, fresh] = handles_.try_emplace(text, static_cast<int64_t>(values_.size() + 1));
    if (fresh) {
      values_.push_back(text);
    }
    return it->second;
  }
  void restore(const std::vector<std::string>& saved) {
    values_ = saved;
    handles_.clear();
    for (size_t i = 0; i < values_.size(); ++i) {
      handles_.emplace(values_[i], static_cast<int64_t>(i + 1));
    }
  }
};

using Step_values = std::map<std::pair<size_t, const Field*>, std::vector<uint64_t>>;

struct Site_report {
  std::string what, where, text;
  bool fatal = false;
};

struct Checkpoint;

constexpr int64_t kNoStop = std::numeric_limits<int64_t>::max();
constexpr int64_t kStopAfterFail = 4;

struct Rt_ctx : prp_tb::Rt {
  const std::vector<Site>* sites = nullptr;
  const std::vector<Print_site>* prints = nullptr;
  const std::vector<Unknown_site>* unknowns = nullptr;
  const std::vector<Print_site>* strings = nullptr;
  String_pool pool;
  uint64_t seed = 1;
  bool unknown_zero = false;
  Fail_info* first = nullptr;
  std::string file;
  // checkpoints
  Ckpt_cfg ckpt;
  std::string test_dir;  // <ckpt dir>/<test>
  size_t state_words = 0;
  size_t frame_slots = 0;
  std::string design_id;
  std::string args_id;  // the supplied arguments and the resolved parameters: a checkpoint is only reusable under the same
  // std.testplusarg / std.valueplusarg
  const std::map<std::string, std::string>* plus = nullptr;
  const std::set<std::string>* flags = nullptr;
  std::set<std::string>* consumed = nullptr;
  std::string plusarg_err;
  std::chrono::steady_clock::time_point last_ckpt = std::chrono::steady_clock::now();
  double interval = 10.0;
  pid_t child = -1;
  bool wrote_checkpoint = false;
  // trace replay
  Replay_capture* capture = nullptr;
  bool replaying = false;
  bool legacy = false;
  // sim.warn_undefined
  bool warn_undefined = true;
  int64_t stop_after_fail = kStopAfterFail;  // sim.stop_after_fail; negative: none
  std::vector<const Dut*> inst_duts;  // per instance of the running test
  std::vector<size_t> inst_bases;
  std::set<std::pair<std::string, std::string>> reported;
  // Per instance, per Dut::undefined site: 1 once the site's (what, where) is in `reported`, so a site that keeps
  // firing costs one byte test instead of building and looking up a string pair every flagged cycle. Only grows with
  // `reported`; restore_checkpoint replaces `reported` and clears it.
  std::vector<std::vector<uint8_t>> inst_seen;
  size_t undefined_errors = 0;  // fatal sites hit: each fails the test
  std::vector<uint8_t> inst_checked;  // per instance: 1 once its Dut::checks_on_word was found set

  // `state` ends a part of the run.
  void note_checked(std::span<const uint64_t> state) {
    for (size_t i = 0; i < inst_duts.size(); ++i) {
      const auto word = inst_duts[i]->checks_on_word;
      if (word >= 0 && inst_bases[i] + word < state.size() && state[inst_bases[i] + word] != 0) {
        inst_checked[i] = 1;
      }
    }
  }

  int64_t failed_period = -1;  // the DUT steps taken by the first failure; -1: none yet

  // A check failed once `steps` DUT steps were taken: run a few more, then stop.
  void failed_after(int64_t steps) {
    if (failed_period < 0) {
      failed_period = steps;
      stop_period = stop_after_fail < 0 ? kNoStop : steps + stop_after_fail;
    }
  }
  // Start at `steps` with the failure of an earlier part of the run. A start past the limit comes
  // from a run that was allowed to go further: it gets the full count from here.
  void resume_failure(int64_t failed, int64_t steps) {
    failed_period = failed;
    if (failed < 0 || stop_after_fail < 0) {
      stop_period = kNoStop;
    } else {
      stop_period = (failed + stop_after_fail < steps ? steps : failed) + stop_after_fail;
    }
  }
  std::string test_id;
  const std::vector<std::pair<std::string, std::string>>* descriptors = nullptr;
  std::vector<Settle> mark, settle;
  std::vector<std::string> inst_names;
  std::vector<uint64_t> step_words;
  int64_t step_cycle = -2;
  int64_t iteration = 0, armed = 0;
  std::string* segment_out = nullptr;
  std::vector<Site_report>* segment_sites = nullptr;
  Checkpoint* segment_end = nullptr;
};

long poll_period(const Ckpt_cfg& c) { return c.every > 0 ? c.every : 256; }

struct Checkpoint {
  int64_t cycle = -1;
  int64_t stmt = -1;
  int64_t tick_index = -1;
  int64_t period = 0;
  std::filesystem::path path;
  std::vector<std::string> pool;
  Fail_info first;
  // Invalid-read (fatal undefined) state: a hit before the checkpoint must survive a resume.
  size_t undefined_errors = 0;
  std::vector<std::pair<std::string, std::string>> reported;
  int64_t iteration = -1;
  int64_t failed_period = -1;
  std::vector<uint64_t> state;
  std::vector<int64_t> frame;
  std::optional<Step_values> last_step;
};

size_t field_words(const Field& f) { return f.kind == Field::memory ? Native_array_layout(f.bits, f.entries).words() : (f.bits + 63) / 64; }

template <typename Words>
auto words_of(const Rt_ctx& rt, size_t inst, const Field& f, Words& state) {
  return std::span(state).subspan(rt.inst_bases[inst] + f.word, field_words(f));
}

template <typename Visit>
void each_scalar(const Rt_ctx& rt, Visit visit) {
  for (size_t i = 0; i < rt.inst_duts.size(); ++i) {
    for (const auto& f : rt.inst_duts[i]->fields) {
      if (f.kind != Field::memory) {
        visit(i, f, rt.inst_bases[i] + f.word, field_words(f));
      }
    }
  }
}

std::vector<uint64_t> scalar_words(const Rt_ctx& rt, const uint64_t* state) {
  std::vector<uint64_t> out;
  each_scalar(rt, [&](size_t, const Field&, size_t at, size_t n) { out.insert(out.end(), state + at, state + at + n); });
  return out;
}

void step_done_cb(prp_tb::Rt* base, const uint64_t* state) {
  auto* rt = static_cast<Rt_ctx*>(base);
  rt->step_words = scalar_words(*rt, state);
  rt->step_cycle = rt->cycle;
}

Step_values changed_since_step(const Rt_ctx& rt, const uint64_t* state) {
  Step_values out;
  const auto* was = rt.step_words.data();
  each_scalar(rt, [&](size_t inst, const Field& f, size_t at, size_t n) {
    if (!std::equal(was, was + n, state + at)) {
      out.emplace(std::pair{inst, &f}, std::vector(was, was + n));
    }
    was += n;
  });
  return out;
}

Checkpoint checkpoint_here(const Rt_ctx& rt, const uint64_t* state, int64_t cycle, int64_t stmt) {
  Checkpoint at{.cycle = cycle, .stmt = stmt, .tick_index = rt.legacy ? cycle : rt.tick_index, .period = rt.period, .pool = rt.pool.values()};
  at.iteration = rt.iteration;
  at.failed_period = rt.failed_period;
  at.frame.assign(rt.frame, rt.frame + rt.frame_slots);
  if (rt.step_cycle == cycle - 1) {
    at.last_step = changed_since_step(rt, state);
  }
  return at;
}

bool write_checkpoint_files(const Rt_ctx& rt, const std::string& dir, const uint64_t* state, const Checkpoint& at) {
  namespace fs = std::filesystem;
  std::error_code ec;
  const std::string tmp = dir + ".tmp-" + std::to_string(::getpid());
  sim_event("writer", at.cycle);
  fs::create_directories(tmp, ec);
  const auto write_words = [&](const char* file, const void* data, size_t words) {
    std::ofstream f(tmp + file, std::ios::binary);
    f.write(static_cast<const char*>(data), static_cast<std::streamsize>(words * 8));
    f.close();
    if (f) {
      sim_event(file + 1, at.cycle, words);
    }
    return static_cast<bool>(f);
  };
  if (ec || !write_words("/state.bin", state, rt.state_words) || !write_words("/frame.bin", at.frame.data(), rt.frame_slots)) {
    fs::remove_all(tmp, ec);
    return false;
  }
  {
    rapidjson::StringBuffer buf;
    rapidjson::Writer<rapidjson::StringBuffer> w(buf);
    w.StartObject();
    w.Key("cycle");
    w.Int64(at.cycle);
    w.Key("stmt");
    w.Int64(at.stmt);
    w.Key("tick_index");
    w.Int64(at.tick_index);
    w.Key("period");
    w.Int64(at.period);
    w.Key("words");
    w.Uint64(rt.state_words);
    w.Key("slots");
    w.Uint64(rt.frame_slots);
    w.Key("layout_version");  // how state.bin's memories are laid out (each <stem>.dut.json records the same)
    w.Uint64(livehd::sim::native_layout_version);
    w.Key("design");
    w.String(rt.design_id.c_str());
    w.Key("args");
    w.String(rt.args_id.data(), static_cast<rapidjson::SizeType>(rt.args_id.size()));
    w.Key("strings");
    w.StartArray();
    for (const auto& str : at.pool) {
      w.String(str.data(), static_cast<rapidjson::SizeType>(str.size()));
    }
    w.EndArray();
    if (rt.first->has) {
      const auto& first = *rt.first;
      w.Key("first_failure");
      w.StartObject();
      w.Key("cycle");
      w.Int64(first.cycle);
      w.Key("line");
      w.Int(first.line);
      for (const auto& [key, value] : {
               std::pair{"cond", &first.cond},
               std::pair{"file", &first.file},
               std::pair{ "msg",  &first.msg},
               std::pair{ "loc",  &first.loc}
      }) {
        w.Key(key);
        w.String(value->data(), static_cast<rapidjson::SizeType>(value->size()));
      }
      w.EndObject();
    }
    if (at.failed_period >= 0) {
      w.Key("failed_period");
      w.Int64(at.failed_period);
    }
    w.Key("undefined_errors");
    w.Uint64(rt.undefined_errors);
    w.Key("undefined_reported");
    w.StartArray();
    for (const auto& [what, where] : rt.reported) {
      w.StartArray();
      w.String(what.data(), static_cast<rapidjson::SizeType>(what.size()));
      w.String(where.data(), static_cast<rapidjson::SizeType>(where.size()));
      w.EndArray();
    }
    w.EndArray();
    if (!rt.test_id.empty() && at.iteration >= 0 && at.last_step) {
      w.Key("test");
      w.RawValue(rt.test_id.data(), rt.test_id.size(), rapidjson::kObjectType);
      w.Key("iteration");
      w.Int64(at.iteration);
      w.Key("instances");
      w.StartArray();
      for (size_t i = 0; i < rt.inst_duts.size(); ++i) {
        w.StartObject();
        w.Key("stem");
        w.String(rt.inst_duts[i]->stem.data(), static_cast<rapidjson::SizeType>(rt.inst_duts[i]->stem.size()));
        w.Key("base");
        w.Uint64(rt.inst_bases[i]);
        w.EndObject();
      }
      w.EndArray();
      w.Key("last_step");
      w.StartArray();
      for (const auto& [key, words] : *at.last_step) {
        const auto& [inst, field] = key;
        w.StartArray();
        w.Uint64(inst);
        w.String(field->name.data(), static_cast<rapidjson::SizeType>(field->name.size()));
        w.Uint(field->kind);
        for (const auto word : words) {
          w.Uint64(word);
        }
        w.EndArray();
      }
      w.EndArray();
    }
    w.EndObject();
    std::ofstream f(tmp + "/meta.json");
    f << buf.GetString() << '\n';
    f.close();
    bool ok = static_cast<bool>(f);
    for (const auto& [name, text] : *rt.descriptors) {
      std::ofstream d(tmp + "/" + name, std::ios::binary);
      d << text;
      d.close();
      ok = ok && d;
    }
    if (ok) {
      sim_event("metadata", at.cycle);
    }
    if (!ok || !std::ofstream(tmp + "/complete")) {
      fs::remove_all(tmp, ec);
      return false;
    }
  }
  sim_event("complete", at.cycle);
  // The previous run's snapshot at this cycle may be from different inputs.
  // Only replace it after the entire new snapshot has been written.
  fs::remove_all(dir, ec);
  sim_event("remove", at.cycle, ec.value());
  fs::rename(tmp, dir, ec);
  const bool ok = !ec;
  sim_event("publish", at.cycle, ec.value());
  if (!ok) {
    fs::remove_all(tmp, ec);
  }
  return ok;
}

std::vector<std::pair<long, std::string>> list_checkpoints(const std::string& test_dir) {
  std::vector<std::pair<long, std::string>> out;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(test_dir, ec)) {
    const auto name = e.path().filename().string();
    if (name.size() > 1 && name.front() == 'c' && name.find_first_not_of("0123456789", 1) == std::string::npos
        && std::filesystem::exists(e.path() / "complete", ec)) {
      out.emplace_back(std::strtol(name.c_str() + 1, nullptr, 10), e.path().string());
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

bool read_progress(const rapidjson::Document& md, bool legacy, Checkpoint& ck) {
  const auto has = [&](const char* key) { return md.IsObject() && md.HasMember(key); };
  if (has("tick_index") && md["tick_index"].IsInt64() && has("period") && md["period"].IsInt64() && has("strings") && md["strings"].IsArray()) {
    ck.tick_index = md["tick_index"].GetInt64();
    ck.period = md["period"].GetInt64();
    if (ck.tick_index < 0 || ck.period < 0) {
      return false;
    }
    ck.pool.clear();
    for (const auto& str : md["strings"].GetArray()) {
      if (!str.IsString()) {
        break;
      }
      ck.pool.emplace_back(str.GetString(), str.GetStringLength());
    }
    if (ck.pool.size() != md["strings"].Size()) {
      return false;
    }
  } else if (!legacy) {
    return false;
  }
  if (has("first_failure")) {
    const auto& f = md["first_failure"];
    if (!f.IsObject() || !f.HasMember("cycle") || !f["cycle"].IsInt64() || !f.HasMember("line") || !f["line"].IsInt()) {
      return false;
    }
    ck.first.has = true;
    ck.first.cycle = f["cycle"].GetInt64();
    ck.first.line = f["line"].GetInt();
    for (const auto& [key, value] : {
             std::pair{"cond", &ck.first.cond},
             std::pair{"file", &ck.first.file},
             std::pair{ "msg",  &ck.first.msg},
             std::pair{ "loc",  &ck.first.loc}
    }) {
      if (f.HasMember(key) && f[key].IsString()) {
        value->assign(f[key].GetString(), f[key].GetStringLength());
      }
    }
  }
  if (has("failed_period")) {
    if (!md["failed_period"].IsInt64()) {
      return false;
    }
    ck.failed_period = md["failed_period"].GetInt64();
  }
  if (has("undefined_errors")) {
    if (!md["undefined_errors"].IsUint64()) {
      return false;
    }
    ck.undefined_errors = md["undefined_errors"].GetUint64();
  }
  if (has("undefined_reported") && md["undefined_reported"].IsArray()) {
    for (const auto& pr : md["undefined_reported"].GetArray()) {
      if (pr.IsArray() && pr.Size() == 2 && pr[0].IsString() && pr[1].IsString()) {
        ck.reported.emplace_back(std::string(pr[0].GetString(), pr[0].GetStringLength()), std::string(pr[1].GetString(), pr[1].GetStringLength()));
      }
    }
  }
  if (has("iteration") && md["iteration"].IsInt64()) {
    ck.iteration = md["iteration"].GetInt64();
  }
  return true;
}

std::vector<Checkpoint> compatible_checkpoints(const Rt_ctx& rt, long max_cycle, bool legacy, bool strict_args, std::string& error) {
  std::vector<Checkpoint> all;
  if (rt.ckpt.dir.empty()) {
    return all;
  }
  auto entries = list_checkpoints(rt.test_dir);
  // Check newest first so an explicit restart still diagnoses changed arguments at its selected snapshot.
  for (const auto& [cycle, path] : std::views::reverse(entries)) {
    if (max_cycle >= 0 && cycle > max_cycle) {
      continue;
    }
    rapidjson::Document md;
    md.Parse(slurp(path + "/meta.json").c_str());
    const auto has = [&](const char* key) { return md.IsObject() && md.HasMember(key); };
    if (!has("design") || !md["design"].IsString() || md["design"].GetString() != rt.design_id || !has("words") || !md["words"].IsUint64()
        || md["words"].GetUint64() != rt.state_words || !has("slots") || !md["slots"].IsUint64() || md["slots"].GetUint64() != rt.frame_slots || !has("cycle")
        || !md["cycle"].IsInt64() || md["cycle"].GetInt64() != cycle || !has("stmt") || !md["stmt"].IsInt64() || md["stmt"].GetInt64() < 0) {
      continue;
    }
    // state.bin laid out by another state layout, or by one meta.json does not name, is never read by this one.
    if (!has("layout_version") || !md["layout_version"].IsUint64() || md["layout_version"].GetUint64() != livehd::sim::native_layout_version) {
      if (strict_args) {
        error = std::format("checkpoint {} {}; this run's is layout_version {}: rerun without --restart-cycle", path,
                            !has("layout_version") ? std::string("records no state layout (no layout_version in meta.json)")
                            : md["layout_version"].IsUint64() ? std::format("has state layout_version {}", md["layout_version"].GetUint64())
                                                              : std::string("has an invalid layout_version"),
                            livehd::sim::native_layout_version);
        return {};
      }
      continue;
    }
    if (!has("args") || !md["args"].IsString() || std::string_view(md["args"].GetString(), md["args"].GetStringLength()) != rt.args_id) {
      if (strict_args) {
        error = "checkpoint simulation arguments differ from this run's (" + path + "): rerun without --restart-cycle";
        return {};
      }
      continue;
    }
    Checkpoint ck{cycle, md["stmt"].GetInt64(), cycle, cycle, path, rt.pool.values(), {}, 0, {}};
    if (!read_progress(md, legacy, ck)) {
      continue;
    }
    all.push_back(std::move(ck));
    if (strict_args) {
      break;
    }
  }
  std::reverse(all.begin(), all.end());
  return all;
}

bool read_words(const fs::path& path, void* data, size_t words) {
  std::ifstream f(path, std::ios::binary);
  return f.read(static_cast<char*>(data), static_cast<std::streamsize>(words * 8)) && f.peek() == EOF;
}

void start_at(Rt_ctx& rt, const Checkpoint& ck) {
  rt.iteration = ck.iteration;
  rt.resume = ck.cycle;
  rt.resume_stmt = ck.stmt;
  rt.tick_index = ck.tick_index;
  rt.period = ck.period;
  rt.resume_failure(ck.failed_period, ck.period);
  if (!rt.replaying) {
    *rt.first = ck.first;
    rt.undefined_errors = ck.undefined_errors;
    rt.reported.clear();
    rt.reported.insert(ck.reported.begin(), ck.reported.end());
    for (auto& seen : rt.inst_seen) {
      std::fill(seen.begin(), seen.end(), uint8_t{0});
    }
  }
  rt.pool.restore(ck.pool);
}

bool restore_checkpoint(Rt_ctx& rt, const Checkpoint& ck, std::vector<uint64_t>& state, std::vector<int64_t>& frame) {
  if (!read_words(ck.path / "state.bin", state.data(), rt.state_words) || !read_words(ck.path / "frame.bin", frame.data(), rt.frame_slots)) {
    return false;
  }
  start_at(rt, ck);
  return true;
}

void reap_checkpoint(Rt_ctx& rt) {
  if (rt.child > 0) {
    int status = 0;
    pid_t reaped;
    do {
      reaped = ::waitpid(rt.child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    if (reaped < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      std::fprintf(stderr, "lhd sim: checkpoint write failed in %s\n", rt.test_dir.c_str());
    }
    sim_event("reap", rt.child, reaped == rt.child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    rt.child = -1;
  }
  if (rt.ckpt.enabled && rt.wrote_checkpoint && rt.ckpt.max > 0) {
    const auto all = list_checkpoints(rt.test_dir);
    std::error_code ec;
    for (size_t i = 0; i + static_cast<size_t>(rt.ckpt.max) < all.size(); ++i) {
      std::filesystem::remove_all(all[i].second, ec);
      sim_event("prune", all[i].first, rt.ckpt.max, ec.value());
    }
  }
}

struct Start_field {
  size_t inst = 0;
  const Field* field = nullptr;
  bool given = false;
};

struct Start {
  Checkpoint at;
  std::vector<Start_field> fields;
};

std::expected<Start, std::string> read_start(const Rt_ctx& rt, const fs::path& dir) {
  rapidjson::Document md, own;
  md.Parse(slurp((dir / "meta.json").string()).c_str());
  own.Parse(rt.test_id.c_str());
  const rapidjson::Value none;
  const auto member = [&](const rapidjson::Value& object, const char* key) -> const rapidjson::Value& {
    if (object.IsObject()) {
      if (const auto it = object.FindMember(key); it != object.MemberEnd()) {
        return it->value;
      }
    }
    return none;
  };
  const auto& test = member(md, "test");
  const auto& instances = member(md, "instances");
  const auto& last_step = member(md, "last_step");
  const auto& args = member(md, "args");
  if (!test.IsObject() || !instances.IsArray() || !last_step.IsArray() || !args.IsString() || !member(md, "cycle").IsInt64() || !member(md, "stmt").IsInt64()
      || !member(md, "iteration").IsInt64() || !member(md, "words").IsUint64() || !member(md, "slots").IsUint64()) {
    return std::unexpected("does not describe the design it was saved from");
  }
  for (const auto& m : own.GetObject()) {
    if (member(test, m.name.GetString()) != m.value) {
      return std::unexpected(std::format("was saved with another {}", m.name.GetString()));
    }
  }
  if (std::string_view(args.GetString(), args.GetStringLength()) != rt.args_id) {
    return std::unexpected("was saved with other simulation arguments");
  }
  const auto& layout = member(md, "layout_version");
  if (!layout.IsUint64() || layout.GetUint64() != livehd::sim::native_layout_version) {
    return std::unexpected("has another state layout");
  }

  Start start;
  auto& at = start.at;
  at.cycle = member(md, "cycle").GetInt64();
  at.stmt = member(md, "stmt").GetInt64();
  std::error_code ec;
  const auto size = fs::file_size(dir / "state.bin", ec);
  const auto file = std::make_unique_for_overwrite<uint64_t[]>(ec ? 0 : size / sizeof(uint64_t));
  const std::span words(file.get(), ec ? 0 : size / sizeof(uint64_t));
  at.frame.resize(rt.frame_slots);
  if (ec || at.cycle < 0 || at.stmt < 0 || !read_progress(md, false, at) || at.iteration <= 0 || at.iteration > at.cycle
      || member(md, "words").GetUint64() != words.size() || member(md, "slots").GetUint64() != rt.frame_slots || instances.Size() != rt.inst_duts.size()
      || !read_words(dir / "state.bin", words.data(), words.size()) || !read_words(dir / "frame.bin", at.frame.data(), at.frame.size())) {
    return std::unexpected("is damaged");
  }
  at.first = {};
  at.failed_period = -1;
  at.reported.clear();
  at.undefined_errors = 0;
  if (!at.frame.empty()) {
    at.frame[0] = 0;
  }

  at.state.assign(rt.state_words, 0);
  using Name = std::pair<int, std::string_view>;
  std::vector<std::map<Name, const Field*>> given(rt.inst_duts.size());
  for (size_t i = 0; i < rt.inst_duts.size(); ++i) {
    const auto& stem = member(instances[static_cast<rapidjson::SizeType>(i)], "stem");
    const auto& base = member(instances[static_cast<rapidjson::SizeType>(i)], "base");
    const auto was = stem.IsString() ? livehd::sim::read_dut(dir, stem.GetString()) : std::unexpected("");
    if (!was || !base.IsUint64() || base.GetUint64() > words.size() || was->words > words.size() - base.GetUint64()) {
      return std::unexpected("is damaged");
    }
    std::map<Name, const Field*> before;
    for (const auto& f : was->fields) {
      before.emplace(Name{f.kind, f.name}, &f);
    }
    for (const auto& f : rt.inst_duts[i]->fields) {
      const auto it = before.find({f.kind, f.name});
      const bool same = f.kind != Field::output && it != before.end() && !f.pruned && !it->second->pruned && f.bits == it->second->bits
                        && f.entries == it->second->entries && f.sign == it->second->sign;
      start.fields.push_back({i, &f, same});
      if (same) {
        std::ranges::copy(words.subspan(base.GetUint64() + it->second->word, field_words(f)), words_of(rt, i, f, at.state).begin());
        given[i].emplace(Name{f.kind, f.name}, &f);
      }
    }
  }
  at.last_step.emplace();
  for (const auto& v : last_step.GetArray()) {
    if (!v.IsArray() || v.Size() < 4 || !v[0].IsUint64() || v[0].GetUint64() >= given.size() || !v[1].IsString() || !v[2].IsInt()) {
      return std::unexpected("is damaged");
    }
    const auto& fields = given[v[0].GetUint64()];
    const auto it = fields.find({
        v[2].GetInt(), {v[1].GetString(), v[1].GetStringLength()}
    });
    if (it == fields.end()) {
      continue;
    }
    std::vector<uint64_t> value;
    for (rapidjson::SizeType w = 3; w < v.Size(); ++w) {
      if (v[w].IsUint64()) {
        value.push_back(v[w].GetUint64());
      }
    }
    if (value.size() != field_words(*it->second)) {
      return std::unexpected("is damaged");
    }
    at.last_step->insert_or_assign({v[0].GetUint64(), it->second}, std::move(value));
  }
  return start;
}

std::span<const uint64_t> stepped_words(const Checkpoint& at, const Start_field& f) {
  if (at.last_step) {
    if (const auto it = at.last_step->find({f.inst, f.field}); it != at.last_step->end()) {
      return it->second;
    }
  }
  return {};
}

bool same_value(const Rt_ctx& rt, const Start_field& f, const Checkpoint& a, const Checkpoint& b) {
  return f.field->kind == Field::output
         || (std::ranges::equal(words_of(rt, f.inst, *f.field, a.state), words_of(rt, f.inst, *f.field, b.state))
             && (!a.last_step || std::ranges::equal(stepped_words(a, f), stepped_words(b, f))));
}

bool fill_start(const Rt_ctx& rt, Start& start, const Checkpoint& known) {
  auto& at = start.at;
  bool changed = false;
  for (const auto& f : start.fields) {
    if (f.given || same_value(rt, f, at, known)) {
      continue;
    }
    changed = true;
    std::ranges::copy(words_of(rt, f.inst, *f.field, known.state), words_of(rt, f.inst, *f.field, at.state).begin());
    if (const auto words = stepped_words(known, f); words.empty()) {
      at.last_step->erase({f.inst, f.field});
    } else {
      at.last_step->insert_or_assign({f.inst, f.field}, std::vector(words.begin(), words.end()));
    }
  }
  return changed;
}

void settle_start(const Rt_ctx& rt, Step_values last_step, std::vector<uint64_t>& state) {
  const auto exchange = [&] {
    for (auto& [key, words] : last_step) {
      std::ranges::swap_ranges(words, words_of(rt, key.first, *key.second, state));
    }
  };
  const auto each_instance = [&](const std::vector<Settle>& call) {
    for (size_t i = 0; i < call.size(); ++i) {
      call[i](state.data() + rt.inst_bases[i]);
    }
  };
  exchange();
  each_instance(rt.mark);
  each_instance(rt.settle);
  exchange();
  each_instance(rt.mark);
}

struct Segment {
  Start start;
  std::vector<uint64_t> settled;
  Checkpoint end;
  int64_t to = 0, loop_budget = 0;
  bool ran = false, informed = false;
  int64_t fails = 0, cycle = -1, period = 0, stop_period = kNoStop, failed_period = -1;
  Fail_info first;
  std::string out, plusarg_err;
  std::vector<Site_report> sites;
  std::vector<uint64_t> resolved;
  std::vector<std::string> pool;
  std::set<std::string> consumed;
  std::exception_ptr error;
};

void checkpoint_cb(prp_tb::Rt* base, uint64_t* state, int64_t cycle, int64_t stmt);

void run_segment(const Rt_ctx& original, const std::vector<int64_t>& args, Test_fn run, Segment& s, bool front) {
  try {
    auto rt = original;
    auto state = front ? std::move(s.start.at.state) : s.start.at.state;
    auto frame = s.start.at.frame;
    s.resolved.assign(args.size(), 0);
    s.end = {};
    s.first = {};
    s.out.clear();
    s.sites.clear();
    s.consumed.clear();
    s.error = nullptr;
    rt.first = &s.first;
    rt.consumed = &s.consumed;
    rt.resolved_params = s.resolved.data();
    rt.segment_out = &s.out;
    rt.segment_sites = &s.sites;
    rt.segment_end = &s.end;
    rt.frame = frame.data();
    rt.checkpoint = checkpoint_cb;
    rt.step_done = step_done_cb;
    rt.plusarg_err.clear();
    start_at(rt, s.start.at);
    rt.armed = rt.ckpt_left = s.to - s.start.at.iteration;
    if (!front) {
      rt.loop_budget = s.loop_budget;
      settle_start(rt, *s.start.at.last_step, state);
      s.settled = scalar_words(rt, state.data());
    }
    s.fails = run(&rt, state.data(), args.data());
    s.end.state = std::move(state);
    s.cycle = rt.cycle;
    s.period = rt.period;
    s.stop_period = rt.stop_period;
    s.failed_period = rt.failed_period;
    s.pool = rt.pool.values();
    s.plusarg_err = std::move(rt.plusarg_err);
    s.ran = front || s.end.iteration >= 0 || rt.loop_budget >= 0;
  } catch (...) {
    s.error = std::current_exception();
    s.ran = front;
  }
}

enum class Match { same, missing, differs };

Match match(const Rt_ctx& rt, const Checkpoint& reached, const Segment& s, std::string& where) {
  const auto& fields = s.start.fields;
  const auto& at = s.start.at;
  const bool test_same = reached.last_step
                         && std::tie(reached.iteration, reached.cycle, reached.stmt, reached.tick_index, reached.period, reached.pool)
                                == std::tie(at.iteration, at.cycle, at.stmt, at.tick_index, at.period, at.pool)
                         && std::ranges::equal(reached.frame | std::views::drop(1), at.frame | std::views::drop(1));
  for (const auto& f : fields) {
    if (f.given && !same_value(rt, f, reached, at)) {
      where = rt.inst_names[f.inst] + "." + f.field->name;
      return Match::differs;
    }
  }
  if (!test_same) {
    where = "the test's own variables";
    return Match::differs;
  }
  const bool filled_same = std::ranges::all_of(fields, [&](const Start_field& f) { return f.given || same_value(rt, f, reached, at); });
  return filled_same && (!s.ran || s.settled == scalar_words(rt, reached.state.data())) ? Match::same : Match::missing;
}

struct Restart_report {
  size_t checkpoints = 0, same = 0;
  int64_t cycle = -1;
  std::string where;
};

void take_results(Rt_ctx& rt, const Segment& s) {
  if (s.error) {
    std::rethrow_exception(s.error);
  }
  std::fwrite(s.out.data(), 1, s.out.size(), stdout);
  for (const auto& site : s.sites) {
    if (rt.reported.insert({site.what, site.where}).second) {
      std::fwrite(site.text.data(), 1, site.text.size(), stderr);
      rt.undefined_errors += site.fatal ? 1 : 0;
    }
  }
  if (!rt.first->has) {
    *rt.first = s.first;
  }
  if (rt.plusarg_err.empty()) {
    rt.plusarg_err = s.plusarg_err;
  }
  rt.consumed->insert(s.consumed.begin(), s.consumed.end());
  rt.note_checked(s.end.state);
  rt.pool.restore(s.pool);
  rt.cycle = s.cycle;
  rt.period = s.period;
  rt.stop_period = s.stop_period;
  if (rt.failed_period < 0) {
    rt.failed_period = s.failed_period;
  }
}

void save_checkpoint(Rt_ctx& rt, const Checkpoint& at) {
  const auto dir = rt.test_dir + "/c" + std::to_string(at.cycle);
  std::error_code ec;
  fs::create_directories(rt.test_dir, ec);
  if (!write_checkpoint_files(rt, dir, at.state.data(), at)) {
    std::fprintf(stderr, "lhd sim: checkpoint write failed in %s\n", dir.c_str());
  }
  rt.wrote_checkpoint = true;
}

int64_t run_from_checkpoints(Rt_ctx& rt, const std::string& dir, Checkpoint power_on, const std::vector<int64_t>& args, std::vector<uint64_t>& resolved,
                             Test_fn run, size_t jobs, Restart_report& report) {
  const auto saved = list_checkpoints(dir);
  std::deque<Segment> line(1);
  line.front().start.at = std::move(power_on);
  size_t next = 0;
  int64_t stride = 0, rate = 0;
  std::string refused;
  const auto load = [&] {
    while (next < saved.size()) {
      const auto& [cycle, path] = saved[next++];
      auto start = read_start(rt, path);
      if (!start) {
        refused = std::format("c{} {}", cycle, start.error());
      } else if (auto& last = line.back(); start->at.iteration > last.start.at.iteration) {
        last.to = start->at.iteration;
        last.loop_budget = start->at.period - last.start.at.period + start->at.cycle - last.start.at.cycle;
        const auto iterations = last.to - last.start.at.iteration;
        stride = std::max(stride, iterations);
        rate = std::max(rate, last.loop_budget / iterations + 1);
        line.emplace_back().start = std::move(*start);
        report.checkpoints = saved.size();
        return true;
      }
    }
    return false;
  };
  int64_t fails = 0;
  bool ahead = true;
  while (true) {
    while (line.size() <= jobs && load()) {
    }
    if (report.checkpoints == 0) {
      std::fprintf(stderr, "lhd sim: no checkpoint in %s can start this run%s; running from cycle 0\n", dir.c_str(),
                   refused.empty() ? "" : std::format(" ({})", refused).c_str());
      auto& state = line.front().start.at.state;
      const auto failures = run(&rt, state.data(), args.data());
      rt.note_checked(state);
      return failures;
    }
    if (line.size() <= jobs) {
      auto& last = line.back();
      const auto iterations = rt.ckpt.every > 0 ? rt.ckpt.every : std::max<int64_t>(stride, poll_period(rt.ckpt));
      last.to = last.start.at.iteration + iterations;
      last.loop_budget = rate * iterations;
    }
    {
      std::vector<std::jthread> threads;
      const auto active = ahead ? std::min(jobs, line.size()) : 1;
      for (size_t i = 1; i <= active && i < line.size(); ++i) {
        auto& s = line[i];
        s.informed = line[i - 1].end.iteration == s.start.at.iteration;
        if (fill_start(rt, s.start, s.informed ? line[i - 1].end : line.front().start.at)) {
          s.ran = false;
        }
      }
      try {
        for (size_t i = 1; i < active; ++i) {
          if (!line[i].ran) {
            threads.emplace_back([&, i] { run_segment(rt, args, run, line[i], false); });
          }
        }
      } catch (const std::exception&) {
        ahead = false;
      }
      run_segment(rt, args, run, line.front(), true);
    }
    while (line.front().ran) {
      auto s = std::move(line.front());
      line.pop_front();
      take_results(rt, s);
      if (s.start.at.iteration == 0) {
        resolved = s.resolved;
      }
      fails += s.fails;
      auto& here = s.end;
      if (here.iteration < 0) {
        if (!line.empty() && report.cycle < 0 && s.stop_period != prp_tb::kStopped) {
          report.cycle = s.cycle + 1;
          report.where = "the length of the test";
        }
        return fails;
      }
      here.failed_period = rt.failed_period;
      if (rt.ckpt.enabled && here.last_step) {
        here.frame[0] = fails;
        save_checkpoint(rt, here);
        if (next == saved.size()) {
          reap_checkpoint(rt);
        }
      }
      here.frame[0] = 0;
      if (line.empty()) {
        line.emplace_back().start.at = std::move(here);
        break;
      }
      auto& following = line.front();
      std::string where;
      const auto found = match(rt, here, following, where);
      ahead = found == Match::same || (ahead && found == Match::missing && !following.informed);
      if (found != Match::differs) {
        ++report.same;
      } else if (report.cycle < 0) {
        report.cycle = here.cycle;
        report.where = where;
      }
      // A failure stops the run in the next segment, which did not know of it when it ran ahead.
      if (found == Match::same && following.ran && (here.failed_period < 0 || rt.stop_after_fail < 0)) {
        continue;
      }
      following.start.at = std::move(here);
      following.ran = false;
    }
  }
}

void checkpoint_cb(prp_tb::Rt* base, uint64_t* state, int64_t cycle, int64_t stmt) {
  auto* rt = static_cast<Rt_ctx*>(base);
  if (rt->iteration >= 0) {
    rt->iteration += rt->armed;
  }
  rt->armed = rt->ckpt_left = poll_period(rt->ckpt);
  if (rt->segment_end != nullptr) {
    *rt->segment_end = checkpoint_here(*rt, state, cycle, stmt);
    rt->loop_budget = -1;
    return;
  }
  if (!rt->ckpt.enabled) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (rt->ckpt.every > 0) {
    if (cycle == 0) {
      return;
    }
  } else if (std::chrono::duration<double>(now - rt->last_ckpt).count() < rt->interval) {
    return;
  }
  if (rt->step_done != nullptr && rt->step_cycle != cycle - 1) {
    rt->armed = 1;
    rt->ckpt_left = 0;
    return;
  }
  reap_checkpoint(*rt);
  const std::string dir = rt->test_dir + "/c" + std::to_string(cycle);
  std::error_code ec;
  std::filesystem::create_directories(rt->test_dir, ec);
  rt->wrote_checkpoint = true;
  sim_event("fork_request", cycle);
  const pid_t pid = ::fork();
  if (pid == 0) {  // the child owns a copy-on-write snapshot: the parent keeps simulating
    ::_exit(write_checkpoint_files(*rt, dir, state, checkpoint_here(*rt, state, cycle, stmt)) ? 0 : 1);
  }
  if (pid < 0) {
    sim_event("sync", cycle);
    if (!write_checkpoint_files(*rt, dir, state, checkpoint_here(*rt, state, cycle, stmt))) {
      std::fprintf(stderr, "lhd sim: checkpoint write failed in %s\n", dir.c_str());
    }
  } else {
    rt->child = pid;
    sim_event("forked", cycle, pid);
  }
  const double cost = std::chrono::duration<double>(std::chrono::steady_clock::now() - now).count();
  rt->last_ckpt = std::chrono::steady_clock::now();
  rt->interval = std::max(rt->ckpt.min_secs, rt->ckpt.max_overhead > 0.0 ? cost / rt->ckpt.max_overhead : rt->ckpt.min_secs);
}

// ---- VCD sampling: one scope per instance, dotted field names as nested scopes, edge-aligned ----------
std::string vcd_value(const Field& f, const uint64_t* st) {
  std::string v;
  if (f.bits <= 1) {
    return (st[f.word] & 1) != 0 ? "1" : "0";
  }
  v.reserve(f.bits + 1);
  v.push_back('b');
  for (uint32_t b = f.bits; b-- > 0;) {
    v.push_back(((st[f.word + b / 64] >> (b % 64)) & 1) != 0 ? '1' : '0');
  }
  return v;
}

void vcd_begin(Vcd_out& v, const std::string& scope, const Dut& d) {
  v.out << "$date lhd sim $end\n$version lhd_simrt replay $end\n$timescale 1ns $end\n";
  v.out << "$scope module " << scope << " $end\n";
  size_t n = 0;
  v.clock_ids.clear();
  for (const auto& ck : d.clocks) {
    v.clock_ids.push_back(vcd_id(n));
    v.out << "$var wire 1 " << vcd_id(n++) << " " << ck << " $end\n";
  }
  if (d.clocks.empty()) {
    v.clock_ids.push_back(vcd_id(n));
    v.out << "$var wire 1 " << vcd_id(n++) << " clock $end\n";
  }
  // fields in name order so dotted names nest cleanly
  std::vector<size_t> order;
  for (size_t i = 0; i < d.fields.size(); ++i) {
    if (d.fields[i].kind != 3 && !d.fields[i].name.starts_with("__unknown")) {
      order.push_back(i);
    }
  }
  std::vector<std::string> open;
  for (const size_t i : order) {
    const auto& f = d.fields[i];
    std::vector<std::string> parts;
    for (size_t pos = 0;;) {
      const auto dot = f.name.find('.', pos);
      parts.push_back(f.name.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos));
      if (dot == std::string::npos) {
        break;
      }
      pos = dot + 1;
    }
    const std::string leaf = parts.back();
    parts.pop_back();
    size_t common = 0;
    while (common < open.size() && common < parts.size() && open[common] == parts[common]) {
      ++common;
    }
    while (open.size() > common) {
      v.out << "$upscope $end\n";
      open.pop_back();
    }
    for (size_t k = common; k < parts.size(); ++k) {
      v.out << "$scope module " << parts[k] << " $end\n";
      open.push_back(parts[k]);
    }
    const std::string id = vcd_id(n++);
    v.out << "$var wire " << std::max<uint32_t>(f.bits, 1) << " " << id << " " << leaf;
    if (f.bits > 1) {
      v.out << "[" << f.bits - 1 << ":0]";
    }
    v.out << " $end\n";
    v.vars.push_back({i, id});
  }
  while (!open.empty()) {
    v.out << "$upscope $end\n";
    open.pop_back();
  }
  v.out << "$upscope $end\n$enddefinitions $end\n";
  v.last.assign(v.vars.size(), "");
  v.started = true;
}

void vcd_sample(Vcd_out& v, const std::string& scope, const Dut& d, const uint64_t* st, uint64_t t) {
  const bool first = !v.started;
  if (first) {
    vcd_begin(v, scope, d);
  }
  // A period is 10 time units: the clock rises at t, the settled values are
  // recorded there, then the clock falls at t + 5.
  v.out << "#" << t << "\n";
  if (first) {
    v.out << "$dumpvars\n";
  }
  for (const auto& id : v.clock_ids) {
    v.out << "1" << id << "\n";
  }
  for (size_t k = 0; k < v.vars.size(); ++k) {
    const auto& f = d.fields[v.vars[k].field];
    auto val = vcd_value(f, st);
    if (val != v.last[k]) {
      v.out << val << (f.bits > 1 ? " " : "") << v.vars[k].id << "\n";
      v.last[k] = std::move(val);
    }
  }
  if (first) {
    v.out << "$end\n";
  }
  v.out << "#" << t + 5 << "\n";
  for (const auto& id : v.clock_ids) {
    v.out << "0" << id << "\n";
  }
}

std::string sample_hex(const Field& f, const uint64_t* state, int64_t index) {
  uint64_t offset = f.word * 64;
  if (index >= 0) {
    offset += Native_array_layout(f.bits, f.entries).bit_offset(static_cast<uint64_t>(index));
  }
  std::string hex((f.bits + 3) / 4, '0');
  for (size_t i = 0; i < hex.size(); ++i) {
    const uint64_t at = offset + i * 4;
    uint64_t digit = state[at / 64] >> (at % 64);
    if (at % 64 > 60 && i * 4 + 64 - at % 64 < f.bits) {
      digit |= state[at / 64 + 1] << (64 - at % 64);
    }
    const unsigned bits = std::min<unsigned>(4, f.bits - static_cast<unsigned>(i * 4));
    hex[hex.size() - i - 1] = "0123456789abcdef"[digit & ((1u << bits) - 1)];
  }
  return hex;
}

void trace_cb(prp_tb::Rt* base, uint64_t* state, uint32_t before) {
  auto& rt = *static_cast<Rt_ctx*>(base);
  auto& capture = *rt.capture;
  if (rt.cycle > capture.to) {
    rt.stop = 1;
    return;
  }
  if (rt.cycle < capture.from) {
    return;
  }
  const bool collect = (capture.reducer != nullptr || capture.samples != nullptr) && capture.observer->wants_sample(rt.cycle);
  if (before != 0) {
    if (collect) {
      if (capture.sample_cycle != rt.cycle) {
        capture.flush_row();
        capture.sample_cycle = rt.cycle;
      }
      // Observe pre-edge outputs on a private copy. Settle uses the just-poked
      // inputs, and its activity bookkeeping must not perturb the replay.
      for (size_t inst = 0; inst < capture.outputs.size(); ++inst) {
        if (capture.outputs[inst].empty()) {
          continue;
        }
        const auto* st = state + rt.inst_bases[inst];
        capture.scratch.assign(st, st + rt.inst_duts[inst]->words + 1);
        (*capture.settle)[inst](capture.scratch.data());
        for (const size_t col : capture.outputs[inst]) {
          const auto signal = capture.observer->columns()[col].signal;
          capture.row[col] = sample_hex(*(*capture.fields)[signal].field, capture.scratch.data(), -1);
        }
      }
    }
    return;
  }
  if (collect) {
    for (size_t i = 0; i < capture.row.size(); ++i) {
      const auto column = capture.observer->columns()[i];
      const auto f = (*capture.fields)[column.signal];
      if (f.field->kind != 1) {
        capture.row[i] = sample_hex(*f.field, state + rt.inst_bases[f.instance], column.index);
      }
    }
  }
  if (rt.cycle >= capture.vcd_from && rt.cycle <= capture.vcd_to) {
    for (size_t i = 0; i < capture.vcds.size(); ++i) {
      vcd_sample(capture.vcds[i], (*capture.scopes)[i], *rt.inst_duts[i], state + rt.inst_bases[i], static_cast<uint64_t>(rt.period) * 10);
    }
  }
}

// ---- arbitrary-width integers from 64-bit words (two's complement, `bits` wide) ----------------------
bool word_bit(const uint64_t* w, unsigned bit) { return ((w[bit / 64] >> (bit % 64)) & 1) != 0; }

using livehd::wide_decimal;

// A hole's text: `[width]` is the minimum digit count (zero padded), `s` groups digits with `_`.
std::string render_hole(const Print_seg& g, const uint64_t* w) {
  std::string digits;
  if (g.base == 'd') {
    std::string d = wide_decimal(w, g.bits);
    const bool neg = !d.empty() && d[0] == '-';
    digits = neg ? d.substr(1) : d;
    while (digits.size() < g.width) {
      digits.insert(digits.begin(), '0');
    }
    if (g.sep) {
      std::string grouped;
      for (size_t i = 0; i < digits.size(); ++i) {
        if (i != 0 && (digits.size() - i) % 3 == 0) {
          grouped += '_';
        }
        grouped += digits[i];
      }
      digits = grouped;
    }
    return neg ? "-" + digits : digits;
  }
  // hex / binary: the two's-complement bits of the value
  const unsigned per = g.base == 'b' ? 1 : g.base == 'o' ? 3 : 4;
  const char* set = g.base == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
  const unsigned nd = (g.bits + per - 1) / per;
  std::string all;
  for (unsigned d = nd; d-- > 0;) {
    unsigned val = 0;
    for (unsigned b = 0; b < per; ++b) {
      const unsigned bit = d * per + b;
      if (bit < g.bits && word_bit(w, bit)) {
        val |= 1u << b;
      }
    }
    all.push_back(set[val]);
  }
  const auto nz = all.find_first_not_of('0');
  digits = nz == std::string::npos ? "0" : all.substr(nz);
  while (digits.size() < g.width) {
    digits.insert(digits.begin(), '0');
  }
  if (g.sep) {
    std::string grouped;
    for (size_t i = 0; i < digits.size(); ++i) {
      if (i != 0 && (digits.size() - i) % 4 == 0) {
        grouped += '_';
      }
      grouped += digits[i];
    }
    digits = grouped;
  }
  return digits;
}

// A site's text: its literal segments and its holes rendered from the value words (`s`: an interned string).
std::string format_site(const Rt_ctx& rt, const Print_site& s, const uint64_t* words) {
  std::string line;
  size_t off = 0;
  for (const auto& g : s.segs) {
    if (!g.hole) {
      line += g.text;
      continue;
    }
    if (g.base == 's') {
      const auto id = static_cast<int64_t>(words[off]);
      line += id >= 1 && static_cast<size_t>(id) <= rt.pool.values().size() ? rt.pool.values()[static_cast<size_t>(id) - 1] : std::string{};
    } else {
      line += render_hole(g, words + off);
    }
    off += (g.bits + 63) / 64;
  }
  return line;
}

void print_text(const Rt_ctx& rt, const std::string& text) {
  if (rt.segment_out != nullptr) {
    *rt.segment_out += text;
  } else {
    std::fwrite(text.data(), 1, text.size(), stdout);
  }
}

void report_site(const Rt_ctx& rt, const Dut::Undefined& site, std::string text) {
  if (rt.segment_sites != nullptr) {
    rt.segment_sites->push_back({site.what, site.where, std::move(text), site.fatal});
  } else {
    std::fwrite(text.data(), 1, text.size(), stderr);
  }
}

void print_cb(prp_tb::Rt* base, uint32_t site, const uint64_t* words) {
  auto* rt = static_cast<Rt_ctx*>(base);
  if (rt->replaying) {
    return;
  }
  const auto& s = (*rt->prints)[site];
  std::string line = s.prefix + format_site(*rt, s, words);
  if (s.newline) {
    line += '\n';
  }
  print_text(*rt, line);
}

// A string value: formatted now, interned so equal text has an equal handle (a comparison is an integer compare).
int64_t str_cb(prp_tb::Rt* base, uint32_t site, const uint64_t* words) {
  auto* rt = static_cast<Rt_ctx*>(base);
  return rt->pool.intern(format_site(*rt, (*rt->strings)[site], words));
}

// `std.testplusarg` / `std.valueplusarg` (mode 0 presence, 1 integer, 2 string, 3 Bool): first occurrence of a `+key` wins,
// a bare `+key` carries no value, and the first problem is the test's error.
int64_t plusarg_cb(prp_tb::Rt* base, int64_t mode, int64_t key_handle, int64_t fallback, int64_t has_default) {
  auto* rt = static_cast<Rt_ctx*>(base);
  const auto& key = rt->pool.values()[static_cast<size_t>(key_handle - 1)];
  rt->consumed->insert(key);
  const auto it = rt->plus->find(key);
  if (mode == 0) {
    return it != rt->plus->end() ? 1 : 0;
  }
  const auto fail = [&](const std::string& why) -> int64_t {
    if (rt->plusarg_err.empty()) {
      rt->plusarg_err = why;
    }
    return 0;
  };
  const bool bare = rt->flags->contains(key);
  if (it == rt->plus->end()) {
    if (has_default == 0) {
      return fail("missing simulation argument +" + key + "=VALUE");
    }
    return fallback;  // an integer, or the interned default string
  }
  if (bare) {
    return mode == 3 ? 1 : fail("+" + key + " requires a value");
  }
  if (mode == 2) {
    return rt->pool.intern(it->second);
  }
  if (mode == 3) {
    if (it->second == "true" || it->second == "1") {
      return 1;
    }
    if (it->second == "false" || it->second == "0") {
      return 0;
    }
    return fail("+" + key + " expects true, false, 1 or 0");
  }
  const auto value = prp_tb::parse_integer(it->second);
  if (!value || !value->isSignedIntN(64)) {
    return fail("+" + key + " expects an integer, got '" + it->second + "'");
  }
  return value->getSExtValue();
}

void integer_plusarg_cb(prp_tb::Rt* base, int64_t key_handle, uint32_t bits, uint32_t flags, uint64_t* words) {
  auto* rt = static_cast<Rt_ctx*>(base);
  const auto fail = [&](std::string message) {
    if (rt->plusarg_err.empty()) {
      rt->plusarg_err = std::move(message);
    }
  };
  if (key_handle < 1 || static_cast<size_t>(key_handle) > rt->pool.values().size() || bits == 0 || bits > prp_tb::kMaxTbWidth) {
    fail("invalid typed simulation argument binding");
    return;
  }
  const auto& key = rt->pool.values()[static_cast<size_t>(key_handle - 1)];
  rt->consumed->insert(key);
  const auto it = rt->plus->find(key);
  if (it == rt->plus->end()) {
    if ((flags & prp_tb::kPlusargDefault) == 0) {
      fail("missing simulation argument +" + key + "=VALUE");
    }
    return;
  }
  if (rt->flags->contains(key)) {
    fail("+" + key + " requires a value");
    return;
  }
  const auto number = prp_tb::parse_integer(it->second);
  const bool is_signed = (flags & prp_tb::kPlusargSigned) != 0;
  if (!number || (is_signed ? !number->isSignedIntN(bits) : number->isNegative() || !number->isIntN(bits))) {
    fail(std::format("+{} expects an integer within {}{} range, got '{}'", key, is_signed ? 'S' : 'U', bits, it->second));
    return;
  }
  const auto value = is_signed ? number->sextOrTrunc(bits) : number->zextOrTrunc(bits);
  std::copy_n(value.getRawData(), value.getNumWords(), words);
}

// The memory-collision checks among the fatal sites (graph/node_util.hpp lgundef_memory_collision).
bool is_collision(std::string_view what) { return what.starts_with("memory collision"); }

// The assertions of the design among them (is_lgundef_assert): "<kind>", or "<kind>: <message>".
bool is_design_assert(std::string_view what) { return what.starts_with("assert") || what.starts_with("assume"); }

// An edge kernel flagged an undefined access in instance `inst`: report each site ONCE (what and where), then clear its
// word. The power-on settle runs no edge kernel, so the evaluation before the testbench drives anything never warns.
void undefined_cb(prp_tb::Rt* base, uint64_t* state, uint32_t inst) {
  auto* rt = static_cast<Rt_ctx*>(base);
  const auto& d = *rt->inst_duts[inst];
  uint64_t* st = state + rt->inst_bases[inst];
  if (d.undefined_any_word >= 0) {
    st[d.undefined_any_word] = 0;
  }
  auto* seen = inst < rt->inst_seen.size() && rt->inst_seen[inst].size() == d.undefined.size() ? rt->inst_seen[inst].data() : nullptr;
  for (size_t k = 0; k < d.undefined.size(); ++k) {
    const auto& u = d.undefined[k];
    if (st[u.word] == 0) {
      continue;
    }
    st[u.word] = 0;
    const bool assertion = is_design_assert(u.what);
    const bool on = assertion || rt->warn_undefined;  // no option turns an `assert` off
    if (u.fatal && on) {
      rt->failed_after(rt->period + 1);  // the step being taken is not counted yet
    }
    if (rt->replaying || !on || (seen != nullptr && seen[k] != 0)) {
      continue;
    }
    if (seen != nullptr) {
      seen[k] = 1;  // its pair is in `reported` after the insert below, whether new or not
    }
    if (!rt->reported.insert({u.what, u.where}).second) {
      continue;
    }
    char when[40] = "";
    if (rt->cycle >= 0) {
      std::snprintf(when, sizeof when, " (cycle %lld)", static_cast<long long>(rt->cycle));
    }
    const auto message = u.what.find(": ");
    if (assertion) {
      report_site(*rt, u,
                  std::format("lhd sim: error: {} failed at {}{}{}; later failures at this site are not reported\n", u.what.substr(0, message), u.where, when,
                              message == std::string::npos ? std::string{} : u.what.substr(message)));
    } else if (u.fatal) {
      // A value that may be invalid (`nil`) reached a commit point the compiler could not prove valid,
      // and it was invalid; or an `ordering="none"` memory was read at an address it was writing.
      report_site(*rt, u,
                  std::format("lhd sim: error: {} at {}{}: {}; later occurrences at this site are not reported (--set sim.warn_undefined=false "
                              "silences)\n",
                              u.what, u.where, when,
                              is_collision(u.what) ? "its ordering=\"none\" promises that this never happens" : "the committed value is invalid (nil)"));
    }
    if (u.fatal) {
      ++rt->undefined_errors;
      if (!rt->first->has) {
        rt->first->has = true;
        rt->first->cycle = rt->cycle;
        rt->first->cond = assertion ? u.what.substr(0, message) : u.what;
        rt->first->msg = assertion && message != std::string::npos ? u.what.substr(message + 2) : std::string{};
        rt->first->loc = u.where;
        // `where` is "file:line" (else module.value): the result JSON's
        // prp_file/line point at the site like an assert's.
        rt->first->file = u.where;
        rt->first->line = 0;
        if (const auto colon = u.where.rfind(':');
            colon != std::string::npos && colon + 1 < u.where.size()
            && std::all_of(u.where.begin() + static_cast<std::ptrdiff_t>(colon) + 1, u.where.end(), [](unsigned char ch) { return std::isdigit(ch) != 0; })) {
          rt->first->file = u.where.substr(0, colon);
          rt->first->line = std::atoi(u.where.c_str() + colon + 1);
        }
      }
      continue;
    }
    report_site(*rt, u,
                std::format("lhd sim: warning: {} at {}{}: the value is undefined; later occurrences at this site are not reported "
                            "(--set sim.warn_undefined=false silences)\n",
                            u.what, u.where, when));
  }
}

void assert_fail(prp_tb::Rt* base, uint32_t site, int64_t cycle, const uint64_t* lhs, const uint64_t* rhs) {
  auto* rt = static_cast<Rt_ctx*>(base);
  rt->failed_after(rt->period);
  if (rt->replaying) {
    return;
  }
  const auto& s = (*rt->sites)[site];
  const auto operand
      = [](const std::string& text, bool literal, const uint64_t* words, unsigned bits) { return literal ? text : text + "=" + wide_decimal(words, bits); };
  auto line = std::format("{}:assert fail: clock={}: ", s.loc, cycle);
  line += s.cmp ? std::format("{} {} {}", operand(s.lhs, s.lhs_lit, lhs, s.lhs_bits), s.op, operand(s.rhs, s.rhs_lit, rhs, s.rhs_bits))
                : std::format("condition `{}` is false", s.cond);
  if (!s.msg.empty()) {
    line += std::format("  [{}]", s.msg);
  }
  print_text(*rt, line + "\n");
  if (!rt->first->has) {
    rt->first->has = true;
    rt->first->cycle = cycle;
    rt->first->cond = s.cond;
    rt->first->file = rt->file;
    rt->first->line = s.line;
    rt->first->msg = s.msg;
    rt->first->loc = s.loc;
  }
}

// The value of a `?` literal for this run: known bits, each `?` bit drawn from (seed, the literal's key) alone --
// never from a shared stream, so which literal is touched first cannot change another's value -- or 0 under
// sim.unknown_zero. Called once per site per test start.
void unknown_cb(prp_tb::Rt* base, uint32_t site, uint64_t* out) {
  auto* rt = static_cast<Rt_ctx*>(base);
  const auto& u = (*rt->unknowns)[site];
  const size_t n = (u.bits + 63) / 64;
  for (size_t w = 0; w < n; ++w) {
    out[w] = u.known[w];
  }
  if (!rt->unknown_zero) {
    uint64_t s = rt->seed ^ (u.key * 0x9E3779B97F4A7C15ULL);
    for (unsigned bit = 0; bit < u.bits; ++bit) {
      if (!word_bit(u.mask.data(), bit)) {
        continue;
      }
      s += 0x9E3779B97F4A7C15ULL;
      uint64_t r = s;
      r = (r ^ (r >> 30)) * 0xBF58476D1CE4E5B9ULL;
      r = (r ^ (r >> 27)) * 0x94D049BB133111EBULL;
      r ^= r >> 31;
      if ((r & 1) != 0) {
        out[bit / 64] |= uint64_t{1} << (bit % 64);
      }
    }
  }
  // a signed literal's last word is sign-extended
  if (u.sign && u.bits % 64 != 0 && word_bit(out, u.bits - 1)) {
    out[n - 1] |= ~((uint64_t{1} << (u.bits % 64)) - 1);
  }
}

struct Replay_config {
  obs::Request request;
  std::string vcd_out, results, debug_json, query_json;
  int64_t vcd_from = 0, vcd_to = -1;
  unsigned jobs = 1;
  bool requested() const { return request.list_signals || !request.probe.empty() || !request.break_when.empty() || !request.query.empty() || !vcd_out.empty(); }
};

struct Signal_catalog {
  obs::Catalog catalog;
  std::vector<Observed_field> fields;
  std::vector<std::string> scopes;
};

Signal_catalog make_catalog(const std::string& name, const rapidjson::Value& test, const std::map<std::string, Dut>& duts) {
  Signal_catalog out;
  out.catalog.test = name;
  out.catalog.clock = "clock";
  std::set<std::string> names;
  size_t inst = 0;
  for (const auto& in : test["instances"].GetArray()) {
    const auto& dut = duts.at(in["stem"].GetString());
    const std::string scope = in["var"].GetString();
    out.scopes.push_back(scope);
    // Keep register names when an output and a register have the same name.
    for (const int kind : {2, 0, 1, 3}) {
      for (const auto& f : dut.fields) {
        if (f.kind != kind || f.bits == 0 || f.name.starts_with("__unknown")) {
          continue;
        }
        const auto full = scope + "." + f.name;
        if (!names.insert(full).second) {
          continue;
        }
        const auto alias = kind == 0 ? scope + ".__in." + f.name : std::string{};
        std::string type = kind == 0 ? "input" : kind == 1 ? "output" : kind == 2 ? "flop" : "memory";
        out.catalog.sigs.push_back({full, alias, std::move(type), f.bits, f.bits, kind == 3 ? static_cast<long>(f.entries) : -1, f.sign});
        out.fields.push_back({&f, inst});
      }
    }
    ++inst;
  }
  return out;
}

void write_replay_json(const std::string& path, const std::string& json) {
  if (!path.empty() && !json.empty()) {
    std::ofstream out(path);
    out << json << '\n';
    out.close();
    if (!out) {
      throw std::runtime_error("could not write " + path);
    }
  }
}

void publish_observation(const Replay_config& config, const obs::Observer& observer) {
  write_replay_json(config.debug_json, observer.debug_json());
  write_replay_json(config.query_json, observer.query_json());
  if (const auto summary = observer.break_summary(); !summary.empty()) {
    std::printf("%s\n", summary.c_str());
  }
}

struct Replay_run {
  int64_t last = std::numeric_limits<int64_t>::max();
  int64_t failure = -1;
};

Replay_run replay_run(const std::string& results, const std::string& test) {
  if (results.empty()) {
    return {};
  }
  rapidjson::Document d;
  d.Parse(slurp(results).c_str());
  if (d.IsArray()) {
    for (const auto& t : d.GetArray()) {
      if (t["test"].GetString() == test) {
        return {t["sim_cycles"].GetInt64() - 1, t.HasMember("cycle") ? t["cycle"].GetInt64() : -1};
      }
    }
  }
  throw std::runtime_error("no recorded simulation result for " + test);
}

struct Replay_interval {
  const Checkpoint* checkpoint = nullptr;
  int64_t from, to;
};

std::vector<Replay_interval> replay_intervals(const std::vector<Checkpoint>& checkpoints, const std::vector<obs::Range>& wants, int64_t last) {
  std::vector<Replay_interval> intervals;
  const auto add = [&](const Checkpoint* checkpoint, int64_t lo, int64_t hi) {
    int64_t from = -1, to = -1;
    for (const auto& range : wants) {
      const int64_t start = std::max(lo, range.from);
      const int64_t end = std::min(hi, range.to);
      if (start <= end) {
        from = from < 0 ? start : std::min(from, start);
        to = std::max(to, end);
      }
    }
    if (from >= 0) {
      intervals.push_back({checkpoint, from, to});
    }
  };
  const Checkpoint* prev = nullptr;
  for (const auto& next : checkpoints) {
    if (next.cycle > last) {
      break;
    }
    add(prev, prev == nullptr ? 0 : prev->cycle, next.cycle - 1);
    prev = &next;
  }
  add(prev, prev == nullptr ? 0 : prev->cycle, last);
  return intervals;
}

struct Replay_directory {
  fs::path path;
  Replay_directory() {
    const auto spec = (fs::temp_directory_path() / "lhd_replay_XXXXXX").string();
    std::vector<char> buf(spec.c_str(), spec.c_str() + spec.size() + 1);
    if (::mkdtemp(buf.data()) == nullptr) {
      throw std::runtime_error("could not create a temporary replay directory");
    }
    path = buf.data();
  }
  ~Replay_directory() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

// Every segment starts with a full sample. Keep the first header and dumpvars,
// then omit re-stating values that already hold at the next checkpoint boundary.
struct Vcd_merge {
  fs::path path;
  fs::path temporary;
  std::ofstream out;
  std::map<std::string, std::string> values;
  bool header = false;
  Vcd_merge(const fs::path& target, std::string_view suffix) : path(target), temporary(target.string() + "." + std::string(suffix)), out(temporary) {
    if (!out) {
      throw std::runtime_error("could not open " + temporary.string());
    }
  }
  ~Vcd_merge() {
    std::error_code ec;
    fs::remove(temporary, ec);
  }

  void append(const fs::path& part) {
    std::ifstream in(part);
    if (!in) {
      throw std::runtime_error("could not read " + part.string());
    }
    bool definitions = true;
    const bool first = !header;
    for (std::string line; std::getline(in, line);) {
      if (definitions) {
        if (first) {
          out << line << '\n';
        }
        if (line == "$enddefinitions $end") {
          definitions = false;
          header = true;
        }
      } else if (line.starts_with('#') || line.starts_with('$')) {
        if (first || !line.starts_with('$')) {
          out << line << '\n';
        }
      } else {
        const auto split = line.starts_with('b') ? line.find(' ') + 1 : 1;
        auto& value = values[line.substr(split)];
        if (value != line) {
          out << line << '\n';
          value = std::move(line);
        }
      }
    }
    if (!in.eof()) {
      throw std::runtime_error("could not read " + part.string());
    }
  }

  void finish() {
    out.close();
    if (!out) {
      throw std::runtime_error("could not write " + path.string());
    }
    fs::rename(temporary, path);
  }
};

void run_replay(const Replay_config& config, const Signal_catalog& catalog, const Rt_ctx& original, const std::vector<uint64_t>& initial_state,
                const std::vector<int64_t>& args, const std::vector<Settle>& settle, Test_fn run) {
  const auto recorded = replay_run(config.results, catalog.catalog.test);
  obs::Observer observer(catalog.catalog, config.request, recorded.failure, original.seed);
  auto wants = observer.ranges();
  if (!config.vcd_out.empty()) {
    wants.push_back({config.vcd_from, config.vcd_to < 0 ? std::numeric_limits<int64_t>::max() : config.vcd_to});
  }
  if (wants.empty()) {
    publish_observation(config, observer);
    return;
  }
  std::string error;
  const int64_t last_wanted = std::min(recorded.last, std::ranges::max(wants, {}, &obs::Range::to).to);
  const auto checkpoints = last_wanted < 0 ? std::vector<Checkpoint>{} : compatible_checkpoints(original, last_wanted, false, false, error);
  const auto intervals = replay_intervals(checkpoints, wants, last_wanted);
  const Replay_directory scratch;
  std::vector<std::unique_ptr<Vcd_merge>> vcd;
  if (!config.vcd_out.empty()) {
    const fs::path output(config.vcd_out);
    for (const auto& scope : catalog.scopes) {
      const auto path = catalog.scopes.size() == 1 ? output : output.parent_path() / (output.stem().string() + "." + scope + ".vcd");
      vcd.push_back(std::make_unique<Vcd_merge>(path, scratch.path.filename().string()));
    }
  }
  const auto prefix = [&](size_t i) { return (scratch.path / std::to_string(i)).string(); };
  struct Replayed {
    int64_t start = -1;
    int64_t cycles = 0;
    std::exception_ptr error;
  };
  const auto replay_interval = [&](size_t index, Replayed& result, obs::Observer* reducer) {
    try {
      const auto& interval = intervals[index];
      sim_event("start", index, interval.from, interval.to);
      auto rt = original;
      std::vector<uint64_t> resolved(args.size());
      rt.resolved_params = resolved.data();
      rt.replaying = true;
      rt.ckpt.enabled = false;
      rt.ckpt_left = int64_t{1} << 60;
      std::set<std::string> consumed;
      rt.consumed = &consumed;
      std::vector<uint64_t> state;
      std::vector<int64_t> frame(rt.frame_slots + 1, 0);
      rt.frame = frame.data();
      if (interval.checkpoint != nullptr) {
        state.resize(rt.state_words);
        if (!restore_checkpoint(rt, *interval.checkpoint, state, frame)) {
          throw std::runtime_error("could not restore checkpoint " + interval.checkpoint->path.string());
        }
        result.start = interval.checkpoint->cycle;
      } else {
        state = initial_state;
      }

      Replay_capture capture;
      capture.observer = &observer;
      capture.fields = &catalog.fields;
      capture.settle = &settle;
      capture.scopes = &catalog.scopes;
      capture.from = interval.from;
      capture.to = interval.to;
      capture.vcd_from = config.vcd_from;
      capture.vcd_to = config.vcd_to < 0 ? interval.to : config.vcd_to;
      capture.row.resize(observer.columns().size());
      capture.outputs.resize(catalog.scopes.size());
      for (size_t c = 0; c < observer.columns().size(); ++c) {
        const auto field = catalog.fields[observer.columns()[c].signal];
        if (field.field->kind == 1) {
          capture.outputs[field.instance].push_back(c);
        }
      }
      const auto stem = prefix(index);
      std::ofstream samples;
      if (!observer.columns().empty() && reducer != nullptr) {
        capture.reducer = reducer;
      } else if (!observer.columns().empty()) {
        samples.open(stem + ".samples");
        if (!samples) {
          throw std::runtime_error("could not write replay samples");
        }
        capture.samples = &samples;
      }
      capture.vcds.resize(vcd.size());
      for (size_t i = 0; i < vcd.size(); ++i) {
        auto& out = capture.vcds[i].out;
        out.open(stem + "." + std::to_string(i) + ".vcd");
        if (!out) {
          throw std::runtime_error("could not write a VCD segment");
        }
      }
      rt.capture = &capture;
      const auto initial_period = rt.period;
      run(&rt, state.data(), args.data());
      result.cycles = std::max<int64_t>(0, std::min(rt.cycle, interval.to) - std::max<int64_t>(0, result.start) + 1);
      if (rt.period != initial_period) {
        capture.flush_row();
      }
      if (samples.is_open()) {
        samples.close();
        if (!samples) {
          throw std::runtime_error("could not write replay samples");
        }
      }
      for (auto& part : capture.vcds) {
        part.out.close();
        if (!part.out) {
          throw std::runtime_error("could not write a VCD segment");
        }
      }
      if (!rt.plusarg_err.empty()) {
        throw std::runtime_error(rt.plusarg_err);
      }
      sim_event("finish", index, std::max<int64_t>(0, result.start), result.cycles);
    } catch (...) {
      result.error = std::current_exception();
    }
  };

  // Replay with private state and frame storage. Consume completed segments in
  // cycle order so changes and edge predicates see exactly one neighbor across
  // each boundary, and retire segment files as each batch is merged.
  const size_t jobs = std::max<size_t>(1, config.jobs);
  sim_event("plan", intervals.size(), jobs);
  for (size_t start = 0; start < intervals.size(); start += jobs) {
    const size_t count = std::min(jobs, intervals.size() - start);
    std::vector<Replayed> results(count);
    {
      std::vector<std::jthread> workers;
      for (size_t i = 1; i < count; ++i) {
        workers.emplace_back([&, i] { replay_interval(start + i, results[i], nullptr); });
      }
      replay_interval(start, results[0], &observer);
    }
    for (size_t i = 0; i < count; ++i) {
      if (results[i].error) {
        std::rethrow_exception(results[i].error);
      }
      observer.replayed(results[i].start, results[i].cycles);
      const auto stem = prefix(start + i);
      if (i != 0 && !observer.columns().empty()) {
        const fs::path file = stem + ".samples";
        std::ifstream in(file);
        observer.read_samples(in);
        fs::remove(file);
      }
      for (size_t j = 0; j < vcd.size(); ++j) {
        const fs::path file = stem + "." + std::to_string(j) + ".vcd";
        vcd[j]->append(file);
        fs::remove(file);
      }
      sim_event("merge", start + i, std::max<int64_t>(0, results[i].start), results[i].cycles);
    }
  }
  for (auto& out : vcd) {
    out->finish();
  }
  publish_observation(config, observer);
  sim_event("observed", intervals.size());
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: lhd_simrt SIMDIR [driver args]\n");
    return 2;
  }
  const std::string simdir = argv[1];
  std::vector<std::string> only;
  std::string result_json;
  bool list_tests = false, init_zero = false, unknown_zero = false, warn_undefined = true, use_profile = false;
  int64_t stop_after_fail = kStopAfterFail;
  uint64_t seed = 1;
  Ckpt_cfg ckpt;
  long restart_cycle = -1;
  std::string restore_from, restart_from;
  Replay_config replay;
  bool check_observation = false;
  std::map<std::string, std::string> plus;
  std::set<std::string> plus_flags;     // keys whose first occurrence was bare (`+verbose`)
  std::vector<std::string> arg_tokens;  // every `+...` as given: order, duplicates, bare flags, empty values
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    const auto next = [&]() -> std::string { return i + 1 < argc ? std::string(argv[++i]) : std::string{}; };
    if (a == "--list-tests") {
      list_tests = true;
    } else if (a == "--test") {
      only.push_back(next());
    } else if (a == "--seed") {
      seed = std::strtoull(next().c_str(), nullptr, 0);
    } else if (a == "--init-zero") {
      init_zero = true;
    } else if (a == "--result-json") {
      result_json = next();
    } else if (a == "--set") {
      const auto kv = next();
      if (kv == "sim.unknown_zero=true") {
        unknown_zero = true;
      } else if (kv == "sim.warn_undefined=false") {
        warn_undefined = false;
      } else if (constexpr std::string_view stop = "sim.stop_after_fail="; kv.starts_with(stop)) {
        const auto cycles = kv.substr(stop.size());
        stop_after_fail = cycles == "none" ? -1 : std::strtoll(cycles.c_str(), nullptr, 10);
      } else if (kv == "sim.tune.profile=on") {
        use_profile = true;
      } else if (kv == "sim.init_zero=true") {
        init_zero = true;
      }
    } else if (a == "--no-checkpoint") {
      ckpt.enabled = false;
      ckpt.dir.clear();
    } else if (a == "--ckpt-dir") {
      ckpt.dir = next();
      ckpt.enabled = !ckpt.dir.empty();
    } else if (a == "--checkpoint-min-secs") {
      ckpt.min_secs = std::strtod(next().c_str(), nullptr);
    } else if (a == "--checkpoint-max") {
      ckpt.max = std::strtol(next().c_str(), nullptr, 10);
    } else if (a == "--checkpoint-max-overhead") {
      ckpt.max_overhead = std::strtod(next().c_str(), nullptr);
    } else if (a == "--checkpoint-every") {
      ckpt.every = std::strtol(next().c_str(), nullptr, 10);
    } else if (a == "--restart-cycle") {
      restart_cycle = std::strtol(next().c_str(), nullptr, 10);
    } else if (a == "--restore-from") {
      restore_from = next();
    } else if (a == "--restart-from") {
      restart_from = next();
    } else if (a == "--vcd-out") {
      replay.vcd_out = next();
    } else if (a == "--vcd-from") {
      replay.vcd_from = std::strtoll(next().c_str(), nullptr, 10);
    } else if (a == "--vcd-to") {
      replay.vcd_to = std::strtoll(next().c_str(), nullptr, 10);
    } else if (a == "--debug-json") {
      replay.debug_json = next();
    } else if (a == "--query-json") {
      replay.query_json = next();
    } else if (a == "--query-file") {
      const auto path = next();
      replay.request.query = slurp(path);
      if (replay.request.query.empty()) {
        std::fprintf(stderr, "lhd sim: could not read a query request from %s\n", path.c_str());
        return 2;
      }
    } else if (a == "--probe") {
      replay.request.probe = next();
    } else if (a == "--probe-from") {
      replay.request.probe_from = std::strtol(next().c_str(), nullptr, 10);
    } else if (a == "--probe-to") {
      replay.request.probe_to = std::strtol(next().c_str(), nullptr, 10);
    } else if (a == "--break-when") {
      replay.request.break_when = next();
    } else if (a == "--list-signals") {
      replay.request.list_signals = true;
    } else if (a == "--check-observation") {
      check_observation = true;
    } else if (a == "--replay-results") {
      replay.results = next();
    } else if (a == "--jobs") {
      replay.jobs = static_cast<unsigned>(std::strtoul(next().c_str(), nullptr, 10));
    } else if (a.starts_with("+") || (a.starts_with("--") && a.find('=') != std::string::npos)) {
      // `+name[=value]`, or the old spelling `--name=value`
      if (a.starts_with("--")) {
        a = "+" + a.substr(2);
      }
      const auto eq = a.find('=');
      const auto key = a.substr(1, eq == std::string::npos ? std::string::npos : eq - 1);
      if (key.empty()) {
        std::fprintf(stderr, "lhd sim: expected +name[=value]\n");
        return 2;
      }
      arg_tokens.push_back(a);
      if (plus.emplace(key, eq == std::string::npos ? "" : a.substr(eq + 1)).second && eq == std::string::npos) {
        plus_flags.insert(key);
      }
    }
  }

  if ((restart_cycle >= 0) + !restore_from.empty() + !restart_from.empty() + replay.requested() > 1) {
    std::fprintf(stderr, "lhd sim: --restart-cycle, --restore-from, --restart-from and observation options cannot be combined\n");
    return 2;
  }

  const auto manifest_text = slurp(simdir + "/" + prp_tb::kManifest);
  rapidjson::Document man;
  man.Parse(manifest_text.c_str());
  if (man.HasParseError() || !man.IsObject() || !man.HasMember("duts") || !man["duts"].IsArray() || !man.HasMember("tests") || !man["tests"].IsArray()) {
    std::fprintf(stderr, "lhd sim: %s/%s is missing or unreadable (run the setup first)\n", simdir.c_str(), prp_tb::kManifest);
    return 2;
  }
  const auto version = man.FindMember("schema_version");
  if (version != man.MemberEnd() && !version->value.IsUint()) {
    std::fprintf(stderr, "lhd sim: invalid schema_version in %s/%s\n", simdir.c_str(), prp_tb::kManifest);
    return 2;
  }
  const unsigned schema = version == man.MemberEnd() ? 0 : version->value.GetUint();
  if (list_tests) {
    std::string j = "{\"file\":\"" + escape(man["file"].GetString()) + "\",\"tests\":[";
    bool first = true;
    for (const auto& t : man["tests"].GetArray()) {
      j += std::string(first ? "" : ",") + "{\"name\":\"" + escape(t["name"].GetString()) + "\",\"params\":[";
      first = false;
      bool pf = true;
      for (const auto& p : t["params"].GetArray()) {
        j += std::string(pf ? "" : ",") + "{\"name\":\"" + escape(p["name"].GetString()) + "\",\"required\":" + (p["required"].GetBool() ? "true" : "false");
        if (!p["required"].GetBool()) {
          j += ",\"default\":\"" + escape(p["default"].GetString()) + "\"";
        }
        j += "}";
        pf = false;
      }
      j += "]}";
    }
    std::printf("%s]}\n", j.c_str());
    return 0;
  }

  if (schema < prp_tb::kRestartSchema && !(restore_from.empty() && restart_from.empty())) {
    std::fprintf(stderr, "lhd sim: --restore-from and --restart-from need a current simulation setup; rerun the setup\n");
    return 2;
  }
  const bool legacy = schema < 2;
  const bool nullable_checkpoint = schema >= prp_tb::kNullableCheckpointSchema;
  uint64_t design_hash = fnv1a64(manifest_text);

  // DUT descriptors and the one JIT dylib.
  std::map<std::string, Dut> duts;
  for (const auto& s : man["duts"].GetArray()) {
    if (!s.IsString()) {
      std::fprintf(stderr, "lhd sim: invalid DUT entry in %s/%s\n", simdir.c_str(), prp_tb::kManifest);
      return 2;
    }
    const std::string stem(s.GetString(), s.GetStringLength());
    auto dut = livehd::sim::read_dut(simdir, stem);
    if (!dut) {
      std::fprintf(stderr, "lhd sim: %s\n", dut.error().c_str());
      return 2;
    }
    duts.emplace(stem, std::move(*dut));
  }
  std::optional<Signal_catalog> observation;
  if (replay.requested()) {
    const rapidjson::Value* test = nullptr;
    for (const auto& t : man["tests"].GetArray()) {
      if (!only.empty() && std::find(only.begin(), only.end(), t["name"].GetString()) == only.end()) {
        continue;
      }
      if (test != nullptr) {
        std::fprintf(stderr, "lhd sim: observation needs a single test; select one by name\n");
        return 2;
      }
      test = &t;
    }
    if (test == nullptr) {
      std::fprintf(stderr, "lhd sim: no test matched the observation request\n");
      return 2;
    }
    observation = make_catalog((*test)["name"].GetString(), *test, duts);
    try {
      const auto recorded = replay_run(replay.results, observation->catalog.test);
      const obs::Observer observer(observation->catalog, replay.request, recorded.failure, seed);
      if (check_observation) {
        return 0;
      }
      if (observer.ranges().empty() && replay.vcd_out.empty()) {
        publish_observation(replay, observer);
        return 0;
      }
    } catch (const std::exception& e) {
      std::fprintf(stderr, "lhd sim: %s\n", e.what());
      return 2;
    }
    if (legacy || !fs::exists(fs::path(simdir) / prp_tb::kTraceObject)) {
      std::fprintf(stderr, "lhd sim: observation needs the current trace object; rerun setup with the observation options\n");
      return 2;
    }
  }
  livehd::sim::Native_objects objects;
  std::string error;
  const bool hash_design = !legacy && !ckpt.dir.empty();
  std::vector<std::pair<std::string, std::string>> descriptors;
  if (hash_design) {
    design_hash = fnv1a64(slurp(simdir + "/" + prp_tb::kObject), design_hash);
  }
  for (const auto& [stem, d] : duts) {
    if (hash_design) {
      descriptors.emplace_back(stem + ".dut.json", slurp(simdir + "/" + stem + ".dut.json"));
      design_hash = fnv1a64(descriptors.back().second, design_hash);
      // Preserve the descriptor order in checkpoint IDs even when JIT placement uses a different order.
      for (const auto& o : d.objects) {
        design_hash = fnv1a64(slurp(simdir + "/" + o), design_hash);
      }
    }
    auto load_order = d.objects;
    std::ranges::stable_sort(load_order, natural_less);
    for (const auto& o : load_order) {
      if (!objects.load(simdir + "/" + o, error)) {
        std::fprintf(stderr, "lhd sim: %s\n", error.c_str());
        return 1;
      }
    }
    // The JIT places an object when its first symbol is looked up: look the kernels up in the order the step calls
    // them, so that one cycle walks the code upward instead of jumping across the whole address space.
    // When a profile from an earlier run (`eval_kernels.txt`) is present, place hot kernels first (in call order)
    // and cold/never-called kernels last so hot code packs tightly into consecutive pages.
    std::map<std::string, uint64_t> profile_calls;
    // Only with --set sim.tune.profile=on (lhd passes it when a --workdir holds the profile).
    if (const auto prof = use_profile ? livehd::file_utils::read_file(simdir + "/eval_kernels.txt") : std::nullopt; prof && !prof->empty()) {
      std::istringstream pin(*prof);
      std::string pline;
      while (std::getline(pin, pline)) {
        std::istringstream ls(pline);
        std::string tname, iname, kname;
        uint64_t calls = 0;
        if (ls >> tname >> iname >> kname >> calls) {
          profile_calls[kname] += calls;
        }
      }
    }
    std::ofstream kernel_map;
    if (livehd::debug::env<"LHD_SIM_KERNEL_MAP">() != nullptr) {
      kernel_map.open(simdir + "/kernel_addrs.txt", std::ios::app);
    }
    const auto lookup_kernel = [&](const std::string& fname) {
      std::string e2;
      auto fn = objects.lookup(fname, e2);
      if (kernel_map.is_open()) {
        kernel_map << std::hex << reinterpret_cast<uintptr_t>(fn) << std::dec << "\t" << fname << "\n";
      }
    };
    if (profile_calls.empty()) {
      for (const auto& fname : d.kernel_names()) {
        if (!fname.starts_with('<')) {
          lookup_kernel(fname);
        }
      }
    } else {
      for (int tier = 0; tier < 3; ++tier) {
        for (const auto& fname : d.kernel_names()) {
          if (fname.starts_with('<')) {
            continue;
          }
          const auto it = profile_calls.find(fname);
          const uint64_t c = it == profile_calls.end() ? 0 : it->second;
          const int kt = c >= 1000 ? 0 : (c > 0 ? 1 : 2);
          if (kt == tier) {
            lookup_kernel(fname);
          }
        }
      }
    }
  }
  if (!objects.load(simdir + "/" + (observation ? prp_tb::kTraceObject : prp_tb::kObject), error)) {
    std::fprintf(stderr, "lhd sim: %s\n", error.c_str());
    return 1;
  }

  std::string rj = "[";
  bool rj_first = true;
  std::string kernel_profile;
  long fail_tests = 0;
  std::set<std::string> consumed;
  for (const auto& t : man["tests"].GetArray()) {
    const std::string name = t["name"].GetString();
    if (!only.empty() && std::find(only.begin(), only.end(), name) == only.end()) {
      continue;
    }
    String_pool parameter_strings;
    std::string err;
    // parameters
    std::string args_id;  // supplied tokens (length framed) + resolved parameters
    for (const auto& token : arg_tokens) {
      args_id += std::to_string(token.size()) + ":" + token;
    }
    args_id += ";defaults:";
    std::vector<int64_t> args;
    std::vector<std::string> displayed;
    for (const auto& p : t["params"].GetArray()) {
      const std::string pname = p["name"].GetString();
      const std::string type = p["type"].GetString();
      const bool is_str = p.HasMember("string") && p["string"].GetBool();
      const bool is_bool = type == "Bool";
      const bool dyn = p.HasMember("dynamic") && p["dynamic"].GetBool() && !p["required"].GetBool();
      const bool typed_int = type.size() > 1 && (type[0] == 'U' || type[0] == 'S') && type.find_first_not_of("0123456789", 1) == std::string::npos;
      const bool is_unsigned = typed_int && type[0] == 'U';
      // Version 2 objects take one value word even for wider declarations.
      const unsigned width = p.HasMember("bits") ? p["bits"].GetUint() : 64;
      if (width == 0 || width > prp_tb::kMaxTbWidth) {
        err = "invalid test parameter width for " + pname;
        break;
      }
      const auto it = plus.find(pname);
      const bool supplied = it != plus.end();
      const bool bare = supplied && plus_flags.contains(pname);
      std::string shown = supplied ? it->second : p["default"].GetString();
      llvm::APInt value(64, 0);
      if (supplied) {
        consumed.insert(pname);
      }
      if (!supplied && p["required"].GetBool()) {
        err = "test parameter '" + pname + "' is required: pass +" + pname + "=VALUE";
        break;
      }
      if (bare && !is_bool) {
        err = "+" + pname + " requires a value";
        break;
      }
      if (!supplied && dyn) {
        // The compiled test evaluates this expression using the previous bindings.
      } else if (is_str) {
        if (!supplied) {
          if (p.HasMember("string_default") && p["string_default"].IsString()) {
            shown.assign(p["string_default"].GetString(), p["string_default"].GetStringLength());
          } else if (shown.size() >= 2) {
            shown = shown.substr(1, shown.size() - 2);  // older object/manifest
          }
        }
        value = parameter_strings.intern(shown);
      } else if (is_bool) {
        if (bare) {
          shown = "true";
        }
        if (shown == "true" || shown == "1") {
          value = 1;
        } else if (shown != "false" && shown != "0") {
          err = "+" + pname + " expects true, false, 1 or 0";
          break;
        }
      } else {
        auto integer = prp_tb::parse_integer(shown);
        if (!integer) {
          err = "+" + pname + " expects an integer, got '" + shown + "'";
          break;
        }
        const unsigned range = typed_int ? static_cast<unsigned>(std::strtoul(type.c_str() + 1, nullptr, 10)) : width;
        if (is_unsigned ? integer->isNegative() || !integer->isIntN(range) : !integer->isSignedIntN(range)) {
          err = "+" + pname + " is outside " + (type.empty() ? "signed " + std::to_string(width) + "-bit" : type) + " range";
          break;
        }
        if (!p.HasMember("bits") && !(is_unsigned ? integer->isIntN(64) : integer->isSignedIntN(64))) {
          err = "+" + pname + " requires rerunning simulation setup for wide arguments";
          break;
        }
        value = std::move(*integer);
      }
      const auto words = (width + 63) / 64;
      value = value.sextOrTrunc(words * 64);
      args.insert(args.end(), value.getRawData(), value.getRawData() + words);
      args.push_back(supplied);
      args_id += std::to_string(pname.size()) + ":" + pname + std::to_string(shown.size()) + ":" + shown;
      displayed.push_back(std::move(shown));
    }

    long fails = -1;
    long invalid_reads = 0, collisions = 0;  // the checks of the design itself that failed (part of `fails`)
    Fail_info first;
    std::string eval_json, restart_json;
    uint64_t sim_cycles = 0;
    const auto t0 = std::chrono::steady_clock::now();
    if (err.empty()) {
      // state: each instance's words end to end, powered on and settled
      std::vector<uint64_t> state(t["state_words"].GetUint64() + 1, 0);
      std::vector<int64_t> frame(t["frame_words"].GetUint64() + 1, 0);
      std::vector<Settle> settle_functions, mark_functions;
      for (const auto& in : t["instances"].GetArray()) {
        const auto& d = duts.at(in["stem"].GetString());
        auto* base = state.data() + in["base"].GetUint64();
        try {
          power_on(base, d, init_zero, unknown_zero, seed);
          livehd::sim::run_sv_initial(d.sim_init, arg_tokens, consumed, observation.has_value());
        } catch (const std::exception& ex) {
          err = ex.what();  // e.g. `readmem: <file>: cannot open image`
          break;
        }
        std::string e1;
        std::string sym;
        for (const char c : d.stem) {
          sym += std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_';
        }
        auto dirty = objects.lookup("sim_dirty_" + sym, e1);
        auto settle = objects.lookup("sim_settle_" + sym, e1);
        if (dirty == nullptr || settle == nullptr) {
          err = e1;
          break;
        }
        mark_functions.push_back(reinterpret_cast<Settle>(reinterpret_cast<void*>(dirty)));
        mark_functions.back()(base);
        settle_functions.push_back(reinterpret_cast<Settle>(reinterpret_cast<void*>(settle)));
        settle_functions.back()(base);
      }
      if (err.empty()) {
        std::vector<Site> sites;
        for (const auto& a : t["asserts"].GetArray()) {
          Site s;
          s.line = a["line"].GetInt();
          s.loc = a["loc"].GetString();
          s.cond = a["cond"].GetString();
          s.lhs = a["lhs"].GetString();
          s.op = a["op"].GetString();
          s.rhs = a["rhs"].GetString();
          s.msg = a["msg"].GetString();
          s.cmp = a["cmp"].GetBool();
          s.lhs_lit = a["lhs_lit"].GetBool();
          s.rhs_lit = a["rhs_lit"].GetBool();
          s.lhs_bits = a["lhs_bits"].GetUint();
          s.rhs_bits = a["rhs_bits"].GetUint();
          sites.push_back(std::move(s));
        }
        std::vector<Print_site> prints;
        for (const auto& a : t["prints"].GetArray()) {
          Print_site ps;
          ps.prefix = a["prefix"].GetString();
          ps.newline = a["newline"].GetBool();
          ps.segs = read_segments(a);
          prints.push_back(std::move(ps));
        }
        std::vector<Print_site> strings;
        for (const auto& a : t["strings"].GetArray()) {
          Print_site ps;
          ps.segs = read_segments(a);
          strings.push_back(std::move(ps));
        }
        std::vector<Unknown_site> unknowns;
        for (const auto& a : t["unknowns"].GetArray()) {
          Unknown_site u;
          u.bits = a["bits"].GetUint();
          u.sign = a["sign"].GetBool();
          u.key = a["key"].GetUint64();
          const auto words = [](const std::string& csv) {
            std::vector<uint64_t> out;
            for (size_t pos = 0; pos <= csv.size();) {
              const auto comma = csv.find(',', pos);
              out.push_back(std::strtoull(csv.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos).c_str(), nullptr, 16));
              if (comma == std::string::npos) {
                break;
              }
              pos = comma + 1;
            }
            return out;
          };
          u.known = words(a["known"].GetString());
          u.mask = words(a["mask"].GetString());
          u.known.resize((u.bits + 63) / 64 + 1, 0);
          u.mask.resize((u.bits + 63) / 64 + 1, 0);
          unknowns.push_back(std::move(u));
        }
        std::string e2;
        auto fn = objects.lookup(t["symbol"].GetString(), e2);
        if (fn == nullptr) {
          err = e2;
        } else {
          Rt_ctx rt{};
          rt.first = &first;
          rt.legacy = legacy;
          rt.assert_fail = assert_fail;
          rt.print = print_cb;
          rt.unknown = unknown_cb;
          rt.str = str_cb;
          rt.undefined = undefined_cb;
          rt.plusarg = plusarg_cb;
          rt.integer_plusarg = integer_plusarg_cb;
          rt.pool = std::move(parameter_strings);
          rt.plus = &plus;
          rt.flags = &plus_flags;
          rt.consumed = &consumed;
          rt.args_id = args_id;
          rt.warn_undefined = warn_undefined;
          rt.stop_after_fail = stop_after_fail;
          rt.strings = &strings;
          rt.unknowns = &unknowns;
          rt.seed = seed;
          rt.unknown_zero = unknown_zero;
          rt.trace = trace_cb;
          rt.prints = &prints;
          rt.user = nullptr;
          rt.cycle = -1;
          rt.resume = -1;
          rt.resume_stmt = -1;
          rt.stop = 0;
          rt.loop_budget = std::numeric_limits<int64_t>::max();
          rt.stop_period = kNoStop;
          rt.failed_period = -1;
          rt.frame = frame.data();
          // checkpoints: <dir>/<test>/c<cycle>/{state.bin,frame.bin,meta.json,complete}
          rt.ckpt = ckpt;
          rt.ckpt.enabled = ckpt.enabled && !observation;
          // Older objects assume a callable poll even when checkpointing is disabled.
          rt.checkpoint = rt.ckpt.enabled || !nullable_checkpoint ? checkpoint_cb : nullptr;
          std::string safe;
          for (const char c : name) {
            safe += std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_';
          }
          rt.test_dir = ckpt.dir + "/" + safe;
          rt.state_words = state.size();
          rt.frame_slots = t["frame_words"].GetUint64();
          rt.interval = ckpt.min_secs;
          uint64_t run_hash = design_hash;
          if (hash_design) {
            run_hash = fnv1a64(name, run_hash);
            run_hash = fnv1a64({reinterpret_cast<const char*>(state.data()), state.size() * sizeof(uint64_t)}, run_hash);
            run_hash = fnv1a64(std::to_string(seed) + (init_zero ? ":init0" : ":init") + (unknown_zero ? ":x0" : ":x"), run_hash);
          }
          rt.design_id = std::to_string(run_hash);
          rt.ckpt_left = rt.ckpt.enabled ? poll_period(ckpt) : (int64_t{1} << 60);
          rt.armed = rt.ckpt_left;
          rt.step_done = schema >= prp_tb::kRestartSchema && rt.ckpt.enabled ? step_done_cb : nullptr;
          rt.descriptors = &descriptors;
          rt.mark = mark_functions;
          rt.settle = settle_functions;
          if (t.HasMember("code")) {
            rt.test_id = std::format(R"({{"name":"{}","testbench":"{}","seed":{},"init_zero":{},"unknown_zero":{}}})", escape(name), t["code"].GetString(),
                                     seed, init_zero, unknown_zero);
          }
          for (const auto& in : t["instances"].GetArray()) {
            rt.inst_duts.push_back(&duts.at(in["stem"].GetString()));
            rt.inst_bases.push_back(in["base"].GetUint64());
            rt.inst_names.emplace_back(in["var"].GetString());
            rt.inst_seen.emplace_back(rt.inst_duts.back()->undefined.size(), uint8_t{0});
            rt.inst_checked.push_back(0);
          }
          if (restart_cycle >= 0) {
            const auto checkpoints = compatible_checkpoints(rt, restart_cycle, legacy, true, err);
            if (!checkpoints.empty()) {
              const auto& best = checkpoints.back();
              if (restore_checkpoint(rt, best, state, frame)) {
                sim_event("restore", best.cycle, restart_cycle);
                std::fprintf(stderr, "lhd sim: restarted from checkpoint cycle %lld (target %ld)\n", static_cast<long long>(best.cycle), restart_cycle);
              } else {
                err = "could not restore checkpoint " + best.path.string();
              }
            } else if (err.empty()) {
              sim_event("restore", 0, restart_cycle);
              std::fprintf(stderr, "lhd sim: no compatible checkpoint <= %ld; replaying from cycle 0\n", restart_cycle);
            }
          }
          if (!restart_from.empty() && t["instances"].Size() > 0 && t["instances"][0].HasMember("eval_word")) {
            err = "--restart-from cannot count evaluations";
          }
          if (!restore_from.empty()) {
            if (auto start = read_start(rt, restore_from); !start) {
              err = std::format("the checkpoint {} {}", restore_from, start.error());
            } else {
              Checkpoint power_on{.tick_index = 0};
              power_on.state = state;
              fill_start(rt, *start, power_on);
              state = std::move(start->at.state);
              settle_start(rt, *start->at.last_step, state);
              std::ranges::copy(start->at.frame, frame.begin());
              start_at(rt, start->at);
              rt.design_id += "+restored";
              std::fprintf(stderr,
                           "lhd sim: warning: started at cycle %lld from %s: nothing shows that this design gets to that state, so the results may be "
                           "wrong (lhd sim --restart-from goes from cycle 0)\n",
                           static_cast<long long>(start->at.cycle), restore_from.c_str());
            }
          }
          rt.sites = &sites;
          rt.file = man["file"].GetString();
          auto run = reinterpret_cast<Test_fn>(reinterpret_cast<void*>(fn));
          if (observation) {
            try {
              run_replay(replay, *observation, rt, state, args, settle_functions, run);
              return 0;
            } catch (const std::exception& e) {
              std::fprintf(stderr, "lhd sim: %s\n", e.what());
              return 2;
            }
          }
          if (err.empty()) {
            std::vector<uint64_t> resolved(args.size());
            rt.resolved_params = resolved.data();
            if (restart_from.empty()) {
              fails = run(&rt, state.data(), args.data());
              rt.note_checked(state);
            } else {
              Checkpoint power_on{.tick_index = 0};
              power_on.iteration = 0;
              power_on.pool = rt.pool.values();
              power_on.state = std::move(state);
              power_on.frame = frame;
              Restart_report report;
              const auto folder = restart_from + "/" + safe;
              fails = run_from_checkpoints(rt, folder, std::move(power_on), args, resolved, run, std::max(1U, replay.jobs), report);
              std::string difference;
              restart_json = std::format(",\"restart\":{{\"checkpoints\":{},\"same\":{}", report.checkpoints, report.same);
              if (report.cycle >= 0) {
                difference = std::format("; first difference at cycle {} in {}", report.cycle, report.where);
                restart_json += std::format(",\"cycle\":{},\"signal\":\"{}\"", report.cycle, escape(report.where));
              }
              restart_json += "}";
              if (report.checkpoints > 0) {
                std::fprintf(stderr, "lhd sim: %zu of %zu checkpoints in %s agree with this run%s\n", report.same, report.checkpoints, folder.c_str(),
                             difference.c_str());
              }
            }
            if (fails >= 0 && rt.undefined_errors > 0) {
              collisions = std::ranges::count_if(rt.reported, [](const auto& site) { return is_collision(site.first); });
              const auto asserts = std::ranges::count_if(rt.reported, [](const auto& site) { return is_design_assert(site.first); });
              invalid_reads = static_cast<long>(rt.undefined_errors) - collisions - asserts;
              fails += static_cast<long>(rt.undefined_errors);  // each fails the test
            }
            for (size_t i = 0; i < rt.inst_duts.size() && rt.period > 0; ++i) {
              const auto& dut = *rt.inst_duts[i];
              if (dut.checks_on_word >= 0 && rt.inst_checked[i] == 0) {
                std::fprintf(stderr, "lhd sim: warning: %s: `%s` was in reset in every cycle, so its asserts were not checked\n", name.c_str(),
                             dut.module.c_str());
              }
            }
            if (rt.stop_period == prp_tb::kStopped) {
              std::fprintf(stderr,
                           "lhd sim: %s stopped %lld cycles after its first failure (--set sim.stop_after_fail=N changes it, "
                           "none runs to the end)\n",
                           name.c_str(), static_cast<long long>(rt.period - rt.failed_period));
            }
            for (const auto& inst : t["instances"].GetArray()) {
              if (!inst.HasMember("eval_word")) {
                continue;
              }
              const auto word = inst["eval_word"].GetUint64();
              std::string_view instance = inst["var"].GetString();
              if (word > state.size() || state.size() - word < 2) {
                fails = -1;
                err = "invalid aggregate profiling layout on instance '" + std::string(instance) + "'";
                break;
              }
              const auto attempted = state[word];
              const auto executed = state[word + 1];
              if (inst.HasMember("eval_kernel_count")) {
                const auto& dut = duts.at(inst["stem"].GetString());
                const auto count = inst["eval_kernel_count"].GetUint64();
                const auto kernel_names = dut.kernel_names();
                if (count != kernel_names.size() || count > (state.size() - word - 2) / 2) {
                  fails = -1;
                  err = "invalid per-kernel profiling layout on instance '" + std::string(instance) + "'";
                  break;
                }
                std::set<std::string_view> seen;
                size_t slot = 0;
                for (const auto& kernel : kernel_names) {
                  if (seen.insert(kernel).second) {
                    kernel_profile += std::format("{}\t{}\t{}\t{}\t{}\n", name, instance, kernel, state[word + 2 + 2 * slot], state[word + 3 + 2 * slot]);
                    ++slot;
                  }
                }
              }
              const auto skipped = attempted - executed;
              std::print("sim eval {}.{} attempted={} executed={} skipped={}\n", name, instance, attempted, executed, skipped);
              if (!eval_json.empty()) {
                eval_json += ",";
              }
              eval_json += std::format("{{\"instance\":\"{}\",\"attempted\":{},\"executed\":{},\"skipped\":{}}}", escape(std::string(instance)), attempted,
                                       executed, skipped);
            }
            size_t offset = 0;
            for (const auto& p : t["params"].GetArray()) {
              if (!p.HasMember("bits")) {
                break;
              }  // older object
              const auto width = p["bits"].GetUint();
              const size_t words = (width + 63) / 64;
              if (p["dynamic"].GetBool() && !args[offset + words]) {
                auto& shown = displayed[&p - t["params"].Begin()];
                const auto* data = resolved.data() + offset;
                if (p["string"].GetBool()) {
                  if (*data > 0 && *data <= rt.pool.values().size()) {
                    shown = rt.pool.values()[*data - 1];
                  }
                } else if (std::string_view(p["type"].GetString()) == "Bool") {
                  shown = *data ? "true" : "false";
                } else {
                  shown = livehd::wide_decimal(data, width);
                }
              }
              offset += words + 1;
            }
            if (!rt.plusarg_err.empty()) {
              fails = -1;
              err = rt.plusarg_err;
            }
          }
          sim_cycles = rt.cycle < 0 ? 0 : static_cast<uint64_t>(rt.cycle) + 1;
          reap_checkpoint(rt);
        }
      }
    }
    std::string params_json = "{";
    for (size_t i = 0; i < displayed.size(); ++i) {
      const auto& p = t["params"][static_cast<rapidjson::SizeType>(i)];
      params_json += std::string(i ? "," : "") + "\"" + escape(p["name"].GetString()) + "\":\"" + escape(displayed[i]) + "\"";
    }
    params_json += "}";
    std::string args_json = "[";
    for (size_t k = 0; k < arg_tokens.size(); ++k) {
      args_json += std::string(k ? "," : "") + "\"" + escape(arg_tokens[k]) + "\"";
    }
    args_json += "]";
    const auto sim_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    const char* status = fails < 0 ? "error" : (fails > 0 ? "fail" : "pass");
    if (fails < 0) {
      std::printf("FAIL %s (%s)\n", name.c_str(), err.c_str());
      ++fail_tests;
    } else if (fails > 0) {
      // An `assert` of the design counts as one of the test does; its other checks are counted apart.
      const auto asserts = fails - invalid_reads - collisions;
      std::string what = asserts > 0 ? std::format("{} assert(s) failed", asserts) : std::string{};
      for (const auto& [count, kind] : {
               std::pair{invalid_reads,     "invalid read(s)"},
               std::pair{   collisions, "memory collision(s)"}
      }) {
        if (count > 0) {
          what += std::format("{}{} {}", what.empty() ? "" : ", ", count, kind);
        }
      }
      if (first.has) {
        std::printf("FAIL %s (%s; first at %s clock=%ld)\n", name.c_str(), what.c_str(), first.loc.c_str(), static_cast<long>(first.cycle));
      } else {
        std::printf("FAIL %s (%s)\n", name.c_str(), what.c_str());
      }
      ++fail_tests;
    } else {
      std::printf("PASS %s\n", name.c_str());
    }
    if (!result_json.empty()) {
      rj += rj_first ? "" : ",";
      rj_first = false;
      rj += "{\"test\":\"" + escape(name) + "\",\"status\":\"" + status + "\",\"arguments\":" + args_json + ",\"parameters\":" + params_json;
      if (fails < 0) {
        rj += ",\"error\":\"" + escape(err) + "\"";
      } else if (fails > 0 && first.has) {
        rj += ",\"cycle\":" + std::to_string(first.cycle) + ",\"failing_assert\":\"" + escape(first.cond) + "\",\"prp_file\":\"" + escape(first.file)
              + "\",\"line\":" + std::to_string(first.line);
        if (invalid_reads > 0) {
          rj += ",\"invalid_reads\":" + std::to_string(invalid_reads);
        }
        if (collisions > 0) {
          rj += ",\"memory_collisions\":" + std::to_string(collisions);
        }
        if (!first.msg.empty()) {
          rj += ",\"msg\":\"" + escape(first.msg) + "\"";
        }
      }
      if (!eval_json.empty()) {
        rj += ",\"evaluations\":[" + eval_json + "]";
      }
      rj += restart_json + ",\"sim_cycles\":" + std::to_string(sim_cycles) + ",\"sim_ns\":" + std::to_string(sim_ns) + "}";
    }
    std::fflush(stdout);
  }
  if (!kernel_profile.empty()) {
    std::ofstream(simdir + "/eval_kernels.txt") << kernel_profile;
  }
  for (const auto& [k, v] : plus) {
    if (!consumed.contains(k)) {
      std::fprintf(stderr, "lhd sim: warning: +%s=%s matches no test parameter\n", k.c_str(), v.c_str());
    }
  }
  if (!result_json.empty()) {
    std::ofstream out(result_json, std::ios::trunc);
    out << rj << "]\n";
  }
  if (observation) {
    std::fprintf(stderr, "lhd sim: the selected test could not be initialized for replay\n");
    return 2;
  }
  return fail_tests == 0 ? 0 : 1;
}
