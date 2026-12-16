// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "bench.hpp"

#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <latch>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "gtest/gtest.h"
#include "rapidjson/document.h"
#include "worker_pool.hpp"

namespace {
namespace bench = livehd::bench;
namespace fs = std::filesystem;

std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

fs::path fresh_dir(std::string_view name) {
  const auto dir = fs::path(::testing::TempDir()) / std::format("bench_test_{}_{}", name, static_cast<long>(::getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  return dir;
}

void burn(int milliseconds) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  volatile unsigned sink = 0;
  while (std::chrono::steady_clock::now() < until) {
    sink = sink + 1;
  }
}

// A wall-clock spin loses most of its samples to preemption on busy hosts.
// Give the profiler a fixed amount of actual CPU work on this thread.
void burn_cpu(int milliseconds) {
  const auto elapsed = [] {
    timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
      throw std::runtime_error("cannot measure thread CPU time");
    }
    return std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec);
  };
  const auto until = elapsed() + std::chrono::milliseconds(milliseconds);
  do {
    burn(1);
  } while (elapsed() < until);
}

struct Trace {
  rapidjson::Document doc;
  explicit Trace(const std::string& text) { doc.Parse(text.c_str()); }

  bool valid() const { return !doc.HasParseError() && doc.IsArray(); }
  // the events of one type, optionally of one name
  std::vector<const rapidjson::Value*> events(std::string_view ph, std::string_view name = {}) const {
    std::vector<const rapidjson::Value*> out;
    for (const auto& e : doc.GetArray()) {
      if (e["ph"].GetString() != ph) {
        continue;
      }
      if (!name.empty() && (!e.HasMember("name") || e["name"].GetString() != name)) {
        continue;
      }
      out.push_back(&e);
    }
    return out;
  }
};

TEST(Bench, NothingIsRecordedUntilStarted) {
  EXPECT_FALSE(bench::on());
  bench::Scope scope;
  scope.begin("pass", "idle");
  scope.begin_phase("idle");
  scope.end();
  LHD_BENCH("pass", "idle", std::string("never evaluated into a trace"));
  EXPECT_EQ(bench::worker_label(), nullptr);
  EXPECT_TRUE(bench::finish().trace.empty());
}

TEST(Bench, PhasesSlicesAndWorkersReachTheTrace) {
  constexpr size_t workers = 8;
  const auto dir = fresh_dir("flow");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  config.min_slice_us = 0;
  ASSERT_TRUE(bench::start(config));
  EXPECT_TRUE(bench::on());
  EXPECT_FALSE(bench::start(config)) << "one trace at a time";
  {
    bench::Scope flow;
    flow.begin_phase("flow");
    {
      bench::Scope step;
      step.begin_phase("pass.one");
      LHD_BENCH("pass", "unit", std::string("alpha \"quoted\""));
      burn(30);
    }
    {
      bench::Scope step;
      step.begin_phase("pass.par");
      // Keep the workers busy together for several scheduler time slices, even
      // when the regression is also starting many other processes.
      std::latch ready(workers);
      livehd::run_workers(workers, [&](size_t) {
        LHD_BENCH("pass", "work");
        ready.arrive_and_wait();
        burn_cpu(80);
      });
    }
  }
  const auto report = bench::finish(workers);
  EXPECT_FALSE(bench::on());
  EXPECT_EQ(report.trace, config.path);

  const Trace trace(slurp(report.trace));
  ASSERT_TRUE(trace.valid()) << slurp(report.trace);
  EXPECT_EQ(trace.events("B").size(), 3U);
  EXPECT_EQ(trace.events("E").size(), 3U);
  ASSERT_EQ(trace.events("X", "unit").size(), 1U);
  EXPECT_STREQ((*trace.events("X", "unit")[0])["args"]["detail"].GetString(), "alpha \"quoted\"");
  EXPECT_EQ((*trace.events("X", "unit")[0])["tid"].GetInt(), 0) << "the starting thread is track 0";

  // every worker is a slice named after the phase that started it, on its own track
  std::set<int> worker_tracks;
  for (const auto* e : trace.events("X", "pass.par")) {
    EXPECT_STREQ((*e)["cat"].GetString(), "worker");
    worker_tracks.insert((*e)["tid"].GetInt());
  }
  EXPECT_EQ(worker_tracks.size(), workers);
  EXPECT_FALSE(worker_tracks.contains(0));
  EXPECT_EQ(trace.events("X", "work").size(), workers);

  // A busy parallel phase must use more than one CPU.
  double par_threads = 0;
  for (const auto* e : trace.events("E")) {
    const auto& args = (*e)["args"];
    for (const char* key : {"wall_ms", "cpu_ms", "thread_cpu_ms", "threads", "mem_mb", "mem_peak_mb", "mem_delta_mb"}) {
      EXPECT_TRUE(args.HasMember(key)) << key;
    }
    par_threads = std::max(par_threads, args["threads"].GetDouble());
  }
  EXPECT_GT(par_threads, 1.5);
  EXPECT_FALSE(trace.events("C", "mem_mb").empty());
  EXPECT_FALSE(trace.events("C", "threads_busy").empty());
  EXPECT_GT((*trace.events("C", "mem_mb")[0])["args"]["mem_mb"].GetDouble(), 1.0);
  EXPECT_EQ(trace.events("M", "process_name").size(), 1U);
  EXPECT_GE(trace.events("M", "thread_name").size(), workers + 1);

  EXPECT_EQ(slurp(report.summary), report.table);
  EXPECT_NE(report.table.find("lhd bench: bench test:"), std::string::npos) << report.table;
  EXPECT_NE(report.table.find("lhd.jobs=8"), std::string::npos) << report.table;
  EXPECT_NE(report.table.find("\n  flow "), std::string::npos) << report.table;
  EXPECT_NE(report.table.find("\n    pass.par "), std::string::npos) << report.table;  // nested under flow
  EXPECT_NE(report.table.find("work "), std::string::npos) << report.table;
  fs::remove_all(dir);
}

