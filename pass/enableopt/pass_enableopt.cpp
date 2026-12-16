// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pass_enableopt.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <thread>
#include <vector>

#include "clock_gate.hpp"
#include "enableopt.hpp"
#include "worker_pool.hpp"  // livehd::run_workers (big-stack workers)

static Pass_plugin sample("pass_enableopt", Pass_enableopt::setup);

void Pass_enableopt::setup() {
  Eprp_method m1("pass.enableopt", "state-context enable optimization", &Pass_enableopt::optimize);

  register_pass(m1);
  Eprp_method fills("pass.enableopt.fills", "resolve register X arms after folding", &Pass_enableopt::translate_fills);
  fills.add_label_optional(
      "optional_gates",
      "register X arms: off preserves X, keep shares optional gates, split separates words, bits separates unsigned lanes, bypass loads the known arm", "off");
  register_pass(fills);
}

Pass_enableopt::Pass_enableopt(const Eprp_var& var) : Pass("pass.enableopt", var) {}

void Pass_enableopt::optimize(Eprp_var& var) {
  Pass_enableopt pcp(var);

  // Each worker owns a graph body and all analysis is invocation-local.
  const auto hw = std::max<size_t>(1, std::thread::hardware_concurrency());
  const auto count = var.graphs.size();
  const auto workers = std::min({count, hw, size_t{16}});
  livehd::parallel_for_each(count, workers, [&] { return [&, cp = Enableopt{}](size_t i) mutable { cp.do_trans(var.graphs[i]); }; });
}

void Pass_enableopt::translate_fills(Eprp_var& var) {
  namespace cg = livehd::clock_gate;
  const auto value = var.get("optional_gates", "off");
  auto mode = cg::Fill_mode::Off;
  if (value == "keep") {
    mode = cg::Fill_mode::Keep;
  } else if (value == "split") {
    mode = cg::Fill_mode::Split;
  } else if (value == "bits") {
    mode = cg::Fill_mode::Bits;
  } else if (value == "bypass") {
    mode = cg::Fill_mode::Bypass;
  }
  livehd::parallel_for_each(var.graphs.size(), std::min<size_t>(var.graphs.size(), 16), [&] {
    return [&](size_t i) {
      if (var.graphs[i]) {
        cg::translate_fills(*var.graphs[i], mode);
      }
    };
  });
}
