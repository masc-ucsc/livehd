// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "run.hpp"

#include <sys/wait.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>

#include "option_text.hpp"
#include "rapidjson/document.h"
#include "sim_driver_error.hpp"
#include "tb_abi.hpp"

namespace livehd::sim {

namespace fs = std::filesystem;
using str_tools::shell_quote;

namespace {
// The signal that ended a popen()ed command, or 0. A shell that exec()s its
// command leaves the signal in the wait status; one that forks reports it as
// exit status 128+N (the generated driver itself only exits 0, 1 or 2).
int terminating_signal(int status) {
  if (WIFSIGNALED(status)) {
    return WTERMSIG(status);
  }
  if (WIFEXITED(status) && WEXITSTATUS(status) > 128 && WEXITSTATUS(status) < 128 + NSIG) {
    return WEXITSTATUS(status) - 128;
  }
  return 0;
}

std::string signal_name(int signal) {
  switch (signal) {
    case SIGILL : return "SIGILL";
    case SIGSEGV: return "SIGSEGV";
    case SIGFPE : return "SIGFPE";
    case SIGBUS : return "SIGBUS";
    case SIGABRT: return "SIGABRT";
    case SIGTRAP: return "SIGTRAP";
    case SIGKILL: return "SIGKILL";
    case SIGTERM: return "SIGTERM";
    case SIGINT : return "SIGINT";
    default     : return std::format("signal {}", signal);
  }
}

std::string signal_description(int signal) {
  const char* text = ::strsignal(signal);
  return text != nullptr ? std::string{text} : std::string{"unknown signal"};
}
}  // namespace

namespace {

std::string read_sim_sidecar(const std::string& path) {
  std::ifstream in(path);
  std::string   json{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  if (const auto last = json.find_last_not_of(" \t\r\n"); last != std::string::npos) {
    json.resize(last + 1);
  } else {
    json.clear();
  }
  return json;
}

std::string prepare_query_file(const std::string& spec, const std::string& simdir) {
  if (spec.empty()) {
    return {};
  }
  const auto first     = spec.find_first_not_of(" \t\r\n");
  const bool is_inline = first != std::string::npos && spec[first] == '{';
  if (!is_inline && spec != "-") {
    if (!fs::is_regular_file(spec)) {
      throw Driver_error{Driver_error_kind::missing_file, std::format("--query file '{}' does not exist", spec), ""};
    }
    return fs::absolute(spec).string();
  }
  const auto    path = simdir + "/sim_query_request.json";
  std::ofstream out(path);
  if (is_inline) {
    out << spec;
  } else {
    out << std::cin.rdbuf();
  }
  out.close();
  if (!out) {
    throw Driver_error{Driver_error_kind::usage, "could not read the query request or write " + path, ""};
  }
  return path;
}

std::pair<int, std::string> run_sim_replay(const std::string& command) {
  std::string out;
  FILE*       stream = ::popen((command + " 2>&1").c_str(), "r");
  if (stream == nullptr) {
    return {-1, "could not launch the replay runtime"};
  }
  char buf[4096];
  while (const auto count = std::fread(buf, 1, sizeof buf, stream)) {
    out.append(buf, count);
  }
  const int status = ::pclose(stream);
  if (const auto last = out.find_last_not_of("\r\n"); last != std::string::npos) {
    out.resize(last + 1);
  }
  return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, std::move(out)};
}

}  // namespace

Run_result run(const Run_request& request, const Run_phase& with_phase) {
  Run_result result;
  const auto& simdir = request.simdir;
  const auto& test = request.test;
  const auto manifest_path = std::format("{}/{}", simdir, prp_tb::kManifest);
  if (!fs::exists(manifest_path)) {
    result.status = Run_status::usage_error;
    result.message = std::format("no generated sim testbench in {} (run --setup-only --workdir {} first)", simdir, request.workdir);
    return result;
  }
  std::string file = request.file;
  if (file.empty()) {
    rapidjson::Document manifest;
    const auto manifest_text = read_sim_sidecar(manifest_path);
    manifest.Parse(manifest_text.c_str());
    if (manifest.IsObject() && manifest.HasMember("file") && manifest["file"].IsString()) {
      file = manifest["file"].GetString();
    } else {
      file = manifest_path;
    }
  }
  const std::string runtime = shell_quote(request.runtime) + " " + shell_quote(simdir);
  std::string run_config;
  if (!request.seed.empty()) {
    run_config += " --seed " + shell_quote(request.seed);
  }
  if (request.init_zero) {
    run_config += " --init-zero";
  }
  if (request.unknown_zero) {
    run_config += " --set sim.unknown_zero=true";
  }
  if (!request.warn_undefined.empty()) {
    run_config += " --set " + shell_quote("sim.warn_undefined=" + request.warn_undefined);
  }
  if (request.use_profile) {
    run_config += " --set sim.tune.profile=on";
  }
  if (!request.ckpt_dir.empty()) {
    run_config += " --ckpt-dir " + shell_quote(request.ckpt_dir);
  } else {
    run_config += " --no-checkpoint";
  }
  for (const auto& arg : request.plusargs) {
    run_config += " " + shell_quote(arg);
  }
  const auto  selection      = test.empty() ? std::string{} : " --test " + shell_quote(test);
  const auto  sim_tests_path = simdir + "/sim_tests.json";
  const auto  sim_debug_path = simdir + "/sim_debug.json";
  const auto  sim_query_path = simdir + "/sim_query.json";
  const bool  observe        = request.list_signals || !request.probe.empty() || !request.break_when.empty() || !request.query.empty();
  std::string observation_args;
  if (observe) {
    std::error_code ec;
    fs::remove(sim_debug_path, ec);
    fs::remove(sim_query_path, ec);
    if (request.list_signals) {
      observation_args += " --list-signals";
    }
    if (!request.probe.empty()) {
      observation_args += " --probe " + shell_quote(request.probe) + " --probe-from " + std::to_string(request.probe_from)
                          + " --probe-to " + std::to_string(request.probe_to);
    }
    if (!request.break_when.empty()) {
      observation_args += " --break-when " + shell_quote(request.break_when);
    }
    if (!request.query.empty()) {
      observation_args += " --query-file " + shell_quote(prepare_query_file(request.query, simdir));
    }
    const auto listed_only
        = request.list_signals && !request.vcd_on && request.probe.empty() && request.break_when.empty() && request.query.empty();
    const std::string mode   = listed_only ? " --debug-json " + shell_quote(sim_debug_path) : " --check-observation";
    const auto [status, msg] = run_sim_replay(runtime + selection + observation_args + mode);
    if (status != 0) {
      throw Driver_error{Driver_error_kind::usage, msg.empty() ? "the simulator could not prepare observation" : msg, ""};
    }
    if (listed_only) {
      result.debug_json = read_sim_sidecar(sim_debug_path);
      result.image_used = true;
      return result;
    }
    observation_args += " --debug-json " + shell_quote(sim_debug_path) + " --query-json " + shell_quote(sim_query_path);
  }

  {
    std::error_code ec;
    fs::remove(sim_tests_path, ec);
  }
  std::string run_args = runtime + selection + run_config + " --result-json " + shell_quote(sim_tests_path);
  if (!request.ckpt_dir.empty()) {
    if (!request.ckpt_min_secs.empty()) {
      run_args += " --checkpoint-min-secs " + shell_quote(request.ckpt_min_secs);
    }
    if (!request.ckpt_max.empty()) {
      run_args += " --checkpoint-max " + shell_quote(request.ckpt_max);
    }
    if (!request.ckpt_max_overhead.empty()) {
      run_args += " --checkpoint-max-overhead " + shell_quote(request.ckpt_max_overhead);
    }
    if (!request.ckpt_every.empty()) {
      run_args += " --checkpoint-every " + shell_quote(request.ckpt_every);
    }
  }
  if (request.restart_cycle >= 0) {
    run_args += " --restart-cycle " + std::to_string(request.restart_cycle);
  }
  int         rc        = 0;
  int         killed_by = 0;
  std::string out;
  with_phase("sim.run", [&] {
    FILE*       p = ::popen(run_args.c_str(), "r");
    if (p == nullptr) {
      rc = -1;
    } else {
      char   buf[4096];
      size_t n = 0;
      while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) {
        out.append(buf, n);
      }
      const int st = ::pclose(p);
      rc           = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
      killed_by    = terminating_signal(st);
    }
  });
  result.tests_json = read_sim_sidecar(sim_tests_path);
  if ((observe || request.vcd_on) && (rc == 0 || rc == 1)) {
    with_phase("sim.replay", [&] {
      const auto  jobs          = request.jobs;
      const auto  replay_config = run_config + " --jobs " + std::to_string(jobs) + " --replay-results " + shell_quote(sim_tests_path);
      rapidjson::Document recorded;
      recorded.Parse(result.tests_json.c_str());
      if (!recorded.IsArray()) {
        throw Driver_error{Driver_error_kind::internal, "the simulation did not write results for replay", ""};
      }
      for (const auto& test_entry : recorded.GetArray()) {
        const std::string      name   = test_entry["test"].GetString();
        const std::string_view status = test_entry["status"].GetString();
        if (status == "error") {
          continue;
        }
        std::string cmd         = runtime + " --test " + shell_quote(name) + replay_config + observation_args;
        const bool  failure_vcd = request.vcd_on && request.vcd_on_fail && test_entry.HasMember("cycle") && test_entry["cycle"].GetInt64() >= 0;
        const bool  vcd         = request.vcd_on && (!request.vcd_on_fail || failure_vcd);
        long        from = std::max(0L, request.vcd_from), to = request.vcd_to;
        if (failure_vcd) {
          to   = test_entry["cycle"].GetInt64();
          from = std::max(0L, to - request.vcd_fail_window);
        }
        if (vcd) {
          cmd += " --vcd-out " + shell_quote(request.vcd_dir + "/" + name + ".vcd") + " --vcd-from " + std::to_string(from) + " --vcd-to "
                 + std::to_string(to);
        } else if (!observe) {
          continue;
        }
        const auto [replay_status, message] = run_sim_replay(cmd);
        if (replay_status != 0) {
          const auto error = std::format("replay of {} failed{}", name, message.empty() ? "" : ": " + message);
          if (rc == 0) {
            throw Driver_error{replay_status == 2 ? Driver_error_kind::usage : Driver_error_kind::internal, error, ""};
          }
          std::fprintf(stderr, "lhd sim: %s\n", error.c_str());
          continue;
        }
        if (request.pretty && !message.empty()) {
          out += message + "\n";
        }
        if (failure_vcd) {
          std::fprintf(stderr,
                       "lhd sim: %s failed at clock %ld -> wrote failure VCD (cycles %ld..%ld)\n",
                       name.c_str(),
                       to,
                       from,
                       to);
        }
      }
      if (observe) {
        result.debug_json = read_sim_sidecar(sim_debug_path);
        result.query_json = read_sim_sidecar(sim_query_path);
      }
    });
  }
  int    n_fail = 0;
  size_t n_run  = 0;
  {
    std::istringstream iss(out);
    std::string        ln;
    while (std::getline(iss, ln)) {
      const bool pass = ln.rfind("PASS ", 0) == 0;
      const bool fail = ln.rfind("FAIL ", 0) == 0;
      if (!pass && !fail) {
        continue;
      }
      ++n_run;
      std::string name = ln.substr(5);
      if (auto sp = name.find(" ("); sp != std::string::npos) {
        name = name.substr(0, sp);
      }
      result.verdicts.push_back(std::format("sim {} ({})", name, pass ? "pass" : "fail"));
      if (fail) {
        ++n_fail;
      }
    }
  }
  result.output = std::move(out);
  result.image_used = true;
  if (rc == 0) {
    return result;
  }
  result.status = rc == 2 ? Run_status::usage_error : Run_status::assertion_failed;
  if (rc == 2) {
    result.message = (!test.empty() && n_run == 0) ? std::format("no test matched '{}' in {}", test, file)
                                                    : std::format("the sim runtime rejected an argument in {}", file);
  } else if (killed_by != 0) {
    result.message = std::format("the sim runtime was killed by signal {} ({}) after {} test verdict(s)", signal_name(killed_by),
                                    signal_description(killed_by), n_run);
  } else {
    result.message = (n_fail > 0 && n_run > 0) ? std::format("{} of {} test(s) failed", n_fail, n_run)
                                                  : std::format("the sim runtime exited with code {}", rc);
  }
  return result;
}

}  // namespace livehd::sim