TEST(Bench, ALongStepOnOneThreadIsPointedAt) {
  const auto dir = fresh_dir("serial");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  ASSERT_TRUE(bench::start(config));
  {
    bench::Scope step;
    step.begin_phase("pass.serial");
    burn_cpu(1100);
  }
  const auto report = bench::finish(8);
  EXPECT_NE(report.table.find("single-threaded steps (lhd.jobs=8):\n  pass.serial:"), std::string::npos) << report.table;
  // every thread of the process has a CPU track, instrumented or not: here only the main one was busy
  const Trace trace(slurp(report.trace));
  ASSERT_TRUE(trace.valid());
  double main_busy = 0;
  for (const auto* e : trace.events("C", "cpu main")) {
    main_busy = std::max(main_busy, (*e)["args"]["cpu main"].GetDouble());
  }
  EXPECT_GT(main_busy, 0.5);
  for (const auto* e : trace.events("C")) {
    const std::string_view name = (*e)["name"].GetString();
    if (name.starts_with("cpu thread")) {
      EXPECT_LT((*e)["args"][(*e)["name"].GetString()].GetDouble(), 0.5) << name;
    }
  }
  fs::remove_all(dir);
}

TEST(Bench, ShortSlicesAreCountedButNotKept) {
  const auto dir = fresh_dir("short");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  config.min_slice_us = 10'000'000;
  ASSERT_TRUE(bench::start(config));
  for (int i = 0; i < 100; ++i) {
    LHD_BENCH("pass", "tiny");
  }
  const auto report = bench::finish();
  const Trace trace(slurp(report.trace));
  ASSERT_TRUE(trace.valid());
  EXPECT_TRUE(trace.events("X").empty());
  EXPECT_NE(report.table.find("tiny"), std::string::npos) << report.table;
  EXPECT_NE(report.table.find(" 100 "), std::string::npos) << report.table;
  fs::remove_all(dir);
}

TEST(Bench, TracksAreReusedByLaterThreads) {
  const auto dir = fresh_dir("lanes");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  config.min_slice_us = 0;
  ASSERT_TRUE(bench::start(config));
  for (int round = 0; round < 8; ++round) {
    livehd::run_workers(2, [](size_t) { burn(2); });
  }
  const auto report = bench::finish();
  const Trace trace(slurp(report.trace));
  ASSERT_TRUE(trace.valid());
  std::set<int> tracks;
  for (const auto* e : trace.events("X", "worker")) {
    tracks.insert((*e)["tid"].GetInt());
  }
  EXPECT_EQ(trace.events("X", "worker").size(), 16U);
  EXPECT_EQ(tracks.size(), 2U) << "sixteen threads, two at a time";
  fs::remove_all(dir);
}

