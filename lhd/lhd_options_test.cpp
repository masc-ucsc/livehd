// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <regex>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "core/metadata.hpp"
#include "diag.hpp"
#include "gtest/gtest.h"
#include "lhd.hpp"
#include "lhd_kernel_internal.hpp"
#include "node_util.hpp"
#include "pass.hpp"
#include "synth_policy.hpp"

TEST(LhdOptions, HierarchyPostorderStaysInsideSelectedTop) {
  const absl::flat_hash_map<std::string, std::vector<std::string>> children{
      {      "top", {"left", "right"}},
      {     "left",          {"leaf"}},
      {    "right",   {"leaf", "top"}},
      {"unrelated",     {"elsewhere"}}
  };
  EXPECT_EQ(lhd::postorder_sub_hierarchy(children, "top"), (std::vector<std::string>{"leaf", "left", "right", "top"}));
  EXPECT_EQ(lhd::postorder_sub_hierarchy(children, "leaf"), (std::vector<std::string>{"leaf"}));
}

TEST(LhdOptions, ConsumersRejectUnresolvedDriverWidths) {
  (void)lhd::list_set_options();
  hhds::GraphLibrary library;
  auto io = library.create_io("unsized_consumer_input");
  io->add_output("o", 1);
  auto graph = io->create_graph();
  auto cell = livehd::graph_util::create_typed_node(*graph, Ntype_op::Or);
  livehd::graph_util::create_const(*graph, *Dlop::create_integer(5)).connect_sink(cell.create_sink_pin(0));
  cell.create_driver_pin(0).connect_sink(graph->get_output_pin("o"));
  Eprp_var var;
  var.add(graph);
  auto& sink = livehd::diag::sink();
  sink.set_human_stderr(false);
  for (const auto method : {"pass.abc", "pass.bsyn", "pass.lec", "pass.formal", "inou.cgen.verilog"}) {
    sink.clear();
    lhd::Options opts;
    opts.workdir = "width_guard_logs";
    lhd::Result result;
    try {
      lhd::run_step(method, var, {}, opts, result);
      FAIL() << method << " consumed an unsized cell";
    } catch (const lhd::Lhd_error& error) {
      EXPECT_EQ(error.cls, "internal") << method;
      EXPECT_NE(error.msg.find("unresolved width"), std::string::npos) << method;
    }
    ASSERT_FALSE(sink.records().empty());
    EXPECT_EQ(sink.records().back().code, "graph-width-unresolved") << method;
  }
  sink.clear();
}

TEST(LhdOptions, AutomaticPlacementDensityStaysBelowHardCapAfterRestartSerialization) {
  EXPECT_DOUBLE_EQ(lhd::placement_search_density(.6, .8), .65);
  for (double cap : {.8, .999, 1.0}) {
    for (double utilization : {.7, .95, .99}) {
      const auto target = lhd::placement_search_density(utilization, cap);
      // The kernel feeds this text back through --set for each core-search step.
      const auto restored = std::stod(std::format("{:.17g}", target));
      EXPECT_DOUBLE_EQ(restored, target);
      EXPECT_GT(restored, 0);
      EXPECT_LT(restored, cap);
      EXPECT_LE(restored, utilization + .05);
      if (utilization + .05 >= cap) {
        EXPECT_DOUBLE_EQ(std::nextafter(restored, cap), cap);
      }
    }
  }
  for (double invalid : {0.0, -1.0, 1.01, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_THROW(lhd::placement_search_density(.99, invalid), lhd::Lhd_error);
    EXPECT_THROW(lhd::placement_search_density(invalid, 1), lhd::Lhd_error);
  }
  EXPECT_THROW(lhd::placement_search_density(.99, std::numeric_limits<double>::denorm_min()), lhd::Lhd_error);
}

TEST(LhdOptions, TuneAndLearnModes) {
  const auto listed = lhd::list_set_options();
  for (const std::string name : {"synth.tune", "synth.place.tune", "synth.place.learn", "synth.place.legroute.plan.learn", "synth.place.virtual_buffers.learn",
                                 "sim.learn", "formal.lec.learn"}) {
    SCOPED_TRACE(name);
    const auto row = std::ranges::find_if(listed, [&](const auto& o) { return o.name == name; });
    ASSERT_NE(row, listed.end());
    EXPECT_EQ(row->default_value, "auto");
    lhd::Options opts;
    opts.command = name.starts_with("synth.") ? "synth" : name.starts_with("sim.") ? "sim" : "lec";
    for (const auto* value : {"auto", "on", "off"}) {
      opts.sets = {
          {name, value}
      };
      EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
    }
    for (const auto* value : {"true", "false", "invalid"}) {
      opts.sets = {
          {name, value}
      };
      EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
    }
  }
  EXPECT_EQ(lhd::retired_set_hint("sim", "tune.profile"), "use --set sim.learn=auto|on|off");
}

TEST(LhdOptions, EachMapperReadsItsOwnOptions) {
  lhd::Options opts;
  opts.sets = {
      {       "pass.abc.flow", "resyn2"},
      {    "synth.area_relax",      "7"},
      {"synth.backsynth.seed",  "clean"},
      { "synth.boundary_bits",  "false"},
      {         "synth.adder",    "cla"}
  };
  Eprp_var::Eprp_dict abc, bsyn;
  lhd::merge_mapper_sets(opts, "pass.abc", abc);
  lhd::merge_mapper_sets(opts, "pass.bsyn", bsyn);
  EXPECT_EQ(abc.at("flow"), "resyn2");
  EXPECT_EQ(abc.at("area_relax"), "7");
  EXPECT_FALSE(abc.contains("seed"));
  EXPECT_EQ(bsyn.at("seed"), "clean");
  for (const auto* key : {"flow", "area_relax", "boundary", "io_load", "threads", "tune_profile"}) {
    EXPECT_FALSE(bsyn.contains(key)) << key;
  }
  EXPECT_EQ(abc.at("adder"), "cla");
  EXPECT_EQ(bsyn.at("adder"), "cla");
  EXPECT_EQ(abc.at("boundary_bits"), "false");
  EXPECT_EQ(bsyn.at("boundary_bits"), "false");
}

// satopt is opt-in for every command. An explicit pass.satopt always wins;
// mappers get no satopt labels (they map what compile produced).
TEST(LhdOptions, SatoptCommandDefaultsAndExplicitOverrides) {
  for (const auto& [command, subcommand] : std::vector<std::pair<std::string, std::string>>{
           {"compile",       ""},
           {    "sim",       ""},
           { "formal", "verify"},
           {    "lec",       ""},
           {  "synth",       ""},
           {   "pass",    "abc"},
           {   "pass",   "bsyn"}
  }) {
    lhd::Options opts;
    opts.command = command;
    if (!subcommand.empty()) {
      opts.files.push_back(subcommand);
    }
    SCOPED_TRACE(command + " " + subcommand);
    EXPECT_FALSE(lhd::satopt_setting(opts).has_value());
    EXPECT_FALSE(lhd::satopt_during_compile(opts));
    for (const auto value : {"false", "true"}) {
      opts.sets.emplace_back("pass.satopt", value);
      EXPECT_EQ(lhd::satopt_setting(opts), std::string_view{value} == "true");
      EXPECT_EQ(lhd::satopt_during_compile(opts), std::string_view{value} == "true");
      if (command == "synth" || command == "pass") {
        Eprp_var::Eprp_dict labels;
        lhd::merge_mapper_sets(opts, subcommand == "bsyn" ? "pass.bsyn" : "pass.abc", labels);
        EXPECT_FALSE(labels.contains("satopt"));
      }
    }
  }
  const auto listed = lhd::list_set_options();
  const auto option = std::find_if(listed.begin(), listed.end(), [](const auto& o) { return o.name == "pass.satopt"; });
  ASSERT_NE(option, listed.end());
  EXPECT_EQ(option->default_value, "false");
}

TEST(LhdOptions, RemovedMapperNamespacesNameTheReplacement) {
  lhd::Options opts;
  opts.command = "synth";
  const auto refused = [&](const std::string& key, const std::string& value) {
    opts.sets = {
        {key, value}
    };
    try {
      lhd::check_known_set_passes(opts);
      ADD_FAILURE() << key << " accepted";
    } catch (const lhd::Lhd_error& e) {
      return e.msg + e.hint;
    }
    return std::string{};
  };
  EXPECT_NE(refused("pass.usyn.sharing_fanout", "0").find("pass.bsyn.sharing_fanout=0"), std::string::npos);
  EXPECT_NE(refused("pass.usyn.tmap_sharing_fanout", "0").find("pass.bsyn.sharing_fanout=0"), std::string::npos);
  EXPECT_NE(refused("pass.usyn.tmap_wire_cost", "5").find("synth.tmap_wire_cost=5"), std::string::npos);
  EXPECT_NE(refused("pass.backsynth.topology", "best").find("rewritten, mixed or xag"), std::string::npos);
  EXPECT_NE(refused("pass.backsynth.seed", "raw").find("balanced, clean or native"), std::string::npos);
  EXPECT_NE(refused("pass.backsynth.seed", "clean").find("synth.backsynth.seed=clean"), std::string::npos);
  EXPECT_EQ(refused("pass.usyn.tmap", "none").find("pass.bsyn.tmap"), std::string::npos);
  EXPECT_NE(refused("pass.backsynth.topology", "xag").find("pass.bsyn"), std::string::npos);
  EXPECT_NE(refused("pass.bsyn.seed", "clean").find("synth.backsynth.seed"), std::string::npos);
  EXPECT_NE(refused("synth.mapper", "usyn").find("bsyn"), std::string::npos);
  opts.sets = {
      {"pass.bsyn.topology", "xag"},
      {      "synth.mapper", "abc"}
  };
  EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  EXPECT_NE(refused("pass.backsynth.topology", "rewritten").find("pass.bsyn.topology=rewritten"), std::string::npos);
}

TEST(LhdOptions, SynthCommandAndPassKeepSeparateNamespaces) {
  EXPECT_EQ(lhd::canonical_set_key("synth.route.hold_target_percent", "synth"), "synth.dr.hold_target_percent");
  EXPECT_EQ(lhd::canonical_set_key("synth.route.layers", "synth"), "synth.route.layers");
  EXPECT_EQ(lhd::canonical_set_key("synth.place.route.layer_adjustment", "synth"), "synth.gr.layer_adjustment");
  EXPECT_EQ(lhd::canonical_set_key("synth.place.ignore_tie", "synth"), "synth.place.debug_allow_no_tie_cell");
  EXPECT_EQ(lhd::canonical_set_key("lhd.synth.rcx_rules", "synth"), "synth.rcx_rules");
  EXPECT_EQ(lhd::canonical_set_key("synth.dr.rcx", "synth"), "synth.dr.spef");
  EXPECT_EQ(lhd::canonical_set_key("synth.potato", "synth"), "synth.potato");
  EXPECT_EQ(lhd::canonical_set_key("synth.mapper", "pass.bsyn"), "synth.mapper");
  EXPECT_EQ(lhd::canonical_set_key("topology", "pass.bsyn"), "pass.bsyn.topology");
  EXPECT_EQ(lhd::canonical_set_key("pass.usyn.recipes", "synth"), "pass.usyn.recipes");
  // The renamed namespace stays verbatim so it reaches its directed error.
  EXPECT_EQ(lhd::canonical_set_key("pass.synth.support", "synth"), "pass.synth.support");
  EXPECT_FALSE(lhd::retired_set_hint("pass.bsyn", "out").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.bsyn", "threads").empty());
  // Retired synth.* keys (the hint, not the generic unknown-flag error).
  for (const auto* flag : {"partition", "stop_mux", "stop_arith", "stop_cmp", "stop_shift", "place.threads", "place.wire_rc", "place.tech_rc", "opentimer",
                           "place.reset_fanout"}) {
    EXPECT_FALSE(lhd::retired_set_hint("synth", flag).empty()) << flag;
  }
  EXPECT_FALSE(lhd::retired_set_hint("pass.abc", "threads").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.abc", "qor").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.abc", "memory_max_bits").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.bsyn", "memory_max_bits").empty());
  EXPECT_FALSE(lhd::retired_set_hint("synth", "memory.min_bits").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.abc", "memory").empty());
  EXPECT_FALSE(lhd::retired_set_hint("pass.bsyn", "memory").empty());
  // Region inputs are always fanout-treed: the switch is retired under every spelling.
  EXPECT_NE(lhd::retired_set_hint("synth", "boundary_buffer").find("always fanout-treed"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("pass.abc", "boundary_buffer").find("always fanout-treed"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("pass.bsyn", "boundary_buffer").find("always fanout-treed"), std::string_view::npos);
  for (const auto* flag : {"place.resize.gp", "place.resize.gp_margin", "place.resize.gp_trials"}) {
    EXPECT_FALSE(lhd::retired_set_hint("synth", flag).empty()) << flag;
  }
}

// Keep the full retired-option matrix in one process. The CLI integration
// test separately checks the result envelope and --config plumbing.
TEST(LhdOptions, RetiredLabelsAreHiddenAndRejected) {
  const auto listed = lhd::list_set_options();
  for (const std::string key : {
           "compile.cgen.verbose",
           "formal.lean.normalize",
           "pass.semdiff.alg",
           "pass.semdiff.verbose",
           "pass.color.compact",
           "sim.flatten",
           "compile.formal.enabled",
           "pass.abc.out",
           "pass.abc.satopt",
           "pass.bsyn.satopt",
           "pass.partition.out",
           "pass.liberty.out",
           "pass.single_edge.out",
           "compile.yosys.frontend",
           "compile.slang.defines",
           "compile.slang.includes",
           "compile.slang.undefines",
           "pass.abc.small_flow",
           "pass.abc.small_ge",
           "pass.abc.small_min_ge",
           "pass.abc.ctrl_flow",
           "pass.abc.ctrl_area_relax",
           "pass.abc.ctrl_time_budget_ms",
           "compile.yosys.abc",
           "compile.yosys.techmap",
           "compile.yosys.elab_top",
           "compile.yosys.rename_top",
           "compile.formal.active",
           "compile.formal.hier_preflight",
           "compile.upass.import_defer",
           "compile.upass.dce",
           "compile.upass.inherit",
           "compile.upass.preserve_param_provenance",
           "compile.upass.ssa_stream",
           "compile.slang.slang_flags",
           "compile.yosys.slang_flags",
           "pass.abc.stats",
           "pass.color.stats",
           "pass.opentimer.stats",
           "pass.semdiff.stats",
           "formal.stats",
           "upass.dce",
           "pass.formal.active",
           "cgen.verbose",
       }) {
    SCOPED_TRACE(key);
    EXPECT_TRUE(std::none_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == key; }));
    std::vector<std::string> args{"lhd", "compile", "unused.prp", "--set", key + "=1"};
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    try {
      const auto opts = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
      lhd::check_known_set_passes(opts);
      FAIL() << "retired option was accepted";
    } catch (const lhd::Lhd_error& error) {
      EXPECT_EQ(error.cls, "usage");
      EXPECT_NE(error.msg.find("no longer a public option"), std::string::npos) << error.msg;
      EXPECT_FALSE(error.hint.empty());
    }
  }
}

// These controls are implemented by the refactored chunked-WF emitter.
TEST(LhdOptions, LeanChunkControlsAreListedAndAccepted) {
  const auto listed = lhd::list_set_options();
  for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
           { "formal.lean.cert_chunk_size",    "2"},
           {"formal.lean.cert_chunk_limit",    "1"},
           {"formal.lean.cert_wf_fallback", "fail"}
  }) {
    SCOPED_TRACE(key);
    EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == key; }));
    std::vector<std::string> args{"lhd", "compile", "unused.prp", "--set", key + "=" + value};
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    const auto opts = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
    EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  }
}

