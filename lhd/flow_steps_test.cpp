// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Check the step table, manifests, entry checkpoints and restart validation
// (options read before the step, file hashes, generations, binary), with no flow run.
#include "flow_steps.hpp"

#include <format>
#include <fstream>
#include <sstream>

#include "gtest/gtest.h"

namespace fs = std::filesystem;
using namespace lhd::steps;

namespace {
fs::path fresh_dir(const std::string& name) {
  const auto base = fs::path(::testing::TempDir()) / ("flow_steps_" + name);
  fs::remove_all(base);
  fs::create_directories(base);
  return base;
}
void write(const fs::path& p, const std::string& text) {
  fs::create_directories(p.parent_path());
  std::ofstream(p) << text;
}
Option_list opts(std::string legroute = "4") {
  return {
      {                         "synth.liberty", "a.lib#0011"},
      {"synth.place.legroute.plan.local_rounds",     legroute},
      {                         "synth.dr.seed",       "1000"},
      {                  "synth.dr.hold_repair",       "true"},
      {                             "lhd.stats",       "true"}
  };
}
}  // namespace

TEST(Flow_steps, TableIsOrderedAndNamed) {
  uint16_t last = 0;
  for (const auto& s : table()) {
    EXPECT_GT(s.ordinal, last) << s.name;
    last = s.ordinal;
    EXPECT_EQ(find(s.name), &s);
    EXPECT_EQ(find(std::to_string(s.ordinal)), &s);
  }
  EXPECT_EQ(find("no.such.step"), nullptr);
  EXPECT_NE(restartable_names().find("final_plan.clock_tree (170)"), std::string::npos);
  EXPECT_NE(restartable_names().find("signoff.timing (240)"), std::string::npos);
}

TEST(Flow_steps, OptionReaders) {
  EXPECT_EQ(option_reader("synth.route").first_reader, "compile");
  EXPECT_EQ(option_reader("synth.gr.layer_adjustment").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.dr.spef").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.dr.seed").first_reader, "detail_router.route");
  EXPECT_EQ(option_reader("synth.dr.soft_spacing").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.dr.coupling_window_percent").first_reader, "detail_router.hold_repair");
  EXPECT_EQ(option_reader("synth.dr.hold_repair").first_reader, "detail_router.hold_repair");
  EXPECT_EQ(option_reader("synth.place.legroute.plan.learn").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.meet_limits").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.path_size").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.path_size.moves").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.recover_area").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.learn").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.place.tune").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.dr.hi_cost").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.route.io_layers").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.route.layers").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.dr.trunk_min_rows").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.clock.route_trunk_discount").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.route.timing_coupling").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.route_stage").first_reader, "global_router");
  EXPECT_EQ(option_reader("synth.place.gp_seed").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.tree").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.tree.leaf_fanout").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.gate_flatten").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.quadratic_seed").first_reader, "fp_plan.boundary_resynth");
  EXPECT_EQ(option_reader("synth.clock.gate").first_reader, "compile");  // synthesis clock gating
  EXPECT_EQ(option_reader("synth.place.utilization").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.place.virtual_data_buffers.realize").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.place.virtual_clock_buffers.realize").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.place.area_search.start").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("lhd.ram_budget_gb").first_reader, "fp_plan.boundary_resynth");  // sizes the chunks
  EXPECT_EQ(option_reader("synth.liberty").first_reader, "compile");  // unlisted: the first step
  EXPECT_EQ(option_reader("lhd.stats").cls, Option_class::nonsemantic);
  // what signoff.timing depends on: everything read before it, never the statistics switch
  const auto before = options_before(opts(), find("signoff.timing")->ordinal, false);
  EXPECT_EQ(before.size(), 4u);
  // what detail_router.route depends on (exclusive): not its own seed, not hold repair
  const auto route = options_before(opts(), find("detail_router.route")->ordinal, false);
  EXPECT_EQ(route.size(), 2u);
}

