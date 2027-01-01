// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_cache.hpp"

#include <fstream>

#include "gtest/gtest.h"

namespace lhd {
namespace {
namespace fs = std::filesystem;
class PhysicalCache : public ::testing::Test {
protected:
  fs::path root;
  void SetUp() override {
    root = fs::path(std::getenv("TEST_TMPDIR")) / ::testing::UnitTest::GetInstance()->current_test_info()->name();
    fs::create_directories(root);
    write("compiled/library.txt", "original source and interfaces");
    write("compiled/graph/body.bin", "compiled attributes and logic");
    write("technology.lib", "original timing model");
    write("net/library.txt", "repaired color instances and inter-color buffers");
    write("net/graph/body.bin", "repaired masters, connectivity, positions and RC");
    write("place/out.def", "final DEF");
    write("place/qor.json", "{}");
    write("place/pcrs_clock.json", "{\"mode\":\"tree\"}");
    write("place/pcrs_clock.sdc", "set_propagated_clock [all_clocks]\n");
    write("place/preroute.json", "{\"accepted_nets\":1,\"vias\":2}");
    write("place/power_grid.json", "{\"profile\":\"pg_fixture\",\"channels\":[]}");
    write("place/route_options.json", "{\"global_model\":\"auto\"}");
    write("place/sat_route_grid.json", "{\"bins_x\":128,\"horizontal\":[0.5]}");
    write("place/sat_route_guard.json", "{\"accepted\":true}");
    write("place/io_resynth.json", "{\"boundary_ps\":213.3134765625}");
    write("place/magnet.json", "{\"groups\":[{\"id\":1,\"members\":[\"red/ram\",\"blue/ram\"]}]}");
    write("place/macro_animation.html", "<!doctype html><title>Measured macro frames</title>");
    write("place/macro/fixed.def", "ordinary fixed member coordinates");
    write("place/macro/gp_history.json", "{\"magnet_round\":1}");
    write("place/macro/gp_history.jsonl", "{\"macro_move_max\":0.01}\n");
  }
  void write(const fs::path& path, const std::string& text) {
    fs::create_directories((root / path).parent_path());
    std::ofstream(root / path) << text;
  }
  Physical_cache cache(std::string descriptor = "engine and resolved options") {
    return Physical_cache(root / "cache", root / "compiled", std::move(descriptor), {(root / "technology.lib").string()});
  }
};

TEST_F(PhysicalCache, CoreSearchRestoresOneCompleteRoutedAttempt) {
  const std::vector<std::string> outputs
      = {(root / "synth/route/routed.def").string(), (root / "export/layout.def").string(), (root / "place_calibration.json").string(),
         (root / "place_lessons.json").string(),     (root / "synth/timing.json").string(), (root / "export").string(),
         (root / "rtl").string()};
  const auto saved = {"synth/net/graph",         "synth/place/out.def", "synth/route/routed.def",     "synth/timing.json",
                      "steps/route/entry/index", "export/layout.def",   "export/library.txt",         "export/graph_1/body.bin",
                      "rtl/top.v",               "rtl/top.v.map",       "physical_cache/manifest.json", "synth/qor.json.bsyn.json"};
  // One word, so the content check below reads it back like the other files.
  const std::string rtl_manifest = R"({"units":[{"name":"top","file":"top.v"}]})";
  write("rtl/manifest.json", rtl_manifest);
  const auto retained = {"place_calibration.json", "place_lessons.json", "export/other.txt", "synth/other.txt"};
  for (auto path : saved) {
    write(path, "selected");
  }
  for (auto path : retained) {
    write(path, "first");
  }
  {
    Routed_trial trial(root);
    trial.save(true, outputs);
    for (auto path : saved) {
      write(path, "rejected");
    }
    write("rtl/manifest.json", "rejected");
    write("synth/route/stale", "rejected");
    for (auto path : retained) {
      write(path, "both");
    }
    trial.restore();
  }
  for (auto path : saved) {
    std::string content;
    std::ifstream(root / path) >> content;
    EXPECT_EQ(content, "selected") << path;
  }
  std::string manifest;
  std::ifstream(root / "rtl/manifest.json") >> manifest;
  EXPECT_EQ(manifest, rtl_manifest);
  EXPECT_FALSE(fs::exists(root / "synth/route/stale"));
  for (auto path : retained) {
    std::string history;
    std::ifstream(root / path) >> history;
    EXPECT_EQ(history, "both") << path;
  }
  for (const auto& entry : fs::directory_iterator(root)) {
    EXPECT_FALSE(entry.path().filename().string().starts_with(".routed."));
  }
}

TEST_F(PhysicalCache, RestoresMeasuredCoverOnlyOnAValidatedHit) {
  const auto record = root / "mapper/physical_record.json";
  write(record, "measured");
  cache().publish(root / "net", root / "place", {}, record);
  write(record, "remapped");
  ASSERT_FALSE(cache("changed").restore(root / "restored/net", root / "restored/place", {}, record));
  std::string value;
  std::ifstream(record) >> value;
  EXPECT_EQ(value, "remapped");
  ASSERT_TRUE(cache().restore(root / "restored/net", root / "restored/place", {}, record));
  std::ifstream(record) >> value;
  EXPECT_EQ(value, "measured");
}

TEST_F(PhysicalCache, RouteReportsBelongToTheRestoredGeneration) {
  for (const auto* file : {"routed.def", "feedback.tsv", "findings.tsv", "stats.json"}) {
    write(fs::path("route") / file, "routed");
  }
  const auto reports = {"clock_audit.json", "post_hold.json", "post_size.json", "si.json"};
  for (const auto* file : reports) {
    write(fs::path("route") / file, "measured");
  }
  cache("measured").publish(root / "net", root / "place", root / "route");
  const auto restored = root / "restored";
  ASSERT_TRUE(cache("measured").restore(restored / "net", restored / "place", restored / "route"));
  for (const auto* file : reports) {
    std::string value;
    std::ifstream(restored / "route" / file) >> value;
    EXPECT_EQ(value, "measured");
    fs::remove(root / "route" / file);
  }
  cache("plain").publish(root / "net", root / "place", root / "route");
  ASSERT_TRUE(cache("plain").restore(restored / "net", restored / "place", restored / "route"));
  for (const auto* file : reports) {
    EXPECT_FALSE(fs::exists(restored / "route" / file));
  }
}

TEST_F(PhysicalCache, RestoresTheCompleteRepairedGenerationAcrossFreshInstances) {
  cache().publish(root / "net", root / "place");
  for (int run = 0; run < 2; ++run) {
    auto next = cache();
    ASSERT_TRUE(next.restore(root / "restored/net", root / "restored/place")) << next.reason();
    for (const auto& entry : fs::recursive_directory_iterator(root / "net")) {
      if (entry.is_regular_file()) {
        const auto relative = entry.path().lexically_relative(root / "net");
        std::ifstream a(entry.path()), b(root / "restored/net" / relative);
        EXPECT_EQ((std::string{std::istreambuf_iterator<char>(a), {}}), (std::string{std::istreambuf_iterator<char>(b), {}}));
      }
    }
    std::ifstream route(root / "restored/place/route_options.json");
    EXPECT_EQ((std::string{std::istreambuf_iterator<char>(route), {}}), "{\"global_model\":\"auto\"}");
    std::ifstream grid(root / "restored/place/sat_route_grid.json");
    EXPECT_EQ((std::string{std::istreambuf_iterator<char>(grid), {}}), "{\"bins_x\":128,\"horizontal\":[0.5]}");
    std::ifstream guard(root / "restored/place/sat_route_guard.json");
    EXPECT_EQ((std::string{std::istreambuf_iterator<char>(guard), {}}), "{\"accepted\":true}");
    std::ifstream timing(root / "restored/place/io_resynth.json");
    EXPECT_EQ((std::string{std::istreambuf_iterator<char>(timing), {}}), "{\"boundary_ps\":213.3134765625}");
    for (const auto* name : {"preroute.json", "power_grid.json", "pcrs_clock.json", "pcrs_clock.sdc", "magnet.json", "macro_animation.html", "macro/fixed.def",
                             "macro/gp_history.json", "macro/gp_history.jsonl"}) {
      std::ifstream original(root / "place" / name), restored(root / "restored/place" / name);
      ASSERT_TRUE(restored) << name;
      EXPECT_EQ((std::string{std::istreambuf_iterator<char>(original), {}}), (std::string{std::istreambuf_iterator<char>(restored), {}}));
    }
  }
}

TEST_F(PhysicalCache, LateDependenciesKeyTheGeneration) {
  // A generated LEF exists only after an earlier step ran: it is added after
  // construction and must still key the generation.
  write("generated_cells.lef", "two-row abstracts");
  auto first = cache();
  first.add_dependency((root / "generated_cells.lef").string());
  first.publish(root / "net", root / "place");
  auto same = cache();
  same.add_dependency((root / "generated_cells.lef").string());
  EXPECT_TRUE(same.restore(root / "restored/net", root / "restored/place")) << same.reason();
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  write("generated_cells.lef", "regenerated abstracts");
  auto changed = cache();
  changed.add_dependency((root / "generated_cells.lef").string());
  EXPECT_FALSE(changed.restore(root / "restored/net", root / "restored/place"));
  EXPECT_EQ(changed.reason(), "technology or timing inputs changed");
  // It comes from the design. An edit of one generated memory leaves the places of everything else worth starting from.
  EXPECT_EQ(changed.placement_hint(), root / "cache/artifacts/place/out.def");
  EXPECT_EQ(cache().placement_hint(), root / "cache/artifacts/place/out.def");
}

TEST_F(PhysicalCache, OwnerLedgerDoesNotChangeTheCompiledGraph) {
  const auto digest = physical_design_digest(root / "compiled");
  write("compiled/lhd_owners.json", "design roots at cold publish");
  EXPECT_EQ(physical_design_digest(root / "compiled"), digest);
  cache().publish(root / "net", root / "place");
  fs::remove(root / "compiled/lhd_owners.json");
  auto warm = cache();
  EXPECT_TRUE(warm.restore(root / "restored/net", root / "restored/place")) << warm.reason();
  write("compiled/graph/lhd_owners.json", "unexpected nested file");
  EXPECT_NE(physical_design_digest(root / "compiled"), digest);
  EXPECT_FALSE(cache().restore(root / "changed/net", root / "changed/place"));
}

TEST_F(PhysicalCache, DeletedModulesDoNotChangeTheCompiledGraph) {
  write("compiled/library.txt", "graph_io 1 top\ngraph_io_deleted 3 helper_of_a_trial\n");
  cache().publish(root / "net", root / "place");
  write("compiled/library.txt", "graph_io 1 top\n");
  auto warm = cache();
  EXPECT_TRUE(warm.restore(root / "restored/net", root / "restored/place")) << warm.reason();
  write("compiled/library.txt", "graph_io 1 top\ngraph_io 3 helper_of_a_trial\n");
  EXPECT_FALSE(cache().restore(root / "changed/net", root / "changed/place"));
}

TEST_F(PhysicalCache, RejectsEditedDesignAttributesOptionsAndTimingBytes) {
  cache().publish(root / "net", root / "place");
  EXPECT_FALSE(cache("different physical options").restore(root / "restored/net", root / "restored/place"));
  const auto original_time = fs::last_write_time(root / "technology.lib");
  write("technology.lib", "modified timing model");
  fs::last_write_time(root / "technology.lib", original_time);
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  write("technology.lib", "original timing model");
  write("compiled/graph/body.bin", "changed physical/synthesis policy attribute");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  EXPECT_FALSE(fs::exists(root / "restored/net"));
}

TEST_F(PhysicalCache, RejectsCorruptedPrerouteReportBeforeRestoringGeometry) {
  cache().publish(root / "net", root / "place");
  write("cache/artifacts/place/preroute.json", "{\"accepted_nets\":0}");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  EXPECT_FALSE(fs::exists(root / "restored/net"));
  EXPECT_FALSE(fs::exists(root / "restored/place/out.def"));
}

TEST_F(PhysicalCache, EditedColorsCanReuseCoordinatesWithoutReplayingTheOldNetlist) {
  cache().publish(root / "net", root / "place");
  write("compiled/graph/body.bin", "one edited color; remaining colors unchanged");
  auto next = cache();
  EXPECT_FALSE(next.restore(root / "restored/net", root / "restored/place"));
  fs::path clock_report;
  EXPECT_EQ(next.placement_hint(&clock_report), root / "cache/artifacts/place/out.def");
  EXPECT_EQ(clock_report, root / "cache/artifacts/place/pcrs_clock.json");
  write("cache/artifacts/place/pcrs_clock.json", "damaged clock history");
  EXPECT_EQ(next.placement_hint(&clock_report), root / "cache/artifacts/place/out.def");
  EXPECT_TRUE(clock_report.empty());
  EXPECT_FALSE(fs::exists(root / "restored/net"));
  EXPECT_FALSE(fs::exists(root / "restored/place"));
  EXPECT_TRUE(cache("different physical options").placement_hint().empty());
  write("technology.lib", "modified timing model");
  EXPECT_TRUE(cache().placement_hint().empty());
  write("technology.lib", "original timing model");
  write("cache/artifacts/place/out.def", "damaged DEF");
  EXPECT_TRUE(cache().placement_hint().empty());
  fs::remove(root / "cache/artifacts/place/out.def");
  EXPECT_TRUE(cache().placement_hint().empty());
}

TEST_F(PhysicalCache, RestoringWithoutPrerouteDropsStaleManagedReports) {
  fs::remove(root / "place/preroute.json");
  fs::remove(root / "place/power_grid.json");
  cache().publish(root / "net", root / "place");
  write("restored/place/preroute.json", "stale accepted routes");
  write("restored/place/power_grid.json", "stale grid channels");
  write("restored/place/notes.txt", "unmanaged caller output");
  ASSERT_TRUE(cache().restore(root / "restored/net", root / "restored/place"));
  EXPECT_FALSE(fs::exists(root / "restored/place/preroute.json"));
  EXPECT_FALSE(fs::exists(root / "restored/place/power_grid.json"));
  EXPECT_TRUE(fs::exists(root / "restored/place/notes.txt"));
  EXPECT_TRUE(fs::exists(root / "restored/place/out.def"));
}

TEST_F(PhysicalCache, RejectsPartialCorruptAndUnexpectedArtifactsBeforeRestore) {
  cache().publish(root / "net", root / "place");
  write("cache/artifacts/net/graph/body.bin", "truncated");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  cache().publish(root / "net", root / "place");
  write("cache/artifacts/net/extra.bin", "unrecorded state");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  cache().publish(root / "net", root / "place");
  fs::remove(root / "cache/artifacts/place/out.def");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  write("cache/manifest.json", "{");
  EXPECT_FALSE(cache().restore(root / "restored/net", root / "restored/place"));
  EXPECT_FALSE(fs::exists(root / "restored/net"));
}
}  // namespace
}  // namespace lhd