TEST(LhdOptions, LongOptionsAcceptEqualsSpelling) {
  const auto parse = [](std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    return lhd::parse_args(static_cast<int>(argv.size()), argv.data());
  };
  const auto spaced = parse({"lhd", "list", "options", "--diag-fmt", "pretty", "--top", "alu"});
  const auto joined = parse({"lhd", "list", "options", "--diag-fmt=pretty", "--top=alu"});
  EXPECT_EQ(joined.diag_fmt, lhd::Diag_fmt::pretty);
  EXPECT_EQ(joined.diag_fmt, spaced.diag_fmt);
  EXPECT_EQ(joined.top, "alu");
  EXPECT_EQ(joined.command, "list");

  // Only the first `=` splits: the value keeps its own `=`.
  const auto set = parse({"lhd", "compile", "unused.prp", "--set=synth.adder=cla"});
  ASSERT_FALSE(set.sets.empty());
  EXPECT_EQ(set.sets.back().second, "cla");

  EXPECT_EQ(parse({"lhd", "tool", "tree", "--hier=2"}).tool_hier, 2);
  EXPECT_EQ(parse({"lhd", "compile", "unused.prp", "--top="}).top, "");

  // A boolean flag rejects an inline value rather than ignoring it.
  EXPECT_THROW(parse({"lhd", "list", "options", "--verbose=yes"}), lhd::Lhd_error);
  EXPECT_THROW(parse({"lhd", "list", "options", "--diag-fmt=bogus"}), lhd::Lhd_error);
  // After `--` tokens stay raw.
  const auto raw = parse({"lhd", "compile", "unused.v", "--", "--top=x"});
  ASSERT_EQ(raw.raw_args.size(), 1u);
  EXPECT_EQ(raw.raw_args[0], "--top=x");
}

TEST(LhdOptions, HelpDoesNotAdvertiseRemovedLecNamespace) {
  const std::regex removed{R"((^|[^.a-z_])lec\.flag|--set lec\.|legacy lec\.)"};
  for (const auto& command : std::vector<std::vector<std::string>>{
           {"describe", "lec"},
           {"describe", "formal"},
           {"describe", "formal verify"},
           {"lec", "--help"},
           {"formal", "verify", "--help"},
           {"help", "formal"},
           {"help"}
  }) {
    for (const auto* format : {"pretty", "jsonl"}) {
      auto args = command;
      args.insert(args.begin(), "lhd");
      args.insert(args.end(), {"--diag-fmt", format});
      std::vector<char*> argv;
      for (auto& arg : args) {
        argv.push_back(arg.data());
      }
      SCOPED_TRACE(command.front());
      SCOPED_TRACE(format);
      const auto opts = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
      ASSERT_TRUE(lhd::is_meta_command(opts));
      testing::internal::CaptureStdout();
      testing::internal::CaptureStderr();
      const auto status = lhd::run_meta_command(opts);
      const auto out = testing::internal::GetCapturedStdout() + testing::internal::GetCapturedStderr();
      EXPECT_EQ(status, 0) << out;
      EXPECT_FALSE(std::regex_search(out, removed)) << out;
    }
  }
}

// Every source attribute `::[synth.K=V]` has a same-named `synth.K` option, and
// `lhd describe synth.K` says it is also an attribute; options that exist only as
// attributes are registered. The registry is also what validate() accepts.
TEST(LhdOptions, SynthAttributesAreOptions) {
  const auto listed = lhd::list_set_options();
  const auto find = [&](const std::string& name) { return std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; }); };
  for (const auto& attr : livehd::synth_attr::kAttributes) {
    SCOPED_TRACE(std::string(attr.key));
    const auto it = find("synth." + std::string(attr.key));
    ASSERT_NE(it, listed.end()) << "attribute synth." << attr.key << " has no synth." << attr.key << " option";
    EXPECT_NE(it->help.find("source attribute"), std::string::npos) << it->help;
    EXPECT_NO_THROW(livehd::synth_attr::validate(attr.key, attr.sample));
  }
  EXPECT_THROW(livehd::synth_attr::validate("not_an_attribute", "1"), std::invalid_argument);
  // The reverse: a source-only option must be a registered attribute.
  for (const auto& opt : lhd::kSynthSetOptions) {
    if (opt.kind != lhd::Synth_set_option::Kind::source_only) {
      continue;
    }
    const auto& attrs = livehd::synth_attr::kAttributes;
    EXPECT_NE(std::find_if(std::begin(attrs), std::end(attrs), [&](const auto& a) { return a.key == opt.name; }), std::end(attrs))
        << "source-only option synth." << opt.name << " is not a registered attribute";
  }
  // --set of a source-only attribute is a usage error that names the attribute form.
  lhd::Options opts;
  opts.command = "synth";
  opts.sets.emplace_back("synth.color", "x");
  EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
}

// synth.delay_frac turns a fraction of the SDC clock period into the ABC budget, so
// one setting serves designs with different clocks. An explicit synth.delay wins;
// an explicit fraction with a missing or unresolvable period is a usage error.
TEST(LhdOptions, SdcGeneratedClocksAreNotCreditedToTheirSource) {
  const auto path = ::testing::TempDir() + "/generated.sdc";
  std::ofstream(path) << "create_clock -name a -period 10 [get_ports clk]\n"
                      << "create_generated_clock -name g -source [get_ports clk] -divide_by 2 [get_pins x/Q]\n"
                      << "create_generated_clock -name h -master_clock a -source [get_ports {clk}] -divide_by 2 [get_ports out]\n";
  const auto clocks = lhd::sdc_clocks(path);
  ASSERT_EQ(clocks.size(), 3);
  EXPECT_EQ(clocks[0].port, "clk");
  EXPECT_TRUE(clocks[0].port_resolved);
  EXPECT_EQ(clocks[1].name, "g");
  EXPECT_FALSE(clocks[1].port_resolved);  // defined on a pin, derived from the port
  EXPECT_EQ(clocks[2].name, "h");
  EXPECT_EQ(clocks[2].port, "out");
  EXPECT_TRUE(clocks[2].port_resolved);
}