TEST(Flow_steps, ManifestsSkippedAndIndex) {
  const auto w = fresh_dir("manifests");
  {
    Workdir_steps s(w, Mode::light, {}, opts(), "salts");
    s.note_phase("lg.save", 10);
    s.note_phase("lg.save", 20);  // the first end marks the step
    s.note_phase("pass.abc", 30);
    s.close(true);
  }
  const auto list = Workdir_steps::list(w);
  EXPECT_NE(list.find("compile"), std::string::npos);
  EXPECT_NE(list.find("done"), std::string::npos);
  EXPECT_NE(list.find("skipped"), std::string::npos);
  EXPECT_TRUE(fs::is_regular_file(w / "steps/index.json"));
  EXPECT_TRUE(fs::is_regular_file(w / "steps/010-compile/manifest.json"));
  EXPECT_TRUE(fs::is_regular_file(w / "steps/240-signoff.timing/manifest.json"));
}

TEST(Flow_steps, EntryRoundTripAndValidation) {
  const auto w = fresh_dir("entry");
  const auto net = w / "synth/net/body.bin";
  write(net, "graph-v1");
  {
    Workdir_steps s(w, Mode::light, {}, opts(), "salts");
    s.note_phase("lg.save", 1);
    write(s.entry_dir("signoff.timing") / "frame.txt", "frame");
    s.save_entry("signoff.timing",
                 {
                     {    "frame.txt", false},
                     {w / "synth/net",  true}
    },
                 R"({"x":1})");
    s.note_phase("signoff.timing", 1);
    s.close(true);
  }
  Run_plan plan;
  plan.from = plan.until = "signoff.timing";
  plan.only = true;
  // same options: loads, with the state verbatim
  {
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    EXPECT_TRUE(s.before_from("detail_router.route"));
    EXPECT_FALSE(s.before_from("signoff.timing"));
    const auto loaded = s.load_entry("signoff.timing");
    EXPECT_EQ(loaded.state, "{\"x\":1}\n");
    EXPECT_EQ(loaded.checked_file("frame.txt"), loaded.dir / "frame.txt");
    EXPECT_EQ(loaded.checked_file(w / "earlier/entry/frame.txt"), loaded.dir / "frame.txt");
    EXPECT_EQ(loaded.checked_file(w / "synth/net"), w / "synth/net");
    EXPECT_TRUE(loaded.checked_file("").empty());
    EXPECT_THROW((void)loaded.checked_file(w / "elsewhere/net"), Step_error);
    EXPECT_FALSE(loaded.binary_differs);
    EXPECT_NO_THROW(s.stop_after("detail_router.hold_repair"));
    EXPECT_THROW(s.stop_after("signoff.timing"), Stop_after);
  }
  // R5: an option read before the step changed: refused, naming the key and its first reader
  {
    Workdir_steps s(w, Mode::light, plan, opts("2"), "salts");
    try {
      (void)s.load_entry("signoff.timing");
      FAIL() << "accepted a changed option";
    } catch (const Step_error& e) {
      EXPECT_EQ(e.cls, "checkpoint");
      EXPECT_NE(std::string(e.what()).find("synth.place.legroute.plan.local_rounds=2"), std::string::npos) << e.what();
      EXPECT_NE(std::string(e.what()).find("fp_plan.boundary_resynth"), std::string::npos) << e.what();
      EXPECT_NE(e.hint.find("rerun from fp_plan.boundary_resynth"), std::string::npos) << e.hint;
    }
  }
  // a nonsemantic option may change
  {
    auto o = opts();
    o.back().second = "false";
    Workdir_steps s(w, Mode::light, plan, o, "salts");
    EXPECT_NO_THROW((void)s.load_entry("signoff.timing"));
  }
  // a referenced file changed after the entry: stale
  write(net, "graph-v2");
  {
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    EXPECT_THROW((void)s.load_entry("signoff.timing"), Step_error);
  }
  write(net, "graph-v1");
  // an earlier step ran again (a later generation): stale
  {
    Workdir_steps s(w, Mode::light, {}, opts(), "salts");
    s.note_phase("pass.abc", 1);
  }
  {
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    try {
      (void)s.load_entry("signoff.timing");
      FAIL() << "accepted a stale entry";
    } catch (const Step_error& e) {
      EXPECT_NE(std::string(e.what()).find("pass.abc ran again"), std::string::npos) << e.what();
    }
  }
  // the list shows steps after the rerun one as stale
  EXPECT_NE(Workdir_steps::list(w).find("stale"), std::string::npos);
}

