// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "diag.hpp"

#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

#include "gtest/gtest.h"

using livehd::diag::Diagnostic;
using livehd::diag::Severity;
using livehd::diag::Sink;
using livehd::diag::Span;

namespace {

Diagnostic make_error() {
  return Diagnostic{.severity = Severity::error,
                    .code = "range-fit",
                    .category = "type",
                    .pass = "upass.attributes",
                    .message = "value -1 does not fit unsigned type U8 [0,255]",
                    .hint = "use an explicit bit-select e#[0..=7]"};
}

}  // namespace

TEST(diag, emit_counts_and_records) {
  Sink s;
  s.set_jsonl_path("off");  // in-memory only; don't litter the sandbox
  s.emit(make_error());
  EXPECT_TRUE(s.has_errors());
  EXPECT_EQ(s.count(Severity::error), 1u);
  EXPECT_EQ(s.count(Severity::warning), 0u);
  ASSERT_EQ(s.records().size(), 1u);
  EXPECT_EQ(s.records()[0].code, "range-fit");
  EXPECT_EQ(s.records()[0].category, "type");
}

TEST(diag, warning_is_not_an_error) {
  Sink s;
  s.set_jsonl_path("off");
  Diagnostic w{.severity = Severity::warning, .code = "shadow", .category = "name", .pass = "inou.prp", .message = "shadowed name x"};
  s.emit(std::move(w));
  EXPECT_FALSE(s.has_errors());
  EXPECT_EQ(s.count(Severity::warning), 1u);
}

TEST(diag, writes_jsonl_to_file_by_default_path) {
  auto path = testing::TempDir() + "/diag_out.jsonl";
  std::remove(path.c_str());
  {
    Sink s;
    s.set_jsonl_path(path);  // explicit file destination (default would be diagnostics.jsonl)
    s.emit(make_error());
  }  // sink destructed; file already flushed per-line
  std::ifstream f(path);
  ASSERT_TRUE(f.good());
  std::string line;
  std::getline(f, line);
  EXPECT_NE(line.find("\"code\":\"range-fit\""), std::string::npos);
  EXPECT_NE(line.find("\"category\":\"type\""), std::string::npos);
  std::remove(path.c_str());
}

TEST(diag, steps_share_one_fresh_jsonl_file) {
  const auto path = testing::TempDir() + "/diag_steps.jsonl";
  std::ofstream(path) << "previous run\n";
  Sink s;
  s.set_human_stderr(false);
  for (const auto* step : {"compile", "synth"}) {
    s.clear();
    s.set_jsonl_path(path);
    s.set_step(step);
    auto diagnostic = make_error();
    diagnostic.message = step;
    s.emit(std::move(diagnostic));
  }
  s.clear();
  std::ifstream file(path);
  std::string line;
  ASSERT_TRUE(std::getline(file, line));
  EXPECT_NE(line.find("compile"), std::string::npos);
  ASSERT_TRUE(std::getline(file, line));
  EXPECT_NE(line.find("synth"), std::string::npos);
  EXPECT_FALSE(std::getline(file, line));
  std::remove(path.c_str());
}

TEST(diag, mute_scope_keeps_trial_off_the_output_channels) {
  auto path = testing::TempDir() + "/diag_muted.jsonl";
  std::remove(path.c_str());
  {
    Sink s;
    s.set_jsonl_path(path);
    s.set_human_stderr(false);
    const auto mark = s.mark();
    {
      livehd::diag::Mute_scope mute(s);
      s.emit(make_error());
      EXPECT_EQ(s.records().size(), 1u);  // the caller can still inspect the trial
      EXPECT_TRUE(s.has_errors());
    }
    s.rollback(mark);
    EXPECT_FALSE(s.has_errors());
    EXPECT_TRUE(s.records().empty());
    s.emit(make_error());  // the same record after the trial is genuine, not deduped
    EXPECT_EQ(s.records().size(), 1u);
  }
  std::ifstream f(path);
  ASSERT_TRUE(f.good());
  std::string line;
  int lines = 0;
  while (std::getline(f, line)) {
    ++lines;
    EXPECT_NE(line.find("\"seq\":0"), std::string::npos);  // the muted trial consumed no seq
  }
  EXPECT_EQ(lines, 1);
  std::remove(path.c_str());
}

