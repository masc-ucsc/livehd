// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <sys/wait.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "elaborated.hpp"
#include "file_utils.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "inou_prp.hpp"
#include "lnast_sim.hpp"
#include "option_text.hpp"
#include "pass.hpp"
#include "pass_upass.hpp"

namespace livehd::sim::tb_llvm {
namespace {

TEST(ElaboratedFrontend, ExecuteElaboratedTest) {
  namespace fs = std::filesystem;
  auto scratch = (fs::temp_directory_path() / "lhd-test-frontend.XXXXXX").string();
  ASSERT_NE(::mkdtemp(scratch.data()), nullptr);
  const auto remove_scratch = [](const std::string* path) { fs::remove_all(*path); };
  auto cleanup = std::unique_ptr<const std::string, decltype(remove_scratch)>(&scratch, remove_scratch);
  const auto source = scratch + "/seq.prp";
  {
    std::ofstream out(source);
    out << R"prp(mod device(clk:Clock, data:U8) -> (result:U8@[1]) {
  reg delay:U8:[clock_pin=clk] = 0
  result = delay
  delay = data
}
test run(n:U8=5, v:U129=std.valueplusarg("payload", 0x100000000000000000000000000000001)) {
  mut d = device
  mut sample = regref(d.delay)
  mut previous = 0
  mut recent = 0
  tick n {
    d.data = 1 + 6
    d.clk = (clock & 1) == 0
    step
    assert(d.result == 7)
    if n == 1 { assert(d.result == 9, "intentional failure") }
    assert(sample == d.result)
    previous = recent
    recent = clock + 1
    assert(previous == clock)
  }
  puts("periods={n} value={v}")
}
test unbounded(n:U8=3) {
  mut tally = 0
  tick n {
    tally += 3
    step
  }
  puts("tally={tally}")
}
test shift_parameter(n:U64=3) {
  tick 2 {
    puts("mask={1 << n}")
    step
  }
}
test shift_unmasked(n:U64=3) {
  mut saved:U64 = 0
  tick 2 {
    puts("mask={1 << saved}")
    step
    if clock == 0 { saved = n } else { saved = n & 31 }
  }
}
)prp";
  }
  Inou_prp::setup();
  Pass_upass::setup();
  Hhds_graph_library::Scoped_instance library(scratch + "/lgdb");
  Eprp_var design;
  Pass::eprp.run_method_now("inou.prp", design,
                            {
                                {"files", source}
  });
  Pass::eprp.run_method_now("pass.upass", design,
                            {
                                {                "tolg",            "true"},
                                {                "path", scratch + "/lgdb"},
                                {"elaborate_test_ticks",            "true"}
  });
  std::vector<std::shared_ptr<Lnast>> tests;
  for (const auto& unit : design.lnasts) {
    if (unit->test_name() == "run") {
      tests.push_back(unit);
    }
  }
  ASSERT_EQ(tests.size(), 1);
  EXPECT_EQ(tests.front()->test_name(), "run");
  const auto bindings = test_dut_bindings(*tests.front());
  ASSERT_TRUE(bindings.has_value()) << bindings.error().message;
  ASSERT_EQ(bindings->size(), 1);

  const auto new_dir = fs::path(scratch) / "lnast";
  fs::create_directories(new_dir);
  lnast_llvm::Sim_request request;
  request.graphs = design.graphs;
  request.duts = {bindings->front().artifact};
  request.observed_cells = bindings->front().observed_fields;
  request.odir = new_dir.string();
  request.incremental = false;
  const auto emitted = lnast_llvm::emit_sim(request);
  ASSERT_TRUE(emitted.ok) << emitted.why;
  ASSERT_EQ(emitted.duts.size(), 1);
  const auto typed = emit_elaborated({.roots = tests, .duts = emitted.duts, .directory = new_dir, .cache_salt = std::nullopt});
  ASSERT_TRUE(typed.has_value()) << typed.error().message;

  const auto runtime = fs::absolute("lhd/lhd_simrt").string();
  ASSERT_TRUE(fs::exists(runtime));
  for (const auto* arg : {"", " +n=0 +payload=0x100000000000000000000000000000005", " +n=1"}) {
    const bool failure = std::string_view(arg) == " +n=1";
    const auto log = (new_dir / "runtime.log").string();
    const auto launch = str_tools::shell_quote(runtime) + " " + str_tools::shell_quote(new_dir.string()) + " --seed 53 --no-checkpoint" + arg + " > "
                        + str_tools::shell_quote(log) + " 2>&1";
    const auto status = std::system(launch.c_str());
    const auto output = file_utils::read_file(log);
    ASSERT_TRUE(output.has_value());
    ASSERT_TRUE(WIFEXITED(status)) << *output;
    ASSERT_EQ(WEXITSTATUS(status), failure ? 1 : 0) << *output;
    if (failure) {
      EXPECT_NE(output->find("seq.prp:16:assert fail: clock=0: d.result=7 == 9  [intentional failure]"), std::string::npos) << *output;
      continue;
    }
    const std::string expected
        = *arg == '\0' ? "periods=5 value=340282366920938463463374607431768211457" : "periods=0 value=340282366920938463463374607431768211461";
    EXPECT_NE(output->find(expected), std::string::npos) << *output;
    EXPECT_NE(output->find("PASS run"), std::string::npos) << *output;
  }
  const auto invalid = std::ranges::find_if(design.lnasts, [](const auto& unit) { return unit->test_name() == "unbounded"; });
  ASSERT_NE(invalid, design.lnasts.end());
  const auto rejected = emit_elaborated({
      .roots = {&*invalid, 1},
        .duts = {},
        .directory = new_dir, .cache_salt = std::nullopt
  });
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error().code, "test-local-needs-type");
  EXPECT_EQ(rejected.error().span.start_line, 27);
  // A runtime override can exceed the default. A masked write on another
  // branch cannot bound it either.
  for (auto name : {"shift_parameter", "shift_unmasked"}) {
    SCOPED_TRACE(name);
    const auto shift = std::ranges::find_if(design.lnasts, [&](const auto& unit) { return unit->test_name() == name; });
    ASSERT_NE(shift, design.lnasts.end());
    const auto result = emit_elaborated({
        .roots = {&*shift, 1},
          .duts = {},
          .directory = new_dir, .cache_salt = std::nullopt
    });
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code, "testbench-lowering");
    EXPECT_NE(result.error().message.find("has no bounded range"), std::string::npos) << result.error().message;
  }
}

}  // namespace
}  // namespace livehd::sim::tb_llvm
