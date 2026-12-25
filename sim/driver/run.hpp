// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::sim {

struct Run_request {
  std::string runtime;
  std::string file;
  std::string simdir;
  std::string workdir;
  std::string test;
  std::string seed;
  std::vector<std::string> plusargs;
  bool init_zero = false;
  bool unknown_zero = false;
  bool use_profile = false;
  bool pretty = false;
  std::string warn_undefined, stop_after_fail;

  std::string ckpt_dir, ckpt_min_secs, ckpt_max, ckpt_max_overhead, ckpt_every;
  long restart_cycle = -1;
  std::string restart_from;

  bool list_signals = false;
  std::string probe;
  long probe_from = -1;
  long probe_to = -1;
  std::string break_when;
  std::string query;

  std::string vcd_dir;
  bool vcd_on = false;
  bool vcd_on_fail = false;
  long vcd_from = -1;
  long vcd_to = -1;
  long vcd_fail_window = 0;
  unsigned jobs = 1;
};

enum class Run_status { passed, usage_error, assertion_failed };

struct Run_result {
  Run_status status = Run_status::passed;
  bool image_used = false;
  std::string message;
  std::string output;
  std::string tests_json, debug_json, query_json;
  std::vector<std::string> verdicts;
};

// The command can time each subprocess phase with its normal tracing policy.
using Run_phase = std::function<void(std::string_view, const std::function<void()>&)>;
Run_result run(const Run_request& request, const Run_phase& with_phase);

}  // namespace livehd::sim