// Earlier builds recorded some options that the step reads itself. Those are no obstacle.
TEST(Flow_steps, ARecordedOptionOfTheStepItselfMayChange) {
  const auto w = fresh_dir("recorded");
  Run_plan plan;
  plan.from = "final_plan.clock_tree";
  for (const auto& [option, accepted] : {
           std::pair{"synth.clock.tree.window_split",  true},
           std::pair{ "synth.clock.tree.leaf_fanout", false}
  }) {
    {
      Workdir_steps s(w, Mode::light, {}, opts(), "salts");
      s.save_entry("final_plan.clock_tree", {}, "{}");
    }
    const auto entry = w / "steps/170-final_plan.clock_tree/entry/entry.json";
    std::stringstream text;
    text << std::ifstream(entry).rdbuf();
    const std::string list = "\"options\":[";
    auto changed = text.str();
    const auto at = changed.find(list);
    ASSERT_NE(at, std::string::npos) << changed;
    write(entry, changed.insert(at + list.size(), std::format(R"(["{}","7"],)", option)));
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    if (accepted) {
      EXPECT_NO_THROW((void)s.load_entry("final_plan.clock_tree"));
    } else {
      EXPECT_THROW((void)s.load_entry("final_plan.clock_tree"), Step_error);
    }
  }
}

// These were off by default when the first records were written. A record without one stands for that, not for the default of today.
TEST(Flow_steps, ARecordWithoutAnOptionThatIsOnTodayMeansOff) {
  EXPECT_EQ(off_value("synth.place.meet_limits"), "off");
  EXPECT_EQ(off_value("synth.clock.tree.cells"), "marked");
  EXPECT_EQ(off_value("synth.clock.tree.window_hold_loss"), "0");
  EXPECT_TRUE(off_value("synth.clock.tree.windows").empty());
  Run_plan plan;
  plan.from = "detail_router.route";
  const auto restart = [&](const std::string& recorded, const std::string& now) -> std::string {
    const auto w = fresh_dir("off");
    const auto with = [](const std::string& value) {
      auto o = opts();
      if (!value.empty()) {
        o.emplace_back("synth.place.meet_limits", value);
      }
      return o;
    };
    Workdir_steps(w, Mode::light, {}, with(recorded), "salts").save_entry(plan.from, {}, "{}");
    try {
      (void)Workdir_steps(w, Mode::light, plan, with(now), "salts").load_entry(plan.from);
      return "accepted";
    } catch (const Step_error& e) {
      return e.what();
    }
  };
  EXPECT_EQ(restart("", ""), "accepted");
  EXPECT_EQ(restart("20", "20"), "accepted");
  EXPECT_NE(restart("", "20").find("synth.place.meet_limits=20 (checkpoint: off) is read by global_router"), std::string::npos);
  EXPECT_NE(restart("20", "").find("synth.place.meet_limits=off (checkpoint: 20) is read by global_router"), std::string::npos);
}

TEST(Flow_steps, MissingEntryAndUnknownStep) {
  const auto w = fresh_dir("missing");
  Workdir_steps s(w, Mode::light, {}, opts(), "salts");
  try {
    (void)s.load_entry("final_plan.clock_tree");
    FAIL();
  } catch (const Step_error& e) {
    EXPECT_EQ(e.cls, "checkpoint");
    EXPECT_NE(e.hint.find("lhd.steps=light"), std::string::npos);
  }
  EXPECT_THROW((void)s.dir("pass.nope"), Step_error);
}