TEST(diag, jsonl_off_suppresses_file) {
  auto path = testing::TempDir() + "/diag_none.jsonl";
  std::remove(path.c_str());
  Sink s;
  s.set_jsonl_path("off");  // no JSON file
  s.set_human_stderr(false);
  s.emit(make_error());
  std::ifstream f(path);
  EXPECT_FALSE(f.good());             // file never created
  EXPECT_EQ(s.records().size(), 1u);  // but still accumulated in memory
}

TEST(diag, text_uses_livehd_prefix) {
  Diagnostic d = make_error();
  d.span = Span{.file = "pp.prp", .start_line = 10, .start_col = 9};
  auto txt = livehd::diag::to_text(d);
  // gcc/clang style: livehd:<file>:<line>:<col>:<severity>:<message>
  EXPECT_NE(txt.find("livehd:pp.prp:10:9:error:"), std::string::npos);
  EXPECT_NE(txt.find("livehd:pp.prp:10:9:help:"), std::string::npos);
  EXPECT_EQ(txt.find("error["), std::string::npos);  // old format gone
}

TEST(diag, jsonl_has_core_fields_and_null_span) {
  auto line = livehd::diag::to_jsonl(make_error(), 7);
  EXPECT_NE(line.find("\"schema_version\":1"), std::string::npos);
  EXPECT_NE(line.find("\"severity\":\"error\""), std::string::npos);
  EXPECT_NE(line.find("\"code\":\"range-fit\""), std::string::npos);
  EXPECT_NE(line.find("\"category\":\"type\""), std::string::npos);
  EXPECT_NE(line.find("\"pass\":\"upass.attributes\""), std::string::npos);
  EXPECT_NE(line.find("\"span\":null"), std::string::npos);
  EXPECT_NE(line.find("\"hint\":\"use an explicit bit-select e#[0..=7]\""), std::string::npos);
  EXPECT_NE(line.find("\"seq\":7"), std::string::npos);
  // single line
  EXPECT_EQ(line.find('\n'), std::string::npos);
}

TEST(diag, jsonl_escapes_quotes_and_emits_span_object) {
  Diagnostic d = make_error();
  d.message = "bad \"quote\" and\nnewline";
  d.span = Span{.file = "foo.prp", .start_byte = 120, .end_byte = 135, .start_line = 12, .start_col = 7};
  d.see = {"https://masc-ucsc.github.io/docs/pyrope/07-typesystem/"};
  auto line = livehd::diag::to_jsonl(d, 1);
  EXPECT_NE(line.find("\\\"quote\\\""), std::string::npos);
  EXPECT_NE(line.find("\\n"), std::string::npos);
  EXPECT_NE(line.find("\"span\":{"), std::string::npos);
  EXPECT_NE(line.find("\"file\":\"foo.prp\""), std::string::npos);
  EXPECT_NE(line.find("\"start_byte\":120"), std::string::npos);
  EXPECT_NE(line.find("\"start_line\":12"), std::string::npos);
  EXPECT_NE(line.find("\"see\":["), std::string::npos);
}

TEST(diag, text_degrades_without_span) {
  auto txt = livehd::diag::to_text(make_error());  // no span
  EXPECT_NE(txt.find("livehd:error:"), std::string::npos);
  EXPECT_NE(txt.find("livehd:help:"), std::string::npos);
}