TEST(Bench, AnInterruptedRunLeavesTheTraceSoFar) {
  const auto dir = fresh_dir("partial");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  ASSERT_TRUE(bench::start(config));
  bench::Scope step;
  step.begin_phase("pass.stuck");
  std::this_thread::sleep_for(std::chrono::milliseconds(900));  // the file is brought up to date twice a second
  const auto so_far = slurp(config.path);
  EXPECT_TRUE(so_far.starts_with("[\n")) << so_far;
  EXPECT_NE(so_far.find("\"ph\":\"B\""), std::string::npos) << so_far;
  EXPECT_NE(so_far.find("pass.stuck"), std::string::npos) << so_far;
  // what a viewer does with a trace that was never closed
  EXPECT_TRUE(Trace(so_far + "\n]").valid()) << so_far;
  step.end();
  EXPECT_TRUE(Trace(slurp(bench::finish().trace)).valid());
  fs::remove_all(dir);
}

TEST(Bench, AChildProcessWritesAFragmentItsParentMerges) {
  const auto dir = fresh_dir("children");
  // a child: its events go to the directory its parent named
  bench::Config child;
  child.children_dir = (dir / "kept").string();
  child.fragment = true;
  child.process = "lhd --worker";
  child.min_slice_us = 0;
  fs::create_directories(child.children_dir);
  ASSERT_TRUE(bench::start(child));
  {
    bench::Scope step;
    step.begin_phase("worker.step");
    LHD_BENCH("pass", "worker.unit");
    burn(5);
  }
  const auto fragment = bench::finish();
  EXPECT_EQ(fs::path(fragment.trace).parent_path(), fs::path(child.children_dir));
  EXPECT_TRUE(fragment.table.empty());

  // the parent: merges what its children left, and removes the directory
  bench::Config parent;
  parent.path = (dir / "trace.json").string();
  parent.process = "lhd synth";
  std::string children_dir;
  ASSERT_TRUE(bench::start(parent, &children_dir));
  ASSERT_TRUE(fs::is_directory(children_dir));
  for (const auto& entry : fs::directory_iterator(child.children_dir)) {
    fs::copy_file(entry.path(), fs::path(children_dir) / entry.path().filename());
  }
  const auto report = bench::finish();
  const Trace trace(slurp(report.trace));
  ASSERT_TRUE(trace.valid()) << slurp(report.trace);
  EXPECT_EQ(trace.events("M", "process_name").size(), 2U);
  EXPECT_EQ(trace.events("X", "worker.unit").size(), 1U);
  EXPECT_EQ(trace.events("B", "worker.step").size(), 1U);
  EXPECT_NE(report.table.find("lhd --worker"), std::string::npos) << report.table;
  EXPECT_FALSE(fs::exists(children_dir));
  fs::remove_all(dir);
}

TEST(Bench, AForkedChildLeavesTheTraceAlone) {
  const auto dir = fresh_dir("fork");
  bench::Config config;
  config.path = (dir / "trace.json").string();
  config.process = "bench test";
  config.min_slice_us = 0;
  ASSERT_TRUE(bench::start(config));
  bench::Scope open_across_the_fork;
  open_across_the_fork.begin("pass", "parent.region");
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    bool recorded = bench::on();
    {
      bench::Scope scope;
      scope.begin_phase("child.phase");
      LHD_BENCH("pass", "child.region");
    }
    open_across_the_fork.end();
    recorded = recorded || !bench::finish().trace.empty();
    ::_exit(recorded ? 1 : 0);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  open_across_the_fork.end();
  const auto text = slurp(bench::finish().trace);
  EXPECT_TRUE(Trace(text).valid());
  EXPECT_EQ(text.find("child."), std::string::npos);
  EXPECT_NE(text.find("parent.region"), std::string::npos);
  fs::remove_all(dir);
}

}  // namespace