// The step names before the category grouping are refused with the name that replaced them.
TEST(Flow_steps, RetiredStepNames) {
  EXPECT_EQ(retired_step("pass.place.final_legalize"), "global_router");
  EXPECT_EQ(retired_step("pass.pcrs.clock.final"), "final_plan.clock_tree");
  EXPECT_EQ(retired_step("pass.route"), "detail_router.route");
  EXPECT_EQ(retired_step("pass.timing"), "signoff.timing");
  EXPECT_EQ(retired_step("pass.place.save"), "physical_cache.store");
  EXPECT_TRUE(retired_step("global_router").empty());
  for (const auto& d : table()) {
    EXPECT_TRUE(retired_step(d.name).empty()) << d.name;
    EXPECT_EQ(find(d.name), &d);
  }
  const auto w = fresh_dir("retired");
  Workdir_steps s(w, Mode::light, {}, opts(), "salts");
  try {
    (void)s.dir("pass.route.timing");
    FAIL();
  } catch (const Step_error& e) {
    EXPECT_NE(std::string(e.what()).find("detail_router.timing"), std::string::npos) << e.what();
  }
}

TEST(Flow_steps, HashesAreContentOnly) {
  const auto w = fresh_dir("hash");
  write(w / "a/x", "1");
  write(w / "a/y/z", "2");
  write(w / "b/x", "1");
  write(w / "b/y/z", "2");
  EXPECT_EQ(hash_path(w / "a"), hash_path(w / "b"));
  write(w / "b/y/z", "3");
  EXPECT_NE(hash_path(w / "a"), hash_path(w / "b"));
  EXPECT_EQ(hash_path(w / "none"), 0u);
  EXPECT_NE(binary_hash(), 0u);
}

// R0: a step left by an exception is recorded failed (Step_scope, or its marker phase unwinding), never after the --until
// stop, never a step a restart restores; the result.json "steps" member reports the plan, a partial run and each status.
TEST(Flow_steps, FailedStepsAndSummary) {
  const auto w = fresh_dir("failed");
  {
    Workdir_steps s(w, Mode::light, {}, opts(), "salts");
    set_current(&s);
    s.note_phase("lg.save", 1);
    {
      Step_scope ok("final_plan.optimize");
      ok.done({
          {"cells", 3}
      });
    }
    try {
      Step_scope scope("global_router");
      throw std::runtime_error("boom");
    } catch (const std::runtime_error&) {
    }
    s.note_phase_failed("detail_router.route");
    {
      Step_scope unused("detail_router.timing");
    }  // left normally without done(): skipped by close()
    s.close(false);
    const auto summary = s.summary_json({});
    EXPECT_NE(summary.find(R"("step":"final_plan.optimize","status":"done")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"global_router","status":"failed")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"detail_router.route","status":"failed")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"detail_router.timing","status":"missing")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("partial":false)"), std::string::npos) << summary;
    set_current(nullptr);
  }
  EXPECT_NE(Workdir_steps::list(w).find("failed"), std::string::npos);
  // after the --until stop, unwinding is not a failure
  {
    Run_plan plan;
    plan.until = "pass.abc";
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    set_current(&s);
    s.note_phase("pass.abc", 1);
    try {
      Step_scope scope("final_plan.optimize");
      s.stop_after("pass.abc");
    } catch (const Stop_after& stop) {
      EXPECT_EQ(stop.step, "pass.abc");
    }
    s.note_phase_failed("fp_plan.frame");
    s.close(false);
    const auto summary = s.summary_json("pass.abc");
    EXPECT_NE(summary.find(R"("partial":true,"stopped_after":"pass.abc")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"final_plan.optimize","status":"done")"), std::string::npos) << summary;  // kept
    EXPECT_EQ(summary.find(R"("step":"fp_plan.frame","status":"failed")"), std::string::npos) << summary;
    set_current(nullptr);
  }
  // a restart never records a step before its --from step as failed
  {
    Run_plan plan;
    plan.from = plan.until = "signoff.timing";
    plan.only = true;
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    s.note_phase_failed("pass.abc");
    EXPECT_NE(s.summary_json({}).find(R"("step":"pass.abc","status":"done")"), std::string::npos);
  }
  // without a current Workdir_steps (lhd.steps=off) a Step_scope does nothing
  EXPECT_EQ(current(), nullptr);
  {
    Step_scope off("final_plan.optimize");
    off.done();
  }
}