TEST(diag, text_shows_location_with_span) {
  Diagnostic d = make_error();
  d.span = Span{.file = "foo.prp", .start_line = 12, .start_col = 7};
  auto txt = livehd::diag::to_text(d);
  EXPECT_NE(txt.find("livehd:foo.prp:12:7:error:"), std::string::npos);
  EXPECT_NE(txt.find("livehd:foo.prp:12:7:help:"), std::string::npos);
}

TEST(diag, dedup_within_step) {
  Sink s;
  s.emit(make_error());
  s.emit(make_error());  // identical (code, span, message) -> suppressed
  EXPECT_EQ(s.records().size(), 1u);

  s.set_step("next");  // new step resets dedup
  s.emit(make_error());
  EXPECT_EQ(s.records().size(), 2u);
}

TEST(diag, fatal_throws) {
  Sink s;
  EXPECT_THROW(s.fatal(make_error()), std::runtime_error);
  EXPECT_TRUE(s.has_errors());
  EXPECT_EQ(s.records().size(), 1u);
}

TEST(diag, global_sink_is_stable) {
  auto& a = livehd::diag::sink();
  auto& b = livehd::diag::sink();
  EXPECT_EQ(&a, &b);
}

TEST(diag, builder_builds_full_record) {
  auto d = livehd::diag::err("upass.bitwidth", "negative-shift", "bitwidth")
               .at(Span{.file = "foo.prp", .start_line = 3, .start_col = 9})
               .msg("shift amount is always negative (range [{}, {}])", -4, -1)
               .hint("a shift / bit-select count must be >= 0")
               .note("declared here", Span{.file = "foo.prp", .start_line = 1})
               .build();
  EXPECT_EQ(d.severity, Severity::error);
  EXPECT_EQ(d.code, "negative-shift");
  EXPECT_EQ(d.category, "bitwidth");
  EXPECT_EQ(d.pass, "upass.bitwidth");
  EXPECT_EQ(d.message, "shift amount is always negative (range [-4, -1])");
  EXPECT_EQ(d.span.start_line.value_or(0), 3u);
  ASSERT_EQ(d.notes.size(), 1u);
  EXPECT_EQ(d.notes[0].message, "declared here");
}

TEST(diag, builder_at_resolved_spans_carries_notes) {
  hhds::Source_locator sl;
  const auto a = sl.mint("src/a.prp", 0, 3, 1);
  const auto b = sl.mint("src/a.prp", 4, 7, 2);
  const auto comb = sl.combine({a, b});

  auto d = livehd::diag::warn("upass.runner", "unset-unused-field", "type").at(sl.resolve_spans(comb), "reached via this site").msg("field never read").build();
  EXPECT_EQ(d.severity, Severity::warning);
  EXPECT_EQ(d.span.start_byte.value_or(99), 0u);  // primary anchor
  ASSERT_EQ(d.notes.size(), 1u);                  // the second parent rides as a note
  EXPECT_EQ(d.notes[0].message, "reached via this site");
  EXPECT_EQ(d.notes[0].span.start_line.value_or(0), 2u);
}

TEST(diag, builder_fatal_throws_and_records) {
  // Builder terminals go through the process-global sink.
  auto& s = livehd::diag::sink();
  s.clear();
  s.set_jsonl_path("off");
  s.set_human_stderr(false);
  EXPECT_THROW(livehd::diag::err("test", "tolg-error", "internal").msg("boom").fatal(), std::runtime_error);
  EXPECT_TRUE(s.has_errors());
  s.clear();
}

TEST(diag, text_renders_excerpt_with_locator) {
  hhds::Source_locator sl;
  sl.set_file_content("foo.prp", std::string("mut x = 1\ny = x << amt\n"));
  const auto id = sl.mint("foo.prp", 14, 22, 2);  // "x << amt"

  Diagnostic d = make_error();
  d.span = sl.resolve_span(id);
  const auto txt = livehd::diag::to_text(d, &sl);
  EXPECT_NE(txt.find("livehd:foo.prp:2:5:error:"), std::string::npos);
  EXPECT_NE(txt.find("2 | y = x << amt"), std::string::npos);
  EXPECT_NE(txt.find("  |     ^~~~~~~~"), std::string::npos);
  // The same record without a locator degrades to the plain line.
  EXPECT_EQ(livehd::diag::to_text(d).find('|'), std::string::npos);
}