TEST(LhdOptions, SynthDelayFractionScalesTheSdcClockPeriod) {
  const auto dir = ::testing::TempDir();
  {
    std::ofstream(dir + "/frac.sdc") << "current_design top\nset clk_period 900\nset clk_name clk\n"
                                     << "create_clock -name $clk_name -period $clk_period [get_ports clk]\n"
                                     << "create_clock -name slow -period 2000 [get_ports clk2]\n";
    std::ofstream(dir + "/frac_ps.lib") << "library (x) {\n  time_unit : \"1ps\";\n}\n";
    std::ofstream(dir + "/frac_ns.lib") << "library (x) {\n  time_unit : \"1ns\";\n}\n";
    std::ofstream(dir + "/frac_ns.sdc") << "create_clock -name clk -period 0.9 [get_ports clk]\n";
    std::ofstream(dir + "/frac_bad.sdc") << "create_clock -name clk -period $no_such_period [get_ports clk]\n";
    // The spelling of the benchmark files: the port and the period through variables, a computed waveform.
    std::ofstream(dir + "/frac_tcl.sdc") << "set clk_name core\nset clk_period [expr {400 + 500}]\nset clk_port [get_ports $clk_name]\n"
                                         << "create_clock -name $clk_name -period $clk_period -waveform [list 0 [expr $clk_period / 2]] $clk_port\n";
  }
  const auto merged = [&](std::vector<std::pair<std::string, std::string>> sets) {
    lhd::Options opts;
    for (auto& [k, v] : sets) {
      opts.sets.emplace_back(std::move(k), std::move(v));
    }
    Eprp_var::Eprp_dict labels;
    lhd::merge_mapper_sets(opts, "pass.abc", labels);
    return labels;
  };
  EXPECT_FALSE(merged({}).contains("delay"));
  // synth.fanout.trees=auto: the mapper builds no trees; synthesis builds the virtual node's balanced tree, which a placed
  // run bypasses into the virtual node.
  EXPECT_EQ(merged({}).at("fanout_trees"), "post");
  EXPECT_EQ(merged({
                       {"synth.place", "true"}
  })
                .at("fanout_trees"),
            "post");
  EXPECT_EQ(merged({
                       {       "synth.place",   "true"},
                       {"synth.fanout.trees", "mapper"}
  })
                .at("fanout_trees"),
            "mapper");
  EXPECT_EQ(merged({
                       {"synth.fanout.trees", "mapper"}
  })
                .at("fanout_trees"),
            "mapper");
  EXPECT_EQ(merged({
                       {    "synth.sdc",    dir + "/frac.sdc"},
                       {"synth.liberty", dir + "/frac_ps.lib"}
  })
                .at("delay"),
            "360.000");
  EXPECT_EQ(merged({
                       {  "synth.sdc", dir + "/frac.sdc"},
                       {"synth.delay",             "222"}
  })
                .at("delay"),
            "222");
  {
    // pass.bsyn reads the same synth.delay spelling as pass.abc.
    lhd::Options opts;
    opts.sets = {
        {    "synth.sdc",    dir + "/frac.sdc"},
        {"synth.liberty", dir + "/frac_ps.lib"},
        {  "synth.delay",                "222"}
    };
    Eprp_var::Eprp_dict labels;
    lhd::merge_mapper_sets(opts, "pass.bsyn", labels);
    EXPECT_EQ(labels.at("delay"), "222");
  }
  EXPECT_EQ(merged({
                       {       "synth.sdc",    dir + "/frac.sdc"},
                       {   "synth.liberty", dir + "/frac_ps.lib"},
                       {"synth.delay_frac",                "0.4"}
  })
                .at("delay"),
            "360.000");
  EXPECT_EQ(merged({
                       {       "synth.sdc", dir + "/frac_tcl.sdc"},
                       {   "synth.liberty",  dir + "/frac_ps.lib"},
                       {"synth.delay_frac",                 "0.5"}
  })
                .at("delay"),
            "450.000");
  {
    const auto clocks = lhd::sdc_clocks(dir + "/frac_tcl.sdc");
    ASSERT_EQ(clocks.size(), 1);
    EXPECT_EQ(clocks[0].name, "core");
    EXPECT_EQ(clocks[0].port, "core");
    EXPECT_TRUE(clocks[0].port_resolved);
    ASSERT_TRUE(clocks[0].waveform);
    EXPECT_DOUBLE_EQ((*clocks[0].waveform)[1], 450);
  }
  // A period is the number of the file, in double.
  EXPECT_EQ(lhd::sdc_clocks(dir + "/frac_ns.sdc").at(0).period.value(), 0.9);
  EXPECT_EQ(lhd::sdc_min_clock_period_ps(dir + "/frac_ns.sdc", dir + "/frac_ns.lib").value(), 0.9 * 1e3);
  const lhd::Options no_library;
  EXPECT_TRUE(lhd::liberty_option_files(no_library).empty());
  EXPECT_THROW(lhd::resolve_liberty(no_library), lhd::Lhd_error);
  // The SDC unit is the Liberty unit: 0.9 ns is 900 ps.
  EXPECT_EQ(merged({
                       {       "synth.sdc", dir + "/frac_ns.sdc"},
                       {   "synth.liberty", dir + "/frac_ns.lib"},
                       {"synth.delay_frac",                "0.5"}
  })
                .at("delay"),
            "450.000");
  EXPECT_EQ(merged({
                       {       "synth.sdc",    dir + "/frac.sdc"},
                       {   "synth.liberty", dir + "/frac_ps.lib"},
                       {"synth.delay_frac",                "0.4"},
                       {     "synth.delay",                "123"}
  })
                .at("delay"),
            "123");
  EXPECT_THROW(merged({
                   {"synth.delay_frac", "0.4"}
  }),
               lhd::Lhd_error);
  EXPECT_THROW(merged({
                   {       "synth.sdc", dir + "/frac_bad.sdc"},
                   {"synth.delay_frac",                 "0.4"}
  }),
               lhd::Lhd_error);
  EXPECT_THROW(merged({
                   {       "synth.sdc", dir + "/frac.sdc"},
                   {"synth.delay_frac",              "-1"}
  }),
               lhd::Lhd_error);
}

// A placed netlist goes to CTS: no mapper clock fanout tree unless the user asks for one.
TEST(LhdOptions, SynthPlaceTurnsOffTheMapperClockTree) {
  const auto merged = [](std::vector<std::pair<std::string, std::string>> sets, std::string_view method = "pass.abc") {
    lhd::Options opts;
    for (auto& [k, v] : sets) {
      opts.sets.emplace_back(std::move(k), std::move(v));
    }
    Eprp_var::Eprp_dict labels;
    lhd::merge_mapper_sets(opts, method, labels);
    return labels;
  };
  for (const auto* method : {"pass.bsyn", "pass.abc"}) {
    // The gated clocks wait for the physical clock tree only when it is built.
    for (const auto& [realize, limit] : {
             std::pair{ "auto",  "0"},
             std::pair{"false", "24"}
    }) {
      EXPECT_EQ(merged(
                    {
                        {                              "synth.place",  "true"},
                        { "synth.place.virtual_data_buffers.realize",  "true"},
                        {                         "synth.clock.tree",  "true"},
                        {"synth.place.virtual_clock_buffers.realize", realize}
      },
                    method)
                    .at("icg_fanout"),
                limit);
    }
    EXPECT_EQ(merged({}, method).at("max_fanout"), "48");
    EXPECT_EQ(merged({}, method).at("icg_fanout"), "24");
    EXPECT_EQ(merged(
                  {
                      {"synth.place", "false"}
    },
                  method)
                  .at("icg_fanout"),
              "24");
    EXPECT_EQ(merged(
                  {
                      {"synth.place", "true"}
    },
                  method)
                  .at("icg_fanout"),
              "0");
    EXPECT_EQ(merged(
                  {
                      {           "synth.place", "true"},
                      {"synth.clock.icg_fanout",   "32"}
    },
                  method)
                  .at("icg_fanout"),
              "32");
    EXPECT_EQ(merged(
                  {
                      {"synth.place.virtual_clock_buffers.realize", "false"}
    },
                  method)
                  .at("icg_fanout"),
              "24");
    EXPECT_EQ(merged(
                  {
                      {"synth.place.virtual_data_buffers.realize", "false"}
    },
                  method)
                  .at("icg_fanout"),
              "24");
    EXPECT_EQ(merged(
                  {
                      {                              "synth.place", "true"},
                      {"synth.place.virtual_clock_buffers.realize", "true"}
    },
                  method)
                  .at("icg_fanout"),
              "0");
    EXPECT_EQ(merged(
                  {
                      {"synth.place.virtual_clock_buffers.realize", "false"},
                      {                   "synth.clock.icg_fanout",     "6"}
    },
                  method)
                  .at("icg_fanout"),
              "6");
    EXPECT_EQ(merged(
                  {
                      {                             "synth.place", "true"},
                      {"synth.place.virtual_data_buffers.realize", "true"}
    },
                  method)
                  .at("icg_fanout"),
              "24");
    EXPECT_EQ(merged(
                  {
                      {                             "synth.place", "true"},
                      {"synth.place.virtual_data_buffers.realize", "true"},
                      {                        "synth.clock.tree", "true"}
    },
                  method)
                  .at("icg_fanout"),
              "0");
  }
  // A clock tree built after the global route takes the gated clocks whole; an explicit cap still wins.
  EXPECT_EQ(merged(
                {
                    {              "synth.place", "true"},
                    {"synth.clock.tree.after_gr", "true"}
  },
                "pass.bsyn")
                .at("icg_fanout"),
            "0");
  EXPECT_EQ(merged(
                {
                    {              "synth.place", "true"},
                    {"synth.clock.tree.after_gr", "true"},
                    {   "synth.clock.icg_fanout",   "16"}
  },
                "pass.bsyn")
                .at("icg_fanout"),
            "16");
}

// The synthesis clock options live under synth.clock.*, the data fanout cap under synth.fanout.*: one spelling for
// either mapper, the old synth.* and pass.abc|bsyn spellings refused with a hint naming the new one.
TEST(LhdOptions, ClockAndFanoutOptionsAreGrouped) {
  const auto listed = lhd::list_set_options();
  const auto has    = [&](std::string_view name) {
    return std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; });
  };
  for (const auto* name : {"synth.clock.gate",        "synth.clock.gate_min_bits", "synth.clock.gate_depth",     "synth.clock.data_input",
                           "synth.clock.parent_bits", "synth.clock.derived",       "synth.clock.icg_fanout",     "synth.clock.icg_input_min",
                           "synth.clock.report",      "synth.clock.audit",         "synth.fanout.max",           "synth.fanout.reset_max",
                           "synth.fanout.clock_max",  "synth.fanout.trees",        "synth.clock.tree",           "synth.clock.tree.leaf_fanout",
                           "synth.clock.tree.layers", "synth.clock.gate_flatten",  "synth.clock.quadratic_seed", "synth.clock.route_stage"}) {
    EXPECT_TRUE(has(name)) << name;
  }
  EXPECT_TRUE(has("synth.clock.bypass_regs"));
  EXPECT_TRUE(has("synth.clock.bypass_bits"));
  EXPECT_TRUE(has("synth.place.virtual_data_buffers.realize"));
  EXPECT_TRUE(has("synth.place.virtual_clock_buffers.realize"));
  // The reset distribution stays with pcrs.
  for (const auto* name : {"synth.place.pcrs", "synth.place.pcrs.reset_pipeline", "synth.place.pcrs.reset_after_gr"}) {
    EXPECT_TRUE(has(name)) << name;
  }
  for (const auto& [old_name, now] : std::vector<std::pair<std::string_view, std::string_view>>{
           {                "clock_gate",                 "synth.clock.gate"},
           {       "clock_gate_min_bits",        "synth.clock.gate_min_bits"},
           {          "clock_gate_depth",           "synth.clock.gate_depth"},
           {          "clock_data_input",           "synth.clock.data_input"},
           {             "derived_clock",              "synth.clock.derived"},
           {         "pcrs.clock_report",               "synth.clock.report"},
           {                "max_fanout",                 "synth.fanout.max"},
           {              "fanout_trees",               "synth.fanout.trees"},
           {"place.virtual_buffers.realize", "synth.place.virtual_data_buffers.realize"},
           {          "place.pcrs.clock",                 "synth.clock.tree"},
           {   "place.pcrs.clock_layers",          "synth.clock.tree.layers"},
           {    "place.pcrs.leaf_fanout",     "synth.clock.tree.leaf_fanout"},
           {       "place.pcrs.after_gr",        "synth.clock.tree.after_gr"},
           {  "place.clock_gate_flatten",         "synth.clock.gate_flatten"},
           {"place.quadratic_seed_clock",       "synth.clock.quadratic_seed"},
           {         "route.clock_stage",          "synth.clock.route_stage"},
           {"route.clock_trunk_discount", "synth.clock.route_trunk_discount"},
  }) {
    EXPECT_FALSE(has("synth." + std::string(old_name))) << old_name;
    EXPECT_NE(lhd::retired_set_hint("synth", old_name).find(now), std::string_view::npos) << old_name;
  }
  for (const auto* method : {"pass.abc", "pass.bsyn"}) {
    for (const auto& [label, now] : std::vector<std::pair<std::string_view, std::string_view>>{
             {   "icg_fanout",    "synth.clock.icg_fanout"},
             {"icg_input_min", "synth.clock.icg_input_min"},
             {"derived_clock",       "synth.clock.derived"},
             {   "clock_gate",          "synth.clock.gate"},
             {   "max_fanout",          "synth.fanout.max"},
    }) {
      EXPECT_FALSE(has(std::string(method) + "." + std::string(label))) << method << "." << label;
      EXPECT_NE(lhd::retired_set_hint(method, label).find(now), std::string_view::npos) << method << "." << label;
      // The short spelling after `lhd pass abc|bsyn` lands on the shared synth.* key.
      EXPECT_EQ(lhd::canonical_set_key(std::string(label), method), now) << method << "." << label;
    }
  }
  const auto merged = [](std::vector<std::pair<std::string, std::string>> sets, std::string_view method) {
    lhd::Options opts;
    for (auto& [k, v] : sets) {
      opts.sets.emplace_back(std::move(k), std::move(v));
    }
    Eprp_var::Eprp_dict labels;
    lhd::merge_mapper_sets(opts, method, labels);
    return labels;
  };
  for (const auto* method : {"pass.abc", "pass.bsyn"}) {
    SCOPED_TRACE(method);
    const auto labels = merged(
        {
            {    "synth.clock.icg_fanout",     "8"},
            {"synth.clock.icg_input_min",     "1"},
            {       "synth.clock.derived", "false"},
            {          "synth.fanout.max",     "4"},
            {        "synth.fanout.trees", "mapper"},
    },
        method);
    EXPECT_EQ(labels.at("icg_fanout"), "8");
    EXPECT_EQ(labels.at("icg_input_min"), "1");
    EXPECT_EQ(labels.at("derived_clock"), "false");
    EXPECT_EQ(labels.at("max_fanout"), "4");
    EXPECT_EQ(labels.at("fanout_trees"), "mapper");
    // The ICG cap follows the clock policy independently of data and reset.
    EXPECT_EQ(merged(
                  {
                      {"synth.clock.icg_fanout", "auto"},
                      {      "synth.fanout.max",   "16"}
    },
                  method)
                  .at("icg_fanout"),
              "24");
    EXPECT_EQ(merged(
                  {
                      {"synth.fanout.clock_max",  "6"},
                      {"synth.fanout.reset_max", "18"}
    },
                  method)
                  .at("icg_fanout"),
              "6");
    EXPECT_EQ(merged(
                  {
                      {"synth.fanout.clock_max", "6"},
                      {"synth.clock.icg_fanout", "4"}
    },
                  method)
                  .at("icg_fanout"),
              "4");
  }
  // auto under a placed ABC run: CTS owns the clock nets.
  EXPECT_EQ(merged({{"synth.place", "true"}, {"synth.clock.icg_fanout", "auto"}}, "pass.abc").at("icg_fanout"), "0");
}

