// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// How many covers of a design are mapped at once depends on the machine. What a run ends with does not, also when a cover moves the
// clock to work towards, or the memory runs out, while the others of its group are mapped already.
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "core/job_manager.hpp"
#include "diag.hpp"
#include "gtest/gtest.h"
#include "lhd.hpp"

namespace fs = std::filesystem;

namespace {
struct Run {
  std::string netlist, scores, log;
};

std::string read(const fs::path& file) {
  std::ifstream in(file);
  return {std::istreambuf_iterator<char>(in), {}};
}

// `lhd synth` in a process of its own, on a machine that has room for `jobs` covers whatever else it does. `runs_out`: only until
// they are mapped.
pid_t start(const fs::path& root, const std::string& directory, unsigned jobs, bool runs_out = false) {
  const pid_t child = fork();
  if (child == 0) {
    if (!std::freopen((root / (directory + ".log")).c_str(), "w", stdout) || dup2(fileno(stdout), STDERR_FILENO) < 0) {
      _exit(2);
    }
    livehd::Job_manager::global().exchange_probe([runs_out, coordinator = std::this_thread::get_id()] {
      livehd::Host_resources host{.cpus = 8, .load = 0, .ram = 64ull << 30, .available = 48ull << 30, .rss = 1ull << 30};
      thread_local int looks = 0;  // a worker looks twice before it maps its cover
      if (runs_out && std::this_thread::get_id() != coordinator && ++looks > 2) {
        host.rss = 16ull << 30;  // more than lhd.ram_budget_gb
      }
      return host;
    });
    std::vector<std::string> args{"lhd", "synth", root / "lanes.v", "--top", "lanes", "--stats", "-d", "cover-memory"};
    args.insert(args.end(), {"--workdir", root / directory, "--emit", "verilog:" + (root / (directory + ".v")).string()});
    for (const std::string option : {"synth.liberty=tech/lhdfake2n/sized/cells.lib", "synth.covers=all", "synth.backsynth.cell_work=0"}) {
      args.insert(args.end(), {"--set", option});
    }
    args.insert(args.end(), {"--set", "synth.sdc=" + (root / "lanes.sdc").string(), "--set", "lhd.jobs=" + std::to_string(jobs)});
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    lhd::Result result;
    try {
      auto options = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
      livehd::diag::sink().set_jsonl_path("off");
      livehd::diag::set_stats(true);
      lhd::load_metadata(options);
      result.run_id = lhd::compute_run_id(options);
      lhd::init_engine();
      lhd::run_engine_command(options, result);
    } catch (const lhd::Lhd_error& error) {
      std::fprintf(stderr, "%s: %s\n", error.cls.c_str(), error.msg.c_str());
      result.status = "fail";
    } catch (const std::exception& error) {
      std::fprintf(stderr, "%s\n", error.what());
      result.status = "fail";
    }
    std::fflush(nullptr);
    _exit(result.status != "pass");
  }
  return child;
}

Run finish(const fs::path& root, const std::string& directory, pid_t child) {
  int status = -1;
  EXPECT_EQ(waitpid(child, &status, 0), child);
  Run run{read(root / (directory + ".v")), read(root / directory / "synth/cover_choice.json"), read(root / (directory + ".log"))};
  EXPECT_EQ(status, 0) << run.log;
  return run;
}

// A registered sum with several readers. Sums of up to 12 bits share the color of the logic around them.
std::string lane(std::string_view name, int bits, char op) {
  return std::format(R"(module {0}(input clk, input [{1}:0] a, b, c, output reg [{2}:0] q, output reg [{3}:0] d, output reg [{1}:0] m, output reg p);
  reg [{1}:0] ra, rb, rc;
  wire [{2}:0] s = ra + rb;
  always @(posedge clk) begin
    ra <= a; rb <= b; rc <= c;
    q <= s; d <= s {4} rc; m <= ra > rb ? ra : rb; p <= ^s;
  end
endmodule
)",
                     name, bits - 1, bits, bits + 1, op);
}
}  // namespace

TEST(CoverGroup, EndsAsOneCoverAfterTheOther) {
  const fs::path root = fs::path(::testing::TempDir()) / "cover_group";
  fs::remove_all(root);
  fs::create_directories(root);
  std::ofstream(root / "lanes.sdc") << R"(create_clock -name clk -period 0.080 [get_ports clk]
set_input_delay -clock clk 0 [all_inputs -no_clocks]
set_output_delay -clock clk 0 [all_outputs]
)";
  // A module that is used twice is mapped once, on its own. So the regions and sizes of `slow` outlast an edit of `fast`.
  for (const auto& [step, op] : {
           std::pair{"in an empty directory", '+'},
           {        "after an edit", '-'}
  }) {
    SCOPED_TRACE(step);
    // Change the width as well as the operator so that both searches move their timing targets.
    const int bits = op == '+' ? 9 : 7;
    std::ofstream(root / "lanes.v") << lane("slow", 5, '+') << lane("fast", bits, op) << std::format(R"(module lanes(input clk,
  input [4:0] a0, b0, c0, a1, b1, c1, input [{0}:0] a2, b2, c2, a3, b3, c3, output [5:0] q0, q1, output [6:0] d0, d1, output [4:0] m0, m1,
  output [{1}:0] q2, q3, output [{2}:0] d2, d3, output [{0}:0] m2, m3, output [3:0] p);
  slow u0(clk, a0, b0, c0, q0, d0, m0, p[0]);
  slow u1(clk, a1, b1, c1, q1, d1, m1, p[1]);
  fast u2(clk, a2, b2, c2, q2, d2, m2, p[2]);
  fast u3(clk, a3, b3, c3, q3, d3, m3, p[3]);
endmodule
)", bits - 1, bits, bits + 1);
    const auto one = start(root, "alone", 1), four = start(root, "grouped", 4), tight = start(root, "short", 4, true);
    const auto alone = finish(root, "alone", one);
    EXPECT_FALSE(alone.netlist.empty());
    for (const auto& [directory, child, happened] : {
             std::tuple{"grouped",  four,                     "mapped again, the aims moved"},
             {  "short", tight, "released concurrent covers under memory pressure"}
    }) {
      SCOPED_TRACE(directory);
      const auto run = finish(root, directory, child);
      EXPECT_EQ(run.scores, alone.scores);
      EXPECT_TRUE(run.netlist == alone.netlist) << "the netlist depends on lhd.jobs";
      EXPECT_TRUE(run.log.contains(happened)) << "this run shows nothing\n" << run.log;
    }
  }
}