TEST(diag, locator_scope_restores_previous) {
  hhds::Source_locator sl;
  auto& s = livehd::diag::sink();
  EXPECT_EQ(s.locator(), nullptr);
  {
    livehd::diag::Locator_scope scope(&sl);
    EXPECT_EQ(s.locator(), &sl);
  }
  EXPECT_EQ(s.locator(), nullptr);
}

TEST(diag, info_is_not_an_error) {
  // Builder terminals go through the process-global sink (like builder_fatal_*).
  auto& s = livehd::diag::sink();
  s.clear();
  s.set_jsonl_path("off");
  s.set_human_stderr(false);
  // A progress/info record is below warning: it counts in its own bucket but
  // never flips has_errors() (so the exit code is unaffected).
  livehd::diag::set_debug("pass.lec");  // info is a `-d` log: it exists only when its category is named
  livehd::diag::info("pass.lec", "lec-block-proven", "progress")
      .msg("lec block 'adder' pass")
      .verdict("pass")
      .engine("ind")
      .duration_ms(42)
      .attr("bound", "6")
      .emit();
  EXPECT_FALSE(s.has_errors());
  EXPECT_EQ(s.count(Severity::error), 0u);
  EXPECT_EQ(s.count(Severity::info), 1u);
  ASSERT_EQ(s.records().size(), 1u);
  EXPECT_EQ(s.records()[0].verdict, "pass");
  EXPECT_EQ(s.records()[0].engine, "ind");
  EXPECT_EQ(s.records()[0].duration_ms, 42);
  livehd::diag::set_debug("");
  s.clear();
}

TEST(diag, info_severity_string_and_jsonl_payload) {
  EXPECT_EQ(livehd::diag::to_string(Severity::info), "info");
  Diagnostic d{.severity = Severity::info, .code = "lec-block-refuted", .category = "progress", .pass = "pass.lec", .message = "lec block 'cpu' fail"};
  d.verdict = "fail";
  d.engine = "bmc";
  d.duration_ms = 1234;
  d.attrs = {
      {  "bound",      "6"},
      {"witness", "step 2"}
  };
  auto line = livehd::diag::to_jsonl(d, 3);
  EXPECT_NE(line.find("\"severity\":\"info\""), std::string::npos);
  EXPECT_NE(line.find("\"verdict\":\"fail\""), std::string::npos);
  EXPECT_NE(line.find("\"engine\":\"bmc\""), std::string::npos);
  EXPECT_NE(line.find("\"duration_ms\":1234"), std::string::npos);
  EXPECT_NE(line.find("\"attrs\":{\"bound\":\"6\",\"witness\":\"step 2\"}"), std::string::npos);
  // The human channel carries a compact suffix.
  auto txt = livehd::diag::to_text(d);
  EXPECT_NE(txt.find("livehd:info:"), std::string::npos);
  EXPECT_NE(txt.find("[verdict=fail engine=bmc 1234ms]"), std::string::npos);
}