TEST(LhdOptions, AdaptiveReplayFollowsIncrementalBsynSearch) {
  lhd::Options opts;
  opts.command = "synth";
  const auto replay = [&] { return lhd::synth_set(opts, "backsynth.replay", "auto"); };
  opts.sets.emplace_back("synth.mapper", "bsyn");
  EXPECT_EQ(replay(), "off");
  opts.workdir = "work";
  // Without a constraint nothing scores the backward search, so there is no journal to replay.
  EXPECT_EQ(replay(), "off");
  opts.sets.emplace_back("synth.sdc", "top.sdc");
  EXPECT_EQ(replay(), "adaptive");
  opts.workdir_scratch = true;
  EXPECT_EQ(replay(), "off");
  opts.workdir_scratch = false;
  opts.incremental = false;
  EXPECT_EQ(replay(), "off");
  opts.incremental = true;
  for (const auto& [key, value] : {
           std::pair{          "synth.mapper",   "abc"},
           {          "synth.mapper",   "abc"},
           {"synth.backsynth.search",   "off"},
           {"synth.backsynth.search", "check"},
           {"synth.backsynth.rounds",     "0"}
  }) {
    opts.sets.emplace_back(key, value);
    EXPECT_EQ(replay(), "off") << key << "=" << value;
    opts.sets.pop_back();
  }
  opts.sets.emplace_back("synth.backsynth.replay", "off");
  EXPECT_EQ(replay(), "off");
  opts.sets.emplace_back("synth.backsynth.replay", "resume");
  EXPECT_EQ(replay(), "resume");
}

TEST(LhdOptions, ClockLeafFanoutInheritsTheClockCap) {
  lhd::Options opts;
  EXPECT_EQ(lhd::synth_set(opts, "clock.tree.leaf_fanout", "auto"), "24");
  opts.sets.emplace_back("synth.fanout.clock_max", "5");
  EXPECT_EQ(lhd::synth_set(opts, "clock.tree.leaf_fanout", "auto"), "5");
  opts.sets.emplace_back("synth.clock.tree.leaf_fanout", "3");
  EXPECT_EQ(lhd::synth_set(opts, "clock.tree.leaf_fanout", "auto"), "3");
}

TEST(LhdOptions, MixedRealizationDefaultsFollowTheRouteAndItsPrerequisites) {
  lhd::Options opts;
  opts.command = "synth";
  const auto resolved = [&](std::string_view flag) { return lhd::synth_set(opts, flag, "auto"); };
  const auto data = "place.virtual_buffers.after_gr";
  const auto clocks = "place.virtual_clock_buffers.realize";
  EXPECT_EQ(resolved(clocks), "false");
  opts.sets.emplace_back("synth.place.virtual_clock_buffers.realize", "auto");
  EXPECT_EQ(resolved(clocks), "false");
  opts.sets.emplace_back("synth.place", "true");
  EXPECT_EQ(resolved(clocks), "true");
  opts.sets.emplace_back("synth.place.virtual_clock_buffers.realize", "false");
  EXPECT_EQ(resolved(clocks), "false");
  opts.sets.pop_back();
  EXPECT_EQ(resolved(data), "false");
  // Without routing the buffers stay virtual (virtual_data_buffers.realize=auto): the repeater model estimates their
  // realization; asking for the realization after GP turns it off again.
  EXPECT_EQ(resolved("place.virtual_buffers.gcell_plan"), "false");
  EXPECT_EQ(resolved("place.virtual_buffers.repeaters"), "true");
  opts.sets.emplace_back("synth.place.virtual_data_buffers.realize", "true");
  EXPECT_EQ(resolved("place.virtual_buffers.repeaters"), "false");
  opts.sets.pop_back();
  opts.sets.emplace_back("synth.route", "true");
  EXPECT_EQ(resolved(data), "true");
  EXPECT_EQ(resolved("clock.tree.after_gr"), "true");
  opts.sets.emplace_back("synth.clock.tree.initial", "true");
  EXPECT_EQ(resolved("clock.tree.after_gr"), "false");
  opts.sets.pop_back();
  opts.sets.emplace_back("synth.clock.tree", "false");
  EXPECT_EQ(resolved("clock.tree.after_gr"), "false");
  opts.sets.pop_back();
  EXPECT_EQ(resolved("dr.hold_repair_rounds"), "1");
  opts.sets.emplace_back("synth.dr.hold_target_percent", "2");
  EXPECT_EQ(resolved("dr.hold_repair_rounds"), "3");
  opts.sets.pop_back();
  EXPECT_EQ(resolved("place.virtual_buffers.gcell_plan"), "true");
  EXPECT_EQ(resolved("place.virtual_buffers.repeaters"), "true");
  EXPECT_EQ(resolved("dr.gcell_repair"), "true");
  Eprp_var::Eprp_dict labels;
  lhd::merge_mapper_sets(opts, "pass.bsyn", labels);
  EXPECT_EQ(labels.at("icg_fanout"), "0");
  // Without the global-route realization the trees are built after GP, and the repeater model times them until then. A flow
  // without virtual buffers or buffer edits has nothing to model.
  for (const auto& [key, value, modeled] : {
           std::tuple{              "place.legroute",   "false",  true},
           {      "place.legroute.verdict", "comfort",  true},
           {                  "place.mode",      "gp", false},
           {       "place.virtual_buffers",   "false", false},
           {"place.policy.no_buffer_edits",    "true", false},
           {                          data,   "false",  true}
  }) {
    opts.sets.emplace_back(std::string("synth.") + key, value);
    EXPECT_EQ(resolved(data), "false") << key;
    EXPECT_EQ(resolved("place.virtual_buffers.gcell_plan"), "false") << key;
    EXPECT_EQ(resolved("place.virtual_buffers.repeaters"), modeled ? "true" : "false") << key;
    EXPECT_EQ(resolved("dr.gcell_repair"), "false") << key;
    opts.sets.pop_back();
  }
  opts.sets.emplace_back("synth.dr.gcell_bind", "false");
  EXPECT_EQ(resolved("dr.gcell_repair"), "false");
  EXPECT_EQ(resolved(data), "true");
  opts.sets.emplace_back("synth.place.virtual_buffers.after_gr", "auto");
  EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  opts.sets.back().second = "autoo";
  EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
}

// The default of these is off in a run that has nothing for them. A value that the user gives is always read.
TEST(LhdOptions, ADefaultThatNeedsAClockTreeOrTheSizingIsOffWithoutIt) {
  std::map<std::string, std::string> registered;
  for (const auto& option : lhd::list_set_options()) {
    registered[option.name] = option.default_value;
  }
  lhd::Options opts;
  opts.command = "synth";
  // Every option is at its registered default but those that start with `gone`.
  const auto expect_off = [&](std::string_view gone, const std::string& why) {
    for (const auto& [key, off] : lhd::steps::off_values()) {
      ASSERT_TRUE(registered.contains(std::string(key))) << key;
      EXPECT_EQ(lhd::synth_set(opts, key.substr(6)), key.starts_with(gone) ? off : registered.at(std::string(key))) << key << " " << why;
      opts.sets.emplace_back(key, "given");
      EXPECT_EQ(lhd::synth_set(opts, key.substr(6)), "given") << key << " " << why;
      opts.sets.pop_back();
    }
  };
  expect_off("synth.", "synthesis alone");
  opts.sets = {
      {"synth.place",    "true"},
      {"synth.route",    "true"},
      {  "synth.sdc", "top.sdc"}
  };
  expect_off("none", "placed, timed and routed");
  for (const auto& [key, value, gone] : {
           std::tuple{                         "synth.place",     "false",                   "synth."},
           {                    "synth.clock.tree",     "false",        "synth.clock.tree."},
           {               "synth.place.floorplan", "frame.def",        "synth.clock.tree."},
           {            "synth.clock.tree.windows",     "false", "synth.clock.tree.window_"},
           {                           "synth.sdc",          "",             "synth.place."},
           {                        "synth.timing",     "false",             "synth.place."},
           {                 "synth.timing.engine", "opentimer",             "synth.place."},
           {                        "synth.mapper",       "abc",             "synth.place."},
           {                  "synth.place.resize",     "false",             "synth.place."},
           {             "synth.place.policy.fast",      "true",             "synth.place."}
  }) {
    opts.sets.emplace_back(key, value);
    expect_off(gone, std::format("with {}={}", key, value));
    opts.sets.pop_back();
  }
  // Without the route there is a clock tree only when the user asks for one.
  opts.sets[1].second = "false";
  expect_off("synth.clock.tree.", "without the route");
  opts.sets.emplace_back("synth.clock.tree", "true");
  expect_off("none", "with a clock tree and no route");
}

// A placed netlist cannot carry a native memory into a physical flow: `auto` folds memories to flops there, unless
// generated SRAM macros are on or the user asks for native memories.
TEST(LhdOptions, SynthPlaceMakesAutoMemoriesSramMacros) {
  const auto merged = [](std::vector<std::pair<std::string, std::string>> sets) {
    lhd::Options opts;
    for (auto& [k, v] : sets) {
      opts.sets.emplace_back(std::move(k), std::move(v));
    }
    Eprp_var::Eprp_dict labels;
    lhd::merge_mapper_sets(opts, "pass.abc", labels);
    return labels;
  };
  EXPECT_EQ(merged({}).at("memory"), "auto");
  // With placement, auto is sram_fit: a macro-shaped memory (> 4096 bits, >= 32 entries, <= 2 ports) becomes a
  // generated macro, every other memory flops.
  EXPECT_EQ(merged({
                       {"synth.place", "true"}
  })
                .at("memory"),
            "sram_fit");
  EXPECT_EQ(merged({
                       { "synth.place", "true"},
                       {"synth.memory", "auto"}
  })
                .at("memory"),
            "sram_fit");
  EXPECT_EQ(merged({
                       {"synth.place", "true"}
  })
                .at("memory_max_bits"),
            "4097");
  EXPECT_EQ(merged({
                       { "synth.place",  "true"},
                       {"synth.memory", "flops"}
  })
                .at("memory"),
            "true");
  EXPECT_EQ(merged({
                       { "synth.place",  "true"},
                       {"synth.memory", "macro"}
  })
                .at("memory"),
            "false");
  EXPECT_EQ(merged({
                       { "synth.place", "true"},
                       {"synth.memory", "sram"}
  })
                .at("memory"),
            "sram");
  // synth.memory.max_bits: one threshold, auto = 1024 (2048 under sram), an explicit value in both modes.
  EXPECT_EQ(merged({}).at("memory_max_bits"), "1024");
  EXPECT_EQ(merged({
                       {"synth.memory", "sram"}
  })
                .at("memory_max_bits"),
            "2048");
  EXPECT_EQ(merged({
                       {"synth.memory.max_bits", "4096"}
  })
                .at("memory_max_bits"),
            "4096");
  EXPECT_EQ(merged({
                       {         "synth.memory", "sram"},
                       {"synth.memory.max_bits",    "0"}
  })
                .at("memory_max_bits"),
            "0");
  EXPECT_THROW(merged({
                   {"synth.memory.max_bits", "lots"}
  }),
               lhd::Lhd_error);
}

