// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// lhd --bench: a low-overhead recorder of where a run spends its time and memory, written as a Chrome trace-event
// JSON file (open it in https://ui.perfetto.dev or chrome://tracing) plus a text table of the phases.
//
// Two kinds of regions:
//   phase  a main step of a flow (one per Phase_timer / EPRP method). Recorded with its wall time, the CPU of the
//          whole process and of the children it waited for (so "threads" = CPU / wall says whether the step used
//          its jobs), the memory when it started and ended and the highest in between and, with hardware counters
//          on, instructions per cycle and miss rates. Written when it STARTS and when it ends, so the trace of a
//          run that was killed still shows the step it was in.
//   slice  an instrumented region inside a step (one unit, one graph, one worker), on the track of the thread that
//          ran it, with that thread's CPU time. Slices shorter than Config::min_slice_us are only counted.
//
// A sampler thread records the memory and the busy threads of the process over time (counter tracks), every 20 ms.
//
// Always compiled in. While no trace is being recorded an instrumented site costs one relaxed atomic load.
// Every thread that enters a region gets a track; tracks are reused once a thread has ended, so a pass that starts
// workers a thousand times still shows as many tracks as it ran threads at once.

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace livehd::bench {

namespace detail {
extern std::atomic<bool> recording;
struct Phase_open;
}  // namespace detail

inline bool on() noexcept { return detail::recording.load(std::memory_order_relaxed); }

struct Config {
  std::string path;     // the trace file
  std::string process;  // the label of this process, e.g. "lhd synth"
  // Fragment destination supplied by the process that owns the trace.
  std::string children_dir;
  bool fragment = false;
  bool hw = false;  // hardware counters per phase (instructions, cycles, misses where the host has them)
  unsigned min_slice_us = 100;
};

// Starts recording; the calling thread becomes the "main" track. False (and nothing recorded) when the trace file
// cannot be created or a trace is already being recorded. When requested, returns an owned directory for fragments.
bool start(const Config& config, std::string* children_dir = nullptr);

struct Report {
  std::string trace;    // empty when nothing was recorded
  std::string summary;  // the path of the text table (not written by a fragment)
  std::string table;    // the same text
};
// Stops recording, completes the trace file and writes the table next to it. jobs: the run's job ceiling
// (lhd.jobs), used to point at long steps that ran on one thread; 0 when unknown.
Report finish(unsigned jobs = 0);

// The recorder's clock, the time base of the trace (0 while nothing is recorded).
uint64_t now_ns() noexcept;
// A slice that already ended, on this thread's track: [start_ns, end_ns) of now_ns(). For a region whose edges the
// caller cannot wrap in a Scope, because a library times its own steps and reports their durations afterwards.
void slice(std::string_view category, std::string_view name, uint64_t start_ns, uint64_t end_ns) noexcept;

// The label for a worker thread started here: the innermost region open on this thread ("worker" when none),
// nullptr while nothing is recorded. The pointer stays valid for the process lifetime.
const char* worker_label() noexcept;

class Scope {
public:
  Scope() noexcept = default;
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
  ~Scope() {
    if (open_) [[unlikely]] {
      end();
    }
  }

  // No-ops while nothing is recorded, and when this scope is already open.
  void begin(std::string_view category, std::string_view name, std::string_view detail = {});
  void begin_phase(std::string_view name);
  // Must run on the thread that began it. Idempotent.
  void end() noexcept;

private:
  bool open_ = false;
  const char* category_ = nullptr;
  const char* name_ = nullptr;
  const char* parent_ = nullptr;  // the region this one is nested in
  detail::Phase_open* phase_ = nullptr;
  uint64_t generation_ = 0;
  uint64_t start_ns_ = 0;
  uint64_t thread_cpu0_ = 0;
  std::string detail_;
};

}  // namespace livehd::bench

#define LHD_BENCH_JOIN2(a, b) a##b
#define LHD_BENCH_JOIN(a, b)  LHD_BENCH_JOIN2(a, b)
// LHD_BENCH("pass", "upass.ssa") or LHD_BENCH("pass", "upass.ssa", unit_name): a slice for the rest of the block.
// The arguments are evaluated only while a trace is being recorded. A statement: use it at block scope.
#define LHD_BENCH(category, name, ...)                                                           \
  ::livehd::bench::Scope LHD_BENCH_JOIN(lhd_bench_scope_, __LINE__);                             \
  if (::livehd::bench::on()) [[unlikely]] {                                                      \
    LHD_BENCH_JOIN(lhd_bench_scope_, __LINE__).begin(category, name __VA_OPT__(, ) __VA_ARGS__); \
  }