TEST(diag, ephemeral_progress_is_pretty_or_jsonl_and_not_counted) {
  Sink s;
  s.set_jsonl_path("off");
  s.set_human_stderr(true);

  testing::internal::CaptureStderr();
  s.progress("pass.abc", "PROGRESS pass.abc completed=1 region='m__c7'",
             {
                 {"completed",     "1"},
                 {   "region", "m__c7"}
  });
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "PROGRESS pass.abc completed=1 region='m__c7'\n");
  EXPECT_TRUE(s.records().empty());
  EXPECT_EQ(s.count(Severity::info), 0u);

  s.set_stderr_jsonl(true);
  testing::internal::CaptureStderr();
  s.progress("pass.abc", "PROGRESS pass.abc completed=2 region='m__c8'",
             {
                 {"completed",     "2"},
                 {   "region", "m__c8"}
  });
  const auto json = testing::internal::GetCapturedStderr();
  EXPECT_NE(json.find("\"kind\":\"progress\""), std::string::npos);
  EXPECT_NE(json.find("\"pass\":\"pass.abc\""), std::string::npos);
  EXPECT_NE(json.find("\"seq\":1"), std::string::npos);
  EXPECT_NE(json.find("\"attrs\":{\"completed\":\"2\",\"region\":\"m__c8\"}"), std::string::npos);

  s.set_human_stderr(false);  // -q policy
  testing::internal::CaptureStderr();
  s.progress("pass.abc", "PROGRESS pass.abc completed=3");
  EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
}

TEST(diag, error_without_payload_serializes_unchanged) {
  // A plain error must not gain any of the new optional keys.
  auto line = livehd::diag::to_jsonl(make_error(), 1);
  EXPECT_EQ(line.find("\"verdict\""), std::string::npos);
  EXPECT_EQ(line.find("\"engine\""), std::string::npos);
  EXPECT_EQ(line.find("\"duration_ms\""), std::string::npos);
  EXPECT_EQ(line.find("\"attrs\""), std::string::npos);
}

TEST(diag, progress_category_is_known) { EXPECT_TRUE(livehd::diag::is_known_category("progress")); }

TEST(diag, category_vocabulary_is_pinned) {
  EXPECT_TRUE(livehd::diag::is_known_category("bitwidth"));
  EXPECT_TRUE(livehd::diag::is_known_category("io"));
  EXPECT_FALSE(livehd::diag::is_known_category("missing_file"));  // folded into "io"
  EXPECT_FALSE(livehd::diag::is_known_category("attributes"));    // folded into "type"
  EXPECT_FALSE(livehd::diag::is_known_category("bitwdith"));      // typos must not pass
}

TEST(diag, log_levels_default_to_silent_and_follow_the_d_words) {
  auto& s = livehd::diag::sink();
  s.clear();
  s.set_jsonl_path("off");
  s.set_human_stderr(false);
  livehd::diag::set_debug("");
  livehd::diag::set_stats(false);
  EXPECT_FALSE(livehd::diag::enabled("pass.abc"));
  // No -d: info and stat build nothing and record nothing; outcome always does.
  livehd::diag::info("pass.abc", "x", "progress").msg("detail {}", 1).attr("k", "v").emit();
  livehd::diag::stat("pass.abc", "x", "progress").msg("summary {}", 1).emit();
  EXPECT_EQ(s.records().size(), 0u);
  livehd::diag::outcome("pass.abc", "x", "progress").msg("short").emit();
  EXPECT_EQ(s.records().size(), 1u);
  s.clear();

  // --stats shows stat(), still not info().
  livehd::diag::set_stats(true);
  livehd::diag::info("pass.abc", "x", "progress").msg("detail").emit();
  livehd::diag::stat("pass.abc", "x", "progress").msg("summary").emit();
  ASSERT_EQ(s.records().size(), 1u);
  EXPECT_EQ(s.records()[0].message, "summary");
  livehd::diag::set_stats(false);
  s.clear();

  // A word matches whole dotted segments; several words and `all` work.
  livehd::diag::set_debug("synth.place,semdiff");
  EXPECT_TRUE(livehd::diag::enabled("synth.place"));
  EXPECT_TRUE(livehd::diag::enabled("synth.place.legalize"));
  EXPECT_TRUE(livehd::diag::enabled("pass.semdiff"));
  EXPECT_FALSE(livehd::diag::enabled("synth"));
  EXPECT_FALSE(livehd::diag::enabled("pass.place"));
  EXPECT_FALSE(livehd::diag::enabled("synth.placement"));
  EXPECT_FALSE(livehd::diag::enabled("pass.abc"));
  livehd::diag::add_debug("abc");
  EXPECT_TRUE(livehd::diag::enabled("pass.abc"));
  livehd::diag::set_debug("all");
  EXPECT_TRUE(livehd::diag::enabled("anything.at.all"));
  livehd::diag::info("pass.abc", "x", "progress").msg("detail").emit();
  EXPECT_EQ(s.records().size(), 1u);
  livehd::diag::set_debug("");
  EXPECT_FALSE(livehd::diag::enabled("pass.abc"));
  s.clear();
}

