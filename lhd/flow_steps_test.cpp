// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// Check the step table, manifests, entry checkpoints and restart validation
// (options read before the step, file hashes, generations, binary), with no flow run.
#include "flow_steps.hpp"

#include <fstream>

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
      {                      "synth.route.seed",       "1000"},
      {               "synth.route.hold_repair",       "true"},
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
  EXPECT_NE(restartable_names().find("pass.pcrs.clock.final (170)"), std::string::npos);
  EXPECT_NE(restartable_names().find("pass.timing (240)"), std::string::npos);
}

TEST(Flow_steps, OptionReaders) {
  EXPECT_EQ(option_reader("synth.route").first_reader, "compile");
  EXPECT_EQ(option_reader("synth.route.seed").first_reader, "pass.route");
  EXPECT_EQ(option_reader("synth.route.hold_repair").first_reader, "pass.route.hold_repair");
  EXPECT_EQ(option_reader("synth.route.hi_cost").first_reader, "pass.place.final_legalize");
  EXPECT_EQ(option_reader("synth.route.layers").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.route.trunk_min_rows").first_reader, "pass.place.final_legalize");
  EXPECT_EQ(option_reader("synth.clock.route_trunk_discount").first_reader, "pass.place.final_legalize");
  EXPECT_EQ(option_reader("synth.route.timing_coupling").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.route_stage").first_reader, "pass.place.final_legalize");
  EXPECT_EQ(option_reader("synth.place.gp_seed").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.tree").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.tree.leaf_fanout").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.gate_flatten").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.quadratic_seed").first_reader, "pass.place.io_resynth");
  EXPECT_EQ(option_reader("synth.clock.gate").first_reader, "compile");  // synthesis clock gating
  EXPECT_EQ(option_reader("synth.place.utilization").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.place.area_search.start").first_reader, "pass.abc");
  EXPECT_EQ(option_reader("synth.liberty").first_reader, "compile");  // unlisted: the first step
  EXPECT_EQ(option_reader("lhd.stats").cls, Option_class::nonsemantic);
  // what pass.timing depends on: everything read before it, never the statistics switch
  const auto before = options_before(opts(), find("pass.timing")->ordinal, false);
  EXPECT_EQ(before.size(), 4u);
  // what pass.route depends on (exclusive): not its own seed, not hold repair
  const auto route = options_before(opts(), find("pass.route")->ordinal, false);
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
  EXPECT_TRUE(fs::is_regular_file(w / "steps/240-pass.timing/manifest.json"));
}

TEST(Flow_steps, EntryRoundTripAndValidation) {
  const auto w = fresh_dir("entry");
  const auto net = w / "synth/net/body.bin";
  write(net, "graph-v1");
  {
    Workdir_steps s(w, Mode::light, {}, opts(), "salts");
    s.note_phase("lg.save", 1);
    write(s.entry_dir("pass.timing") / "frame.txt", "frame");
    s.save_entry("pass.timing",
                 {
                     {    "frame.txt", false},
                     {w / "synth/net",  true}
    },
                 R"({"x":1})");
    s.note_phase("pass.timing", 1);
    s.close(true);
  }
  Run_plan plan;
  plan.from = plan.until = "pass.timing";
  plan.only = true;
  // same options: loads, with the state verbatim
  {
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    EXPECT_TRUE(s.before_from("pass.route"));
    EXPECT_FALSE(s.before_from("pass.timing"));
    const auto loaded = s.load_entry("pass.timing");
    EXPECT_EQ(loaded.state, "{\"x\":1}\n");
    EXPECT_FALSE(loaded.binary_differs);
    EXPECT_NO_THROW(s.stop_after("pass.route.hold_repair"));
    EXPECT_THROW(s.stop_after("pass.timing"), Stop_after);
  }
  // R5: an option read before the step changed: refused, naming the key and its first reader
  {
    Workdir_steps s(w, Mode::light, plan, opts("2"), "salts");
    try {
      (void)s.load_entry("pass.timing");
      FAIL() << "accepted a changed option";
    } catch (const Step_error& e) {
      EXPECT_EQ(e.cls, "checkpoint");
      EXPECT_NE(std::string(e.what()).find("synth.place.legroute.plan.local_rounds=2"), std::string::npos) << e.what();
      EXPECT_NE(std::string(e.what()).find("pass.place.io_resynth"), std::string::npos) << e.what();
      EXPECT_NE(e.hint.find("rerun from pass.place.io_resynth"), std::string::npos) << e.hint;
    }
  }
  // a nonsemantic option may change
  {
    auto o = opts();
    o.back().second = "false";
    Workdir_steps s(w, Mode::light, plan, o, "salts");
    EXPECT_NO_THROW((void)s.load_entry("pass.timing"));
  }
  // a referenced file changed after the entry: stale
  write(net, "graph-v2");
  {
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    EXPECT_THROW((void)s.load_entry("pass.timing"), Step_error);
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
      (void)s.load_entry("pass.timing");
      FAIL() << "accepted a stale entry";
    } catch (const Step_error& e) {
      EXPECT_NE(std::string(e.what()).find("pass.abc ran again"), std::string::npos) << e.what();
    }
  }
  // the list shows steps after the rerun one as stale
  EXPECT_NE(Workdir_steps::list(w).find("stale"), std::string::npos);
}