// The compile schedule's two fold slots both run the e-graph engine under the compile.cprop set name.
TEST(LhdOptions, FoldSlotsRunTheEgraphEngine) {
  lhd::Options opts;
  std::vector<std::string> methods;
  for (const auto& [set_name, method] : lhd::compile_graph_passes(opts)) {
    if (method != "pass.bitwidth" && method != "pass.enableopt") {
      EXPECT_EQ(set_name, "compile.cprop");
      methods.push_back(method);
    }
  }
  EXPECT_EQ(methods, (std::vector<std::string>{"pass.aegraph", "pass.aegraph"}));
  EXPECT_EQ(lhd::cprop_engine_descriptor(opts), "aegraph:both:cost=synth") << "the spelling compile caches were keyed with";
}

// compile.aegraph.cost: the default is `auto`, which follows the command (sim under `lhd sim`, synth elsewhere, so a bare
// `lhd compile` gets synth); an explicit value overrides it; the RESOLVED profile is what the compile-cache descriptor names, so an
// engine run under the sim profile never replays a synth-profile graph.
TEST(LhdOptions, AegraphCostProfileIsResolvedAndNamedInTheDescriptor) {
  lhd::Options opts;
  opts.command = "sim";
  EXPECT_EQ(lhd::resolve_aegraph_cost(opts), "sim") << "unset: automatic, sim under `lhd sim`";
  EXPECT_EQ(lhd::cprop_engine_descriptor(opts), "aegraph:both:cost=sim");
  opts.command = "compile";
  EXPECT_EQ(lhd::resolve_aegraph_cost(opts), "synth") << "unset: a bare compile gets synth";
  EXPECT_EQ(lhd::cprop_engine_descriptor(opts), "aegraph:both:cost=synth");
  for (const char* command : {"synth", "lec", "formal"}) {
    opts.command = command;
    EXPECT_EQ(lhd::resolve_aegraph_cost(opts), "synth") << command;
  }
  opts.command = "sim";
  opts.sets.emplace_back("compile.aegraph.cost", "synth");
  EXPECT_EQ(lhd::resolve_aegraph_cost(opts), "synth") << "an explicit value overrides the automatic choice under `lhd sim`";
  opts.sets.emplace_back("compile.aegraph.cost", "auto");
  EXPECT_EQ(lhd::resolve_aegraph_cost(opts), "sim") << "last --set wins";
  opts.command = "compile";
  opts.sets.emplace_back("compile.aegraph.cost", "sim");
  EXPECT_EQ(lhd::cprop_engine_descriptor(opts), "aegraph:both:cost=sim") << "last --set wins, any command";
}

// pass.aegraph's after_bitwidth label goes to the slot that runs after pass.bitwidth only.
TEST(LhdOptions, AfterBitwidthReachesOnlyThePostBitwidthSlot) {
  lhd::Options opts;
  const auto passes = lhd::compile_graph_passes(opts);
  const auto after = lhd::follows_bitwidth(passes);
  ASSERT_EQ(after.size(), passes.size());
  std::string out;
  for (size_t i = 0; i < passes.size(); ++i) {
    if (passes[i].second == "pass.aegraph") {
      out += after[i] ? "A" : "a";
    }
  }
  EXPECT_EQ(out, "aA");
}

TEST(LhdOptions, FoldOptionsAreValidatedEagerly) {
  const auto check = [](const std::string& key, const std::string& value) {
    std::vector<std::string> args{"lhd", "compile", "unused.prp", "--set", key + "=" + value};
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    const auto opts = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
    lhd::check_known_set_passes(opts);
  };
  for (const auto* ok : {"synth", "sim", "auto"}) {
    EXPECT_NO_THROW(check("compile.aegraph.cost", ok)) << ok;
  }
  for (const auto* bad : {"fast", "none", "Sim", ""}) {
    EXPECT_THROW(check("compile.aegraph.cost", bad), lhd::Lhd_error) << bad;
  }
  for (const auto* ok : {"error", "warn"}) {
    EXPECT_NO_THROW(check("compile.memory_ports", ok)) << ok;
  }
  for (const auto* bad : {"true", "off", ""}) {
    EXPECT_THROW(check("compile.memory_ports", bad), lhd::Lhd_error) << bad;
  }
  // The classic engine and its selectors are gone: a --set of one says so.
  for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
           {       "compile.cprop.engine", "classic"},
           {       "compile.cprop.engine", "aegraph"},
           { "compile.cprop.engine_slots",    "both"},
           {"formal.lec.preflight_engine", "aegraph"}
  }) {
    try {
      check(key, value);
      FAIL() << key << " accepted";
    } catch (const lhd::Lhd_error& error) {
      EXPECT_NE(error.msg.find("was removed"), std::string::npos) << key << ": " << error.msg;
    }
  }
  // Low-lane narrowing and the loop hoist always run (before and after pass.bitwidth): their switches are gone
  // under either spelling. The rule runtime is compile.aegraph.<flag>.
  EXPECT_NO_THROW(check("compile.aegraph.rules_disable", "not_not"));
  for (const auto* key : {"compile.cprop.low_lanes", "compile.cprop.loop_hoist", "compile.aegraph.low_lanes", "compile.aegraph.loop_hoist"}) {
    try {
      check(key, "false");
      FAIL() << key << " accepted";
    } catch (const lhd::Lhd_error& error) {
      EXPECT_NE(error.msg.find("was removed"), std::string::npos) << key << ": " << error.msg;
    }
  }
  try {
    check("compile.cprop.rules_disable", "not_not");
    FAIL() << "rules_disable accepted under compile.cprop";
  } catch (const lhd::Lhd_error& error) {
    EXPECT_NE(error.hint.find("compile.aegraph.rules_disable"), std::string::npos) << error.hint;
  }
  // after_bitwidth is kernel bookkeeping: not settable by a user.
  EXPECT_THROW(check("compile.aegraph.after_bitwidth", "true"), lhd::Lhd_error);
  const auto listed = lhd::list_set_options();
  const auto has = [&](std::string_view name) { return std::any_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == name; }); };
  EXPECT_FALSE(has("compile.cprop.low_lanes"));
  EXPECT_FALSE(has("compile.cprop.loop_hoist"));
  EXPECT_TRUE(has("compile.aegraph.rules_disable"));
  EXPECT_FALSE(has("compile.cprop.engine"));
  EXPECT_FALSE(has("compile.cprop.engine_slots"));
  EXPECT_FALSE(has("compile.cprop.rules_disable")) << "listed once, under compile.aegraph";
  EXPECT_FALSE(has("compile.aegraph.low_lanes"));
  EXPECT_FALSE(has("compile.aegraph.after_bitwidth"));
  EXPECT_FALSE(has("formal.lec.preflight_engine"));
}

// The classic engine's method is gone.
TEST(LhdOptions, PassCpropIsGone) {
  (void)lhd::list_set_options();  // registers every pass method
  EXPECT_EQ(Pass::eprp.get_method("pass.cprop"), nullptr);
  EXPECT_NE(Pass::eprp.get_method("pass.aegraph"), nullptr);
}

TEST(LhdOptions, RecommendedSharedDefaults) {
  const auto listed = lhd::list_set_options();
  for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
           {                        "compile.specialize_modules",      "true"},
           {                                  "synth.area_relax",       "100"},
           {                                    "synth.boundary",     "false"},
           {                                  "synth.fanout.max",        "48"},
           {                            "synth.fanout.reset_max",        "32"},
           {                            "synth.fanout.clock_max",        "24"},
           {                                  "synth.delay_frac",       "0.4"},
           {                   "synth.place.pcrs.reset_pipeline",      "true"},
           {                                  "synth.place.pcrs",      "true"},
           {                                "synth.place.growth",      "0.05"},
           {                   "synth.place.growth.sizing_share",       "0.3"},
           {                     "synth.place.growth.electrical",       "0.3"},
           {             "synth.place.repair_electrical.any_wns",      "true"},
           {              "synth.place.repair_electrical.sizing",      "true"},
           {        "synth.place.repair_electrical.fanout_limit",       "200"},
           {   "synth.place.repair_electrical.split_wire_tracks",         "0"},
           {"synth.place.repair_electrical.fanout_limit.cluster",        "32"},
           {                     "synth.place.repair.iterations",         "3"},
           {                                "synth.place.resize",      "true"},
           {                        "synth.place.buffer_cleanup",      "auto"},
           {             "synth.place.buffer_cleanup.max_fanout",       "256"},
           {                       "synth.place.virtual_buffers",      "true"},
           {          "synth.place.virtual_buffers.route_fanout",         "0"},
           {                         "synth.timing.local_sizing",      "auto"},
           {                      "synth.timing.fast_candidates",      "auto"},
           {                         "synth.timing.work_per_pin",      "auto"},
           {                          "synth.timing.driver_load",     "total"},
           {                         "synth.timing.default_arcs",     "false"},
           {                         "synth.timing.clock_credit", "same_edge"},
           {                       "synth.timing.window_percent",        "15"},
           {                     "synth.timing.max_cell_percent",        "15"},
           {                   "synth.backsynth.virtual_buffers",      "auto"},
           {                      "synth.backsynth.cell_batches",        "32"},
           {          "synth.place.virtual_data_buffers.realize",      "auto"},
           {                "synth.place.virtual_buffers.replan",         "4"},
           {                             "synth.place.path_size",      "auto"},
           {                       "synth.place.path_size.moves",     "false"},
           {                          "synth.clock.gate_flatten",      "true"},
           {                           "synth.place.halo_tracks",      "auto"},
           {                         "synth.place.fp.pin_adjust",      "true"},
           {                      "synth.place.macro.pin_adjust",      "true"},
           {                    "synth.place.macro.fixed_access",    "tracks"},
           {                "synth.place.macro.edge_snap_tracks",      "auto"},
           {                "synth.place.macro.row_strip_tracks",      "auto"},
           {                      "synth.place.macro.dead_space",       "off"},
           {                   "synth.place.macro.refine.rounds",         "0"},
           {                          "synth.place.macro.anchor",     "false"},
           {           "synth.place.macro.anchor.start_overflow",       "0.3"},
           {                    "synth.place.macro.anchor.swaps",     "false"},
           {                    "synth.place.final.timing_start",       "200"},
           {                 "synth.place.final.timing_schedule",     "fixed"},
           {                 "synth.place.quadratic_seed_rounds",         "5"},
           {                  "synth.place.quadratic_seed_macro",     "cells"},
           {                        "synth.clock.quadratic_seed",         "0"},
           {                           "synth.place.route.model",      "rsmt"},
           {                          "synth.place.rc_pessimism",         "1"},
           {          "synth.place.legalize.critical_pair_limit",       "256"},
           {             "synth.place.legalize.local_pair_limit",         "0"},
           {         "synth.place.legalize.joint_minimize_total",      "true"},
           {        "synth.place.legalize.remainder_wire_weight",         "4"},
           {                                 "synth.state_sweep",      "true"},
           {                                  "synth.flat_sweep",     "false"},
           {                             "synth.merge_registers",      "true"},
           {                            "synth.place.io_resynth",         "5"},
           {               "synth.clock.tree.compact_gate_forks",      "true"},
           {                   "synth.clock.tree.bypass_buffers",      "true"},
           {                       "synth.clock.tree.gate_sizes",     "false"},
           {            "synth.clock.tree.time_inverted_capture",     "false"},
           {                     "synth.clock.tree.window_split",      "true"},
           {                          "synth.clock.tree.windows",      "true"},
           {                 "synth.clock.tree.window_hold_loss",       "0.1"},
           {                 "synth.clock.tree.leaf_drive_steps",         "4"},
           {                       "synth.clock.tree.fast_trunk",      "true"},
           {                          "synth.clock.tree.balance",      "auto"},
           {                            "synth.clock.tree.cells",       "all"},
           {                         "synth.clock.tree.after_gr",      "auto"},
           {                           "synth.place.meet_limits",        "20"},
           {              "synth.place.virtual_buffers.after_gr",      "auto"},
           {                          "synth.place.recover_area",         "2"},
           {                                "synth.dr.post_size",     "false"},
           {                         "synth.dr.post_size_rounds",         "2"},
           {                      "synth.dr.retry_failed_branch",      "true"},
           {                        "synth.dr.port_access_retry",     "false"},
           {                     "synth.dr.retry_branch_history",         "0"},
           {                               "synth.dr.pocket_rip",         "0"},
           {                          "synth.dr.access_patterns",      "true"},
           {                            "synth.dr.partial_ripup",      "true"},
           {                            "synth.dr.verify_repair",         "3"},
           {                        "synth.place.channel_refine",      "true"},
           {                         "synth.dr.shared_pin_first",         "0"},
           {                 "synth.dr.post_size_target_percent",         "0"},
           {                  "synth.dr.coupling_window_percent",         "5"},
           {                          "synth.dr.post_size_cells",       "100"},
           {                         "synth.dr.post_size_trials",         "0"},
           {                              "synth.dr.hold_repair",      "true"},
           {                       "synth.dr.hold_repair_rounds",      "auto"},
           {                       "synth.dr.hold_on_incomplete",     "false"},
           {                      "synth.dr.hold_skip_unfixable",     "false"},
           {                    "synth.dr.hold_min_gain_percent",         "0"},
           {                       "synth.dr.hold_min_gain_frac",         "0"},
           {                      "synth.dr.hold_target_percent",         "1"},
           {                "synth.dr.hold_setup_margin_percent",         "1"},
           {                           "synth.dr.hold_max_chain",        "16"},
           {                           "synth.dr.hold_min_share",         "2"},
           {                           "synth.dr.hold_max_cells",         "0"},
           {                      "synth.dr.hold_route_attempts",         "8"},
           {                            "synth.dr.hold_keep_wns",      "true"},
           {                       "synth.dr.hold_max_area_frac",     "0.025"},
           {             "synth.dr.hold_setup_tolerance_percent",         "1"},
           {                          "synth.dr.hold_path_setup",     "false"},
           {                              "synth.dr.hold_buffer",      "auto"},
           {                                "synth.dr.fill_cost",         "0"},
           {                               "synth.dr.space_frac",         "0"},
           {                             "synth.dr.soft_spacing",      "true"},
           {                               "synth.dr.drive_cost",     "false"},
           {                 "synth.place.chunk.adaptive_aspect",      "auto"},
           {                             "synth.dr.short_search",      "true"},
           {                        "synth.dr.budget_retry_mult",         "4"}
  }) {
    const auto option = std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == key; });
    ASSERT_NE(option, listed.end()) << key;
    EXPECT_EQ(option->default_value, value) << key;
  }
}