// A failure the flow caught and recovered from: the phase's later normal end records the step done.
TEST(Flow_steps, RecoveredFailureEndsDone) {
  const auto w = fresh_dir("recovered");
  Workdir_steps s(w, Mode::light, {}, opts(), "salts");
  s.note_phase_failed("detail_router.route");
  EXPECT_NE(s.summary_json({}).find(R"("step":"detail_router.route","status":"failed")"), std::string::npos);
  s.note_phase("detail_router.route", 5);
  EXPECT_NE(s.summary_json({}).find(R"("step":"detail_router.route","status":"done")"), std::string::npos);
  s.note_phase_failed("detail_router.route");  // a done step stays done
  EXPECT_NE(s.summary_json({}).find(R"("step":"detail_router.route","status":"done")"), std::string::npos);
}

// Group 4: a step without its own entry starts at the nearest restart point before it; the front end reruns.
TEST(Flow_steps, RestartPoints) {
  ASSERT_NE(restart_point("fp_plan.buffer_cleanup"), nullptr);
  EXPECT_EQ(restart_point("fp_plan.buffer_cleanup")->name, "fp_plan.boundary_resynth");
  EXPECT_EQ(restart_point("fp_plan.net_weights")->name, "fp_plan.boundary_resynth");
  EXPECT_EQ(restart_point("fp_plan.frame")->name, "fp_plan.frame");
  EXPECT_EQ(restart_point("150")->name, "final_plan.virtual_buffers");
  EXPECT_TRUE(restart_point("pass.abc")->rerun);
  EXPECT_TRUE(restart_point("compile")->rerun);
  EXPECT_FALSE(restart_point("final_plan.optimize")->rerun);
  EXPECT_EQ(restart_point("pass.nope"), nullptr);
}

// The outputs of the recorded command when the run starts again at `from` and stops after `until`.
TEST(Flow_steps, RestartOutputs) {
  constexpr auto write = Output::write, keep = Output::keep, stale = Output::stale;
  struct Row {
    std::string_view kind;
    bool mapped;
    std::string_view from, until;
    Output expected;
  };
  for (const auto& row : {
           // the netlist or layout of the whole run
           Row{ "verilog", false, "fp_plan.frame",              "", write},
           Row{      "lg", false,       "compile",              "", write},
           Row{     "def", false,              "",       "compile", write},
           // the synthesis netlist: each run that maps exports it
           Row{"synth-lg", false,       "compile",              "", write},
           Row{"synth-lg", false,     "pass.bsyn",              "", write},
           Row{"synth-lg", false,              "",      "pass.abc", write},
           Row{"synth-lg", false, "fp_plan.frame",              "",  keep},
           Row{"synth-lg", false,           "120",              "",  keep},
           // the same netlist in an output that a longer run would fill with another one
           Row{ "verilog",  true,       "compile",      "pass.abc", write},
           Row{      "lg",  true,    "pass.color",            "30", write},
           Row{ "verilog",  true,      "pass.abc",              "", stale},
           Row{      "lg",  true,              "", "fp_plan.frame", stale},
           Row{ "verilog",  true, "fp_plan.frame",              "",  keep},
           Row{      "lg",  true, "global_router",              "",  keep},
  }) {
    EXPECT_TRUE(restart_output(row.kind, row.mapped, row.from, row.until) == row.expected)
        << row.kind << ' ' << row.mapped << " from '" << row.from << "' until '" << row.until << "'";
  }
}