TEST(Flow_steps, MissingEntryAndUnknownStep) {
  const auto w = fresh_dir("missing");
  Workdir_steps s(w, Mode::light, {}, opts(), "salts");
  try {
    (void)s.load_entry("pass.pcrs.clock.final");
    FAIL();
  } catch (const Step_error& e) {
    EXPECT_EQ(e.cls, "checkpoint");
    EXPECT_NE(e.hint.find("lhd.steps=light"), std::string::npos);
  }
  EXPECT_THROW((void)s.dir("pass.nope"), Step_error);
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
      Step_scope ok("pass.place.optimize");
      ok.done({
          {"cells", 3}
      });
    }
    try {
      Step_scope scope("pass.place.final_legalize");
      throw std::runtime_error("boom");
    } catch (const std::runtime_error&) {
    }
    s.note_phase_failed("pass.route");
    {
      Step_scope unused("pass.route.timing");
    }  // left normally without done(): skipped by close()
    s.close(false);
    const auto summary = s.summary_json({});
    EXPECT_NE(summary.find(R"("step":"pass.place.optimize","status":"done")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"pass.place.final_legalize","status":"failed")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"pass.route","status":"failed")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"pass.route.timing","status":"missing")"), std::string::npos) << summary;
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
      Step_scope scope("pass.place.optimize");
      s.stop_after("pass.abc");
    } catch (const Stop_after& stop) {
      EXPECT_EQ(stop.step, "pass.abc");
    }
    s.note_phase_failed("pass.place");
    s.close(false);
    const auto summary = s.summary_json("pass.abc");
    EXPECT_NE(summary.find(R"("partial":true,"stopped_after":"pass.abc")"), std::string::npos) << summary;
    EXPECT_NE(summary.find(R"("step":"pass.place.optimize","status":"done")"), std::string::npos) << summary;  // kept
    EXPECT_EQ(summary.find(R"("step":"pass.place","status":"failed")"), std::string::npos) << summary;
    set_current(nullptr);
  }
  // a restart never records a step before its --from step as failed
  {
    Run_plan plan;
    plan.from = plan.until = "pass.timing";
    plan.only = true;
    Workdir_steps s(w, Mode::light, plan, opts(), "salts");
    s.note_phase_failed("pass.abc");
    EXPECT_NE(s.summary_json({}).find(R"("step":"pass.abc","status":"done")"), std::string::npos);
  }
  // without a current Workdir_steps (lhd.steps=off) a Step_scope does nothing
  EXPECT_EQ(current(), nullptr);
  {
    Step_scope off("pass.place.optimize");
    off.done();
  }
}

// A failure the flow caught and recovered from: the phase's later normal end records the step done.
TEST(Flow_steps, RecoveredFailureEndsDone) {
  const auto w = fresh_dir("recovered");
  Workdir_steps s(w, Mode::light, {}, opts(), "salts");
  s.note_phase_failed("pass.route");
  EXPECT_NE(s.summary_json({}).find(R"("step":"pass.route","status":"failed")"), std::string::npos);
  s.note_phase("pass.route", 5);
  EXPECT_NE(s.summary_json({}).find(R"("step":"pass.route","status":"done")"), std::string::npos);
  s.note_phase_failed("pass.route");  // a done step stays done
  EXPECT_NE(s.summary_json({}).find(R"("step":"pass.route","status":"done")"), std::string::npos);
}

// Group 4: a step without its own entry starts at the nearest restart point before it; the front end reruns.
TEST(Flow_steps, RestartPoints) {
  ASSERT_NE(restart_point("pass.place.buffer_cleanup"), nullptr);
  EXPECT_EQ(restart_point("pass.place.buffer_cleanup")->name, "pass.place.io_resynth");
  EXPECT_EQ(restart_point("pass.place.post_synth_timing")->name, "pass.place.io_resynth");
  EXPECT_EQ(restart_point("pass.place")->name, "pass.place");
  EXPECT_EQ(restart_point("150")->name, "pass.place.virtual_buffers");
  EXPECT_TRUE(restart_point("pass.abc")->rerun);
  EXPECT_TRUE(restart_point("compile")->rerun);
  EXPECT_FALSE(restart_point("pass.place.optimize")->rerun);
  EXPECT_EQ(restart_point("pass.nope"), nullptr);
}