// Q19: an automatic value is spelled auto, never a numeric sentinel.
TEST(LhdOptions, AutomaticValuesAreSpelledAuto) {
  const auto listed = lhd::list_set_options();
  for (const auto* key : {"synth.place.gui.explore.memory_gb", "synth.place.gui.explore.session_memory_gb", "synth.place.gui.explore.timeout.t1",
                          "synth.place.fp.color_minimum", "synth.place.macro.filler_fraction", "synth.place.local_density_target",
                          "synth.place.region.boundarypins.pitch_tracks", "synth.place.preroute.hold_margin_percent", "synth.block_size"}) {
    const auto option = std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == key; });
    ASSERT_NE(option, listed.end()) << key;
    EXPECT_EQ(option->default_value, "auto") << key;
  }
}

TEST(LhdOptions, TimingAndGeometryUseTechnologyRelativeDefaults) {
  const auto listed = lhd::list_set_options();
  for (const auto& [name, value] : std::map<std::string_view, std::string_view>{
           {"synth.clock.fallback.hold_percent", "1"},
           {"synth.clock.tree.max_slew_percent", "0"},
           {"synth.clock.tree.hold_area_inverters", "0"},
           {"synth.place.core_margin_tracks", "auto"},
           {"synth.place.floorplan", ""},
           {"synth.place.die", ""},
           {"synth.place.core", ""},
           {"synth.place.window.move", ""},
           {"synth.memory.inverters_per_bit", "auto"},
           {"synth.memory.access_fo4", "auto"},
           {"synth.reg_margin_percent", "auto"},
  }) {
    const auto option = std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; });
    ASSERT_NE(option, listed.end()) << name;
    EXPECT_EQ(option->default_value, value) << name;
  }
  // Reject old names so a saved physical value cannot silently become a percentage or a track count.
  for (const auto* name : {"synth.dr.hold_target_ps", "synth.dr.hold_setup_tolerance_ps", "synth.dr.hold_setup_tolerance_frac",
                           "synth.place.halo", "synth.place.macro.channel", "synth.place.learn.area_um2", "synth.clock.tree.max_slew_ps",
                           "synth.clock.tree.hold_area_um2", "synth.memory.um2_per_bit", "synth.reg_margin"}) {
    EXPECT_TRUE(std::none_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == name; })) << name;
  }
}

// Every memory and disk limit is spelled in GiB; the old MiB names are refused with the new one.
TEST(LhdOptions, SizeLimitsAreInGiB) {
  const auto listed = lhd::list_set_options();
  for (const auto& option : listed) {
    EXPECT_FALSE(option.name.ends_with("_mb")) << option.name;
  }
  for (const auto& [name, value] : std::map<std::string_view, std::string_view>{
           {                    "lhd.ram_max_gb",     "auto"},
           {                 "lhd.ram_budget_gb",        "8"},
           {   "synth.place.gui.explore.disk_gb",        "4"},
           {"synth.place.gui.explore.history_gb", "0.015625"},
           {        "synth.place.gui.history_gb",     "0.25"},
  }) {
    const auto option = std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; });
    ASSERT_NE(option, listed.end()) << name;
    EXPECT_EQ(option->default_value, value) << name;
  }
  for (const auto& [method, flag] : std::vector<std::pair<std::string_view, std::string>>{
           {  "lhd",                          "ram_max"},
           {  "lhd",                       "ram_budget"},
           {"synth",         "place.gui.explore.memory"},
           {"synth", "place.gui.explore.session_memory"},
           {"synth",           "place.gui.explore.disk"},
           {"synth",        "place.gui.explore.history"},
           {"synth",                "place.gui.history"},
  }) {
    EXPECT_NE(lhd::retired_set_hint(method, flag + "_mb").find(flag + "_gb"), std::string_view::npos) << method << "." << flag;
  }
}

TEST(LhdOptions, WarpspaceIsRetired) {
  for (const auto* flag : {"place.fp.warpspace", "place.macro.warpspace.updates", "place.legalize.warpspace.bins"}) {
    EXPECT_FALSE(lhd::retired_set_hint("synth", flag).empty()) << flag;
  }
}

// The legroute option table covers the routability planner. The options of
// the removed SAT stages are unknown keys.
TEST(LhdOptions, LegrouteOptionsAreTheMinimalCoreAndOptIn) {
  const auto listed = lhd::list_set_options();
  lhd::Options opts;
  opts.command = "synth";
  const std::vector<std::pair<std::string, std::string>> expected{
      {                         "synth.place.legroute",           "true"},
      {             "synth.place.legroute.plan.rounds",              "2"},
      {           "synth.place.legroute.area_restarts",              "1"},
      {              "synth.place.legroute.pre_growth",          "false"},
      {     "synth.place.legroute.continue_on_failure",          "false"},
      {                 "synth.place.legroute.verdict",           "real"},
      {           "synth.place.legroute.verdict_frame",           "gate"},
      {            "synth.place.legroute.short_demand",           "0.85"},
      {             "synth.place.legroute.short_edges",           "0.05"},
      {         "synth.place.legroute.plan.iterations",            "400"},
      {     "synth.place.legroute.plan.min_iterations",              "0"},
      {    "synth.place.legroute.plan.timing_interval",              "0"},
      {        "synth.place.legroute.plan.route_model",         "legacy"},
      {     "synth.place.legroute.plan.route_interval",             "50"},
      {     "synth.place.legroute.plan.route_net_pops",           "2000"},
      { "synth.place.legroute.plan.max_degradation_percent",            "off"},
      {        "synth.place.legroute.plan.local_tiles",              "0"},
      {           "synth.place.legroute.plan.net_pops",         "100000"},
      {        "synth.place.legroute.plan.max_inflate",            "1.5"},
      {          "synth.place.legroute.capacity_share",           "auto"},
      {            "synth.place.legroute.route_escape",           "true"},
      {              "synth.place.legroute.local_soft", "keep_hard_pins"},
      {      "synth.place.legroute.cell_density_limit",            "0.9"},
      {      "synth.place.legroute.internal_pin_limit",           "auto"},
      {      "synth.place.legroute.external_pin_limit",           "auto"},
      {          "synth.place.legroute.hard_pin_limit",             "11"},
      {         "synth.place.legroute.maze_gate_share",            "off"},
      {              "synth.place.legroute.pin_charge",              "1"},
      {               "synth.place.legroute.tile_rows",              "4"},
      {              "synth.place.legroute.tile_flops",              "2"},
      {           "synth.place.legroute.global_margin",              "8"},
      {           "synth.place.legroute.global_rounds",             "16"},
      {          "synth.place.legroute.global_pattern",           "true"},
      {     "synth.place.legroute.global_astar_weight",              "1"},
      {       "synth.place.legroute.global_rip_window",              "0"},
      {          "synth.place.legroute.capacity_model",         "legacy"},
      {              "synth.place.legroute.real_share",           "auto"},
      {       "synth.place.legroute.pg_partial_tracks",           "auto"},
      {      "synth.place.legroute.share_from_profile",          "false"},
      {            "synth.place.legroute.plan.inflate",           "tile"},
      {           "synth.place.legroute.plan.headroom",              "0"},
      {              "synth.place.legroute.plan.dense",           "true"},
      {              "synth.place.legroute.plan.learn",           "auto"},
      {"synth.place.legroute.plan.tile_min_congestion",           "0.95"},
      {      "synth.place.legroute.plan.tile_exponent",              "2"},
      {     "synth.place.legroute.plan.tile_max_ratio",              "3"},
      {        "synth.place.legroute.plan.tile_budget",           "0.90"},
      {  "synth.place.legroute.plan.tile_budget_parts",             "18"},
      {      "synth.place.legroute.plan.tile_patience",              "5"},
      {        "synth.place.legroute.plan.tile_rounds",             "30"},
      {        "synth.place.legroute.plan.accept_hpwl",           "1.03"},
      {      "synth.place.legroute.plan.tile_cell_max",             "16"},
      {       "synth.place.legroute.plan.local_rounds",              "4"},
      {   "synth.place.legroute.plan.accept_hpwl_fits",           "true"},
      {       "synth.place.legroute.plan.local_select",           "true"},
      {   "synth.place.legroute.plan.spread_full_pins",          "false"},
      {                  "synth.place.legroute.repair",              "3"},
      {            "synth.place.legroute.repair_moves",          "20000"},
      {            "synth.place.legroute.repair_reach",              "8"},
      {             "synth.place.legroute.rescue_pops",        "1600000"},
  };
  for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
           {        "synth.place.utilization",   "0"},
           {"synth.place.macro.ware_as_macro", "all"}
  }) {
    const auto found = std::find_if(listed.begin(), listed.end(), [&](const auto& option) { return option.name == key; });
    ASSERT_NE(found, listed.end());
    EXPECT_EQ(found->default_value, value);
  }
  size_t count = 0;
  for (const auto& option : listed) {
    count += option.name.starts_with("synth.place.legroute");
  }
  EXPECT_EQ(count, expected.size());
  for (const auto& [key, value] : expected) {
    SCOPED_TRACE(key);
    const auto found = std::find_if(listed.begin(), listed.end(), [&](const auto& option) { return option.name == key; });
    ASSERT_NE(found, listed.end());
    EXPECT_EQ(found->default_value, value);
    opts.sets = {
        {key, value}
    };
    EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  }
  for (const auto* key : {"synth.place.legroute", "synth.place.legroute.global_pattern"}) {
    SCOPED_TRACE(key);
    for (const auto* bad : {"-1", "1.5", "invalid"}) {
      opts.sets = {
          {key, bad}
      };
      EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
    }
    opts.sets = {
        {key, "true"}
    };
    EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  }
  for (const auto* key : {"synth.place.legroute.plan.rounds", "synth.place.legroute.global_rounds"}) {
    SCOPED_TRACE(key);
    for (const auto* bad : {"1.5", "invalid"}) {
      opts.sets = {
          {key, bad}
      };
      EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
    }
  }
  for (const auto* removed : {"synth.place.legroute.plan", "synth.place.legroute.final", "synth.place.legroute.legal_boxes", "synth.place.legroute.sat_ms",
                              "synth.place.legroute.partition_cells", "synth.place.legroute.critical_cellboxes", "synth.place.legroute.probe",
                              "synth.place.legroute.box_reserve", "synth.place.legroute.reserved_tracks", "synth.place.legroute.fit_density",
                              "synth.place.legroute.global_share", "synth.place.legroute.density_ceiling", "synth.place.legroute.strict"}) {
    SCOPED_TRACE(removed);
    EXPECT_TRUE(std::none_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == removed; }));
    opts.sets = {
        {removed, "0"}
    };
    EXPECT_THROW(lhd::check_known_set_passes(opts), lhd::Lhd_error);
  }
}