TEST(diag, stderr_info_filter_covers_all_producers_and_renderers) {
  auto& s = livehd::diag::sink();
  for (bool json : {false, true}) {
    for (const auto filter : {"", "unrelated", "aegraph-rule", "aegraph", "all"}) {
      s.clear();
      s.set_jsonl_path("off");
      s.set_human_stderr(true);
      s.set_stderr_jsonl(json);
      livehd::diag::set_debug(filter);
      livehd::diag::set_stats(true);
      testing::internal::CaptureStderr();
      livehd::diag::info("pass.aegraph", "aegraph-rule", "progress").msg("detail record").emit();
      livehd::diag::stat("pass.aegraph", "aegraph-rule", "progress").msg("statistics record").emit();
      livehd::diag::outcome("pass.aegraph", "aegraph-rule", "progress").msg("outcome record").emit();
      // Direct emission models cache replay: the record was collected in an
      // earlier invocation, potentially with a different debug filter.
      s.emit(Diagnostic{.severity = Severity::info, .code = "aegraph-rule", .category = "progress", .pass = "pass.aegraph", .message = "replayed record"});
      livehd::diag::warn("pass.other", "warning", "internal").msg("visible warning").emit();
      s.emit(make_error());
      const auto output = testing::internal::GetCapturedStderr();
      const bool selected = std::string_view{filter} != "" && std::string_view{filter} != "unrelated";
      for (const auto message : {"detail record", "statistics record", "outcome record", "replayed record"}) {
        EXPECT_EQ(output.find(message) != std::string::npos, selected) << filter << ": " << output;
      }
      EXPECT_NE(output.find("visible warning"), std::string::npos);
      EXPECT_NE(output.find("value -1 does not fit"), std::string::npos);
      EXPECT_EQ(s.count(Severity::info), selected ? 4u : 3u);  // reports retain collected records
    }
  }
  livehd::diag::set_debug("");
  livehd::diag::set_stats(false);
  s.set_human_stderr(false);
  s.set_stderr_jsonl(false);
  s.clear();
}

TEST(diag, jsonl_destination_filters_stderr_but_retains_file_records) {
  livehd::diag::set_debug("");
  Diagnostic d{.severity = Severity::info, .code = "cached-detail", .category = "progress", .pass = "pass.abc", .message = "saved detail"};
  Sink s;
  s.set_jsonl_path("-");
  s.set_human_stderr(true);
  s.set_stderr_jsonl(true);
  testing::internal::CaptureStderr();
  s.emit(d);
  EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
  s.clear();
  livehd::diag::set_debug("cached-detail");
  testing::internal::CaptureStderr();
  s.emit(d);
  EXPECT_EQ(testing::internal::GetCapturedStderr(), livehd::diag::to_jsonl(d, 0) + "\n");
  livehd::diag::set_debug("");
  s.clear();
  const auto path = testing::TempDir() + "/filtered_info.jsonl";
  s.set_jsonl_path(path);
  testing::internal::CaptureStderr();
  s.emit(d);
  EXPECT_TRUE(testing::internal::GetCapturedStderr().empty());
  s.clear();
  std::ifstream f(path);
  std::string line;
  std::getline(f, line);
  EXPECT_EQ(line, livehd::diag::to_jsonl(d, 0));
  std::remove(path.c_str());
}