// Macro-placement refinements and area sizing remain opt-in; the edge snap acts in full cores only. Sub-options keep their values for
// explicitly enabled features.
TEST(LhdOptions, MacroPlacementRefinementsRemainOptIn) {
  const auto listed = lhd::list_set_options();
  for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{
           {                    "synth.place.macro.channel_tracks",        "auto"},
           {                        "synth.place.macro.pdn",        "auto"},
           {                 "synth.place.macro.pdn_origin",        "core"},
           {                               "synth.place.fp",        "auto"},
           {                    "synth.place.fp.auto.share",         "0.2"},
           {               "synth.place.fp.auto.min_copies",           "2"},
           {           "synth.place.fp.auto.min_copy_share",        "0.02"},
           {               "synth.place.fp.auto.candidates",        "true"},
           {                "synth.place.fp.auto.tolerance",        "0.05"},
           {               "synth.place.macro.fixed_access",      "tracks"},
           {                  "synth.place.macro.edge_snap_tracks",        "auto"},
           {                 "synth.place.macro.dead_space",         "off"},
           {              "synth.place.macro.refine.rounds",           "0"},
           {          "synth.place.macro.refine.iterations",          "30"},
           {                     "synth.place.macro.anchor",       "false"},
           {              "synth.place.macro.anchor.select", "edge+random"},
           {         "synth.place.macro.anchor.edge_weight",           "4"},
           {       "synth.place.macro.anchor.random_weight",           "1"},
           {     "synth.place.macro.anchor.random_fraction",        "0.25"},
           {          "synth.place.macro.anchor.edge_chain",        "true"},
           {           "synth.place.macro.anchor.edge_gate",       "false"},
           {                "synth.place.macro.anchor.gate",           "1"},
           {       "synth.place.macro.anchor.spring_length",         "0.1"},
           {   "synth.place.macro.anchor.target_hysteresis",         "0.5"},
           {      "synth.place.macro.anchor.start_overflow",         "0.3"},
           {       "synth.place.macro.anchor.final_targets",        "true"},
           {               "synth.place.macro.anchor.swaps",       "false"},
           {           "synth.place.macro.anchor.swap_jump",        "true"},
           {    "synth.place.macro.anchor.refresh_interval",          "30"},
           {                "synth.place.macro.anchor.ramp",           "3"},
           {              "synth.place.macro.anchor.settle",          "20"},
           {       "synth.place.macro.anchor.max_refreshes",          "40"},
           {          "synth.place.macro.anchor.milestones",    "0.15,0.1"},
           {"synth.place.macro.anchor.dead_space_refreshes",           "2"},
           {                             "synth.place.area",       "fixed"},
           {                             "synth.place.halo_tracks",        "auto"},
  }) {
    const auto option = std::find_if(listed.begin(), listed.end(), [&](const auto& o) { return o.name == key; });
    ASSERT_NE(option, listed.end()) << key;
    EXPECT_EQ(option->default_value, value) << key;
  }
  // Explicit off values and the opt-in combination both remain accepted.
  lhd::Options opts;
  opts.command = "synth";
  opts.sets = {
      {    "synth.place.macro.edge_snap_tracks",   "off"},
      {   "synth.place.macro.dead_space",   "off"},
      {"synth.place.macro.refine.rounds",     "0"},
      {       "synth.place.macro.anchor", "false"},
  };
  EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
  opts.sets = {
      {    "synth.place.macro.edge_snap_tracks", "auto"},
      {   "synth.place.macro.dead_space", "auto"},
      {"synth.place.macro.refine.rounds",    "1"},
      {       "synth.place.macro.anchor", "true"},
  };
  EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
}

TEST(LhdOptions, MacroAnchorRefreshesAcceptTheDocumentedAlwaysSentinel) {
  lhd::Options opts;
  opts.command = "synth";
  for (const auto* text : {"-1", "0", "2", "1000000"}) {
    SCOPED_TRACE(text);
    opts.sets = {
        {"synth.place.macro.anchor.dead_space_refreshes", text}
    };
    EXPECT_NO_THROW(lhd::check_known_set_passes(opts));
    EXPECT_EQ(lhd::parse_macro_anchor_dead_space_refreshes(text), std::stoi(text));
  }
  for (const auto* text : {"-2", "1000001", "2147483648", "", "1.5", "2junk"}) {
    SCOPED_TRACE(text);
    EXPECT_THROW(lhd::parse_macro_anchor_dead_space_refreshes(text), lhd::Lhd_error);
  }
}

TEST(LhdOptions, MacroAnchorMilestonesRequireCompleteFiniteTokens) {
  EXPECT_EQ(lhd::parse_macro_anchor_milestones("0.15,0.1"), (std::vector<double>{.15, .1}));
  EXPECT_EQ(lhd::parse_macro_anchor_milestones("1e-1,0"), (std::vector<double>{.1, 0}));
  EXPECT_TRUE(lhd::parse_macro_anchor_milestones("").empty());
  for (const auto* text : {"0.15junk,0.1", "0.15,0.1junk", "0.15,,0.1", ",0.1", "0.15,", "nan", "inf", "1e999"}) {
    SCOPED_TRACE(text);
    EXPECT_THROW(lhd::parse_macro_anchor_milestones(text), lhd::Lhd_error);
  }
}

// The pre-3g placement partition spellings are retired: each one is refused with a hint naming its new key, and
// none of them is listed.
TEST(LhdOptions, RetiredPartitionSpellingsAreRefused) {
  const auto listed = lhd::list_set_options();
  for (const auto& r : lhd::kSynthSetRenames) {
    SCOPED_TRACE(std::string(r.old_name));
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == "synth." + std::string(r.old_name); }));
    EXPECT_EQ(lhd::retired_set_hint("synth", r.old_name), r.hint);
  }
  EXPECT_FALSE(lhd::retired_set_hint("synth", "place.mesh_variants").empty());
  // Every background evaluator option moved under place.gui.
  for (const auto& o : listed) {
    if (o.name.starts_with("synth.place.gui.explore.")) {
      const auto old = "place." + o.name.substr(std::string_view("synth.place.gui.").size());
      EXPECT_NE(lhd::retired_set_hint("synth", old).find(o.name), std::string_view::npos) << old;
    }
  }
}

// The router experiments retired from the flow are refused with a hint, and none is listed.
TEST(LhdOptions, RetiredRouteExperimentsAreRefused) {
  const auto listed = lhd::list_set_options();
  for (const auto name : lhd::kRetiredRouteOptions) {
    SCOPED_TRACE(std::string(name));
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == "synth." + std::string(name); }));
    EXPECT_FALSE(lhd::retired_set_hint("synth", name).empty());
  }
  // The retired shift sweep could exhaust the transaction budget before the move step.
  EXPECT_FALSE(lhd::retired_set_hint("synth", "route.recover_shift_first").empty());
  EXPECT_TRUE(lhd::retired_set_hint("synth", "dr.seed").empty());
  // Owner rule 2026-12-02: no routed result may depend on time; the CPU-seconds limit is refused with the counter and
  // the watchdog that replace it, and neither of those is retired.
  EXPECT_NE(lhd::retired_set_hint("synth", "route.time_limit").find("dr.work_limit"), std::string_view::npos);
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "synth.dr.work_limit"; }));
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "synth.dr.watchdog_s"; }));
  EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "synth.route.time_limit"; }));
  EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "route.time_limit"; }));
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "route.work_limit"; }));
}

// The placement experiments retired from the flow are refused with a hint, and none is listed.
TEST(LhdOptions, RetiredPlaceExperimentsAreRefused) {
  const auto listed = lhd::list_set_options();
  for (const auto name : lhd::kRetiredPlaceOptions) {
    SCOPED_TRACE(std::string(name));
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == "synth." + std::string(name); }));
    const auto hint = lhd::retired_set_hint("synth", name);
    if (name == "place.legroute.stop_short") {
      EXPECT_NE(hint.find("synth.place.legroute.continue_on_failure"), std::string_view::npos);
    } else {
      EXPECT_EQ(hint, "this placement experiment failed its keep test and was removed; drop the setting");
    }
  }
  EXPECT_TRUE(lhd::retired_set_hint("synth", "place.legroute.pin_charge").empty());
}

// Owner rule 2026-12-02: no placement result depends on time. The wall-clock limits are refused with the counters that
// replace them; the counters and the one watchdog are listed and not retired.
TEST(LhdOptions, RetiredPlaceTimeLimitsAreRefused) {
  const auto listed = lhd::list_set_options();
  const auto has
      = [&](std::string_view name) { return std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == "synth." + std::string(name); }); };
  for (const auto name : lhd::kRetiredPlaceTimeOptions) {
    SCOPED_TRACE(std::string(name));
    EXPECT_FALSE(has(name));
    EXPECT_NE(lhd::retired_set_hint("synth", name).find("synth.place.watchdog_s"), std::string_view::npos);
  }
  EXPECT_NE(lhd::retired_set_hint("synth", "place.preroute.budget_ms").find("place.preroute.net_work"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("synth", "place.satlegalize.milliseconds").find("place.satlegalize.conflicts"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("synth", "place.learn.seconds").find("place.learn.trials"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("synth", "place.learn.seconds").find("place.learn.iterations"), std::string_view::npos);
  for (const auto name : {"place.preroute.net_work", "place.preroute.stage_work", "place.satlegalize.conflicts", "place.watchdog_s", "place.learn.trials",
                          "place.learn.iterations"}) {
    SCOPED_TRACE(name);
    EXPECT_TRUE(has(name));
    EXPECT_TRUE(lhd::retired_set_hint("synth", name).empty());
  }
}

// Owner rule 2026-12-02: when the global router fails the flow stops; ONE flag, false by default, routes
// anyway for debugging, and the two flags it replaces are refused with a hint naming it.
TEST(LhdOptions, GlobalRouteFailureStopsByDefault) {
  const auto listed = lhd::list_set_options();
  const auto flag = std::ranges::find_if(listed, [](const auto& o) { return o.name == "synth.place.legroute.continue_on_failure"; });
  ASSERT_NE(flag, listed.end());
  EXPECT_EQ(flag->default_value, "false");
  for (const auto old : {"place.legroute.stop_short", "route.short_route_anyway"}) {
    SCOPED_TRACE(old);
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == "synth." + std::string(old); }));
    EXPECT_NE(lhd::retired_set_hint("synth", old).find("synth.place.legroute.continue_on_failure"), std::string_view::npos);
  }
  EXPECT_EQ(lhd::exit_code_for("unroutable"), 13);
}

TEST(LhdOptions, PositionalMetadataIsNotSourceAndMergesByClass) {
  const auto file = testing::TempDir() + "/input-metadata.json";
  {
    std::ofstream out(file);
    out << R"([{"class":"foreign","id":"x"}])";
  }
  std::vector<std::string> args{"lhd", "synth", file, "top.v", file, "--top", "top"};
  std::vector<char*> argv;
  for (auto& a : args) {
    argv.push_back(a.data());
  }
  auto opts = lhd::parse_args(argv.size(), argv.data());
  lhd::load_metadata(opts);
  EXPECT_EQ(opts.files, std::vector<std::string>{"top.v"});
  EXPECT_EQ(opts.language, "verilog");
  ASSERT_TRUE(opts.metadata);
  EXPECT_EQ(opts.metadata->select("foreign", "top").size(), 1);
  auto combined = opts;
  combined.files.clear();
  combined.metadata_files.clear();
  combined.metadata = std::make_shared<const livehd::metadata::Bundle>(R"([{"id":"x","class":"foreign"}])");
  auto split = opts;
  split.files.clear();
  EXPECT_EQ(lhd::compute_run_id(combined), lhd::compute_run_id(split));
  combined.metadata = std::make_shared<const livehd::metadata::Bundle>(R"([{"class":"hint","x":929.1233919228121}])");
  split.metadata = std::make_shared<const livehd::metadata::Bundle>(R"([{"class":"hint","x":929.123391922812}])");
  EXPECT_NE(lhd::compute_run_id(combined), lhd::compute_run_id(split));

  for (const auto* key : {"synth.metadata", "synth.tune.file", "sim.tune.file", "synth.place.row_access"}) {
    args = {"lhd", "synth", "top.v", "--set", std::string(key) + "=" + file};
    argv.clear();
    for (auto& a : args) {
      argv.push_back(a.data());
    }
    auto removed = lhd::parse_args(argv.size(), argv.data());
    EXPECT_THROW(lhd::load_metadata(removed), lhd::Lhd_error);
  }
  const auto listed = lhd::list_set_options();
  for (const auto* method : {"pass.abc", "pass.bsyn"}) {
    for (const auto* flag : {"tune_file", "tune_metadata", "tune_design"}) {
      const auto key = std::string(method) + "." + flag;
      EXPECT_TRUE(std::none_of(listed.begin(), listed.end(), [&](const auto& option) { return option.name == key; }));
      lhd::Options internal;
      internal.command = "synth";
      internal.sets.emplace_back(key, "x");
      EXPECT_THROW(lhd::check_known_set_passes(internal), lhd::Lhd_error);
    }
  }
  std::remove(file.c_str());
}

TEST(LhdOptions, DebugAcceptsBareRepeatedAndExplicitSelectors) {
  const auto parse = [](std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    return lhd::parse_args(static_cast<int>(argv.size()), argv.data());
  };
  EXPECT_TRUE(parse({"lhd", "compile", "input.v"}).debug.empty());
  EXPECT_EQ(parse({"lhd", "compile", "input.v", "-d"}).debug, "all");
  const auto before_option = parse({"lhd", "compile", "input.v", "-d", "--stats"});
  EXPECT_EQ(before_option.debug, "all");
  EXPECT_EQ(parse({"lhd", "compile", "input.v", "--debug"}).debug, "all");
  EXPECT_EQ(parse({"lhd", "compile", "input.v", "--debug="}).debug, "all");
  EXPECT_EQ(parse({"lhd", "compile", "input.v", "--debug=aegraph-rule"}).debug, "aegraph-rule");
  EXPECT_EQ(parse({"lhd", "compile", "input.v", "-d", "aegraph-rule", "-d", "pass.abc"}).debug, "aegraph-rule,pass.abc");
  const auto positional = parse({"lhd", "compile", "-d", "aegraph-rule", "input.v"});
  EXPECT_EQ(positional.debug, "aegraph-rule");
  ASSERT_EQ(positional.files.size(), 1u);
  EXPECT_EQ(positional.files.front(), "input.v");
}

// Owner rule 2026-12-02: no result may depend on elapsed time. The synthesis-side wall-clock limits are retired with
// a hint naming the deterministic counter that replaces them, and none is listed.
TEST(LhdOptions, RetiredSynthesisTimeLimitsAreRefused) {
  const auto listed = lhd::list_set_options();
  for (const auto* name : {"synth.tune.time_ms", "compile.formal.timeout"}) {
    SCOPED_TRACE(name);
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; }));
  }
  EXPECT_NE(lhd::retired_set_hint("synth", "tune.time_ms").find("synth.tune.attempts"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("pass.abc", "tune_time_ms").find("synth.tune.patience"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("pass.bsyn", "tune_time_ms").find("synth.tune.patience"), std::string_view::npos);
  EXPECT_NE(lhd::retired_set_hint("pass.formal", "timeout").find("question_budget"), std::string_view::npos);
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [](const auto& o) { return o.name == "compile.formal.question_budget"; }));
}

// The LEC / formal verify wall-clock budgets are retired (owner rule 2026-12-02): each refuses with a hint naming
// its deterministic replacement, which is listed; the one watchdog is listed and not retired.
TEST(LhdOptions, RetiredFormalTimeLimitsAreRefused) {
  const auto listed = lhd::list_set_options();
  const std::pair<const char*, const char*> retired[] = {
      {            "timeout",      "formal.work_budget"},
      {    "confirm_timeout", "formal.lec.confirm_work"},
      {"spec_mining_timeout", "formal.spec_mining_work"},
      {        "pdr_timeout",    "formal.pdr_conflicts"},
      {        "sec_timeout",    "formal.sec_conflicts"},
      {         "abc_budget",    "formal.abc_conflicts"},
  };
  for (const auto& [flag, replacement] : retired) {
    SCOPED_TRACE(flag);
    EXPECT_NE(lhd::retired_set_hint("pass.lec", flag).find(replacement), std::string_view::npos);
  }
  for (const auto* name : {"formal.timeout", "formal.pdr_timeout", "formal.sec_timeout", "formal.abc_budget"}) {
    SCOPED_TRACE(name);
    EXPECT_FALSE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; }));
  }
  for (const auto* name : {"formal.work_budget", "formal.watchdog_s", "formal.pdr_conflicts", "lhd.ram_host_share"}) {
    SCOPED_TRACE(name);
    EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [&](const auto& o) { return o.name == name; }));
  }
  EXPECT_TRUE(lhd::retired_set_hint("pass.lec", "watchdog_s").empty());
}

TEST(LhdOptions, OptionFilesExpandInPlace) {
  namespace fs = std::filesystem;
  const auto dir = fs::temp_directory_path() / std::format("lhd_option_files_{}", ::getpid());
  fs::create_directories(dir);
  const auto put = [&](const std::string& name, const std::string& text) {
    const auto path = (dir / name).string();
    std::ofstream(path) << text;
    return path;
  };
  const auto libs = put("libs.opts", "# the cell libraries\n--set synth.liberty=a.lib,b.lib\n");
  const auto main = put("run.opts",
                        "synth  --top 'my top'   # one option or several per line\n"
                        "--set \"synth.sdc=dir with blank/top.sdc\" \\\n  --workdir W\\ 1\n"
                        "@" + libs + "\n"
                        "''  top.v \\#not-a-comment a#b\n");
  using Args = std::vector<std::string>;
  EXPECT_EQ(lhd::expand_option_files({"lhd", "@" + main, "--stats"}),
            (Args{"lhd", "synth", "--top", "my top", "--set", "synth.sdc=dir with blank/top.sdc", "--workdir", "W 1", "--set", "synth.liberty=a.lib,b.lib", "",
                  "top.v", "#not-a-comment", "a#b", "--stats"}));
  // argv[0], a lone '@' and everything after a bare `--` stay as they are.
  EXPECT_EQ(lhd::expand_option_files({"@lhd", "@", "--", "@" + main}), (Args{"@lhd", "@", "--", "@" + main}));
  const auto raw = put("raw.opts", "sim -- @kept\n");
  EXPECT_EQ(lhd::expand_option_files({"lhd", "@" + raw, "@" + libs}), (Args{"lhd", "sim", "--", "@kept", "@" + libs}));

  // The expanded options parse like typed ones.
  auto args = lhd::expand_option_files({"lhd", "@" + main});
  std::vector<char*> argv;
  for (auto& a : args) {
    argv.push_back(a.data());
  }
  argv.resize(10);  // up to the Liberty list
  lhd::Options opts;
  try {
    opts = lhd::parse_args(static_cast<int>(argv.size()), argv.data());
  } catch (const lhd::Lhd_error& error) {
    FAIL() << error.msg;
  }
  EXPECT_EQ(opts.command, "synth");
  EXPECT_EQ(opts.top, "my top");
  EXPECT_EQ(opts.workdir, "W 1");
  EXPECT_TRUE(std::ranges::find(opts.sets, std::pair<std::string, std::string>{"synth.liberty", "a.lib,b.lib"}) != opts.sets.end());

  const auto expect_error = [](const std::vector<std::string>& given, std::string_view cls, std::string_view text) {
    try {
      (void)lhd::expand_option_files(given);
      FAIL() << "accepted " << given.back();
    } catch (const lhd::Lhd_error& error) {
      EXPECT_EQ(error.cls, cls);
      EXPECT_NE(error.msg.find(text), std::string::npos) << error.msg;
    }
  };
  expect_error({"lhd", "@" + (dir / "absent.opts").string()}, "missing_file", "options file not found");
  expect_error({"lhd", "@" + dir.string()}, "missing_file", "options file not found");
  const auto fifo = (dir / "pipe.opts").string();
  ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
  expect_error({"lhd", "@" + fifo}, "missing_file", "options file not found");
  expect_error({"lhd", "@" + put("open.opts", "--top 'unfinished\n")}, "usage", "unterminated ' quote");
  const auto loop = (dir / "loop.opts").string();
  put("loop.opts", "--stats @" + loop + "\n");
  expect_error({"lhd", "@" + loop}, "usage", "includes itself");
  fs::remove_all(dir);
}

// Benchmark recording is an output of the invocation.
TEST(LhdOptions, BenchIsAFlagNotAnInput) {
  const auto parse = [](std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& arg : args) {
      argv.push_back(arg.data());
    }
    return lhd::parse_args(static_cast<int>(argv.size()), argv.data());
  };
  const auto plain = parse({"lhd", "compile", "unused.prp"});
  EXPECT_FALSE(plain.bench);
  EXPECT_TRUE(plain.bench_path.empty());

  const auto bare = parse({"lhd", "compile", "unused.prp", "--bench"});
  EXPECT_TRUE(bare.bench);
  EXPECT_FALSE(bare.bench_hw);
  EXPECT_EQ(bare.bench_path, "lhd_bench.json");
  EXPECT_EQ(bare.sets, plain.sets);
  EXPECT_EQ(bare.files, plain.files) << "the word after --bench is a source, not its value";
  EXPECT_EQ(lhd::compute_run_id(bare), lhd::compute_run_id(plain));

  const auto named = parse({"lhd", "--bench=out/trace.json", "synth", "unused.prp"});
  EXPECT_EQ(named.bench_path, "out/trace.json");
  EXPECT_EQ(named.command, "synth");

  const auto hw = parse({"lhd", "compile", "unused.prp", "--bench-hw"});
  EXPECT_TRUE(hw.bench && hw.bench_hw);
  EXPECT_EQ(hw.bench_path, "lhd_bench.json");

  // after a bare -- everything belongs to the source reader
  const auto raw = parse({"lhd", "compile", "unused.v", "--", "--bench"});
  EXPECT_FALSE(raw.bench);

  std::vector<std::string> bad{"lhd", "compile", "unused.prp", "--bench="};
  std::vector<char*> argv;
  for (auto& arg : bad) {
    argv.push_back(arg.data());
  }
  try {
    (void)lhd::parse_args(static_cast<int>(argv.size()), argv.data());
    FAIL() << "accepted --bench=";
  } catch (const lhd::Lhd_error& error) {
    EXPECT_EQ(error.cls, "usage");
  }
}
