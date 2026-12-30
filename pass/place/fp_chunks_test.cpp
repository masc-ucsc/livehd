// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "fp_chunks.hpp"

#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>

#include "chunk_cut.hpp"
#include "chunk_demand.hpp"
#include "chunk_geometry.hpp"
#include "chunk_measure.hpp"
#include "chunk_refine.hpp"
#include "chunk_templates.hpp"
#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
Chunk_plan tiled(std::initializer_list<Chunk_box> boxes) {
  Chunk_plan p;
  for (auto b : boxes) {
    int j = p.chunks.size();
    auto& c = p.chunks.emplace_back();
    c.id = std::to_string(j);
    c.box = b;
    c.objects = {j};
    c.reserved = 100.;
  }
  return p;
}
}  // namespace
TEST(FpChunks, CopyInterfacesRespectSignalIdentityAndOnePhysicalOrientation) {
  auto run = [](std::string orientation) {
    auto p = tiled({
        { 0, 0, 20, 20},
        {40, 0, 60, 20}
    });
    p.chunks[0].partition = "left";
    p.chunks[1].partition = "right";
    std::vector<Interface_net> nets{
        {        "a", 1,   Chunk_point{0, 5}, {{0, "pin:D"}}, {}},
        {        "b", 2,  Chunk_point{70, 5}, {{1, "pin:D"}}, {}},
        {"unmatched", 3, Chunk_point{50, 30}, {{1, "pin:E"}}, {}}
    };
    std::vector<Chunk_object> objects(2);
    refine_templates(p, nets, objects,
                     {
    },
                     {0, 0, 60, 20}, {1, 1}, false, {}, {{"0", "1", orientation}});
    return std::pair{std::move(p), std::move(nets)};
  };
  auto [natural, n] = run("N");
  auto [best, b] = run("auto");
  const auto& c = *best.chunks[1].interface_copy;
  EXPECT_EQ(c.orientation, "FN");
  EXPECT_EQ(c.matched, 1);
  EXPECT_EQ(c.source_ports, 1);
  EXPECT_EQ(c.target_ports, 2);
  EXPECT_EQ(b[1].contacts[0].copy_source_net, 1u);
  EXPECT_EQ(b[2].contacts[0].copy_source_net, SIZE_MAX);
  EXPECT_LT(best.port_hpwl, natural.port_hpwl);
  EXPECT_EQ(b[2].contacts[0].xy, n[2].contacts[0].xy);
  EXPECT_EQ(b[0].contacts[0].xy, n[0].contacts[0].xy);
  EXPECT_EQ(b[1].contacts[0].xy, (Chunk_point{60, 5}));
  EXPECT_EQ(best.chunks[1].box, natural.chunks[1].box);
}

TEST(FpChunks, MoveAndRetileRespectAreaAndLockedAspect) {
  auto original = tiled({
      { 0,  0,  50,  50},
      { 0, 50,  50, 100},
      {50,  0, 100, 100}
  });
  std::vector<Chunk_object> objects(3);
  objects[1].macro = true;
  objects[1].fixed = original.chunks[1].box;
  Chunk_edit move{
      .move = "0", .to = {50, 50}
  };
  auto result = original;
  edit_chunk_boxes(result, {move}, objects, {0, 0, 100, 100}, {1, 1});
  EXPECT_EQ(result.chunks[0].box, (Chunk_box{50, 50, 100, 100}));
  EXPECT_EQ(result.chunks[1].box, original.chunks[1].box);
  EXPECT_EQ(result.chunks[2].box, (Chunk_box{0, 0, 100, 50}));
  EXPECT_TRUE(result.overlaps.empty());
  auto locks_only = original;
  Chunk_edit all{
      .locks = {"0", "1", "2"},
        .lock = true
  };
  EXPECT_THROW(edit_chunk_boxes(locks_only, {all}, objects, {0, 0, 100, 100}, {1, 1}), std::invalid_argument);
  locks_only = original;
  edit_chunk_boxes(locks_only, {Chunk_edit{.all_but = "1"}}, objects, {0, 0, 100, 100}, {1, 1});
  EXPECT_FALSE(locks_only.chunks[1].aspect_locked);
  EXPECT_TRUE(locks_only.chunks[0].aspect_locked && locks_only.chunks[2].aspect_locked);
  Chunk_edit lock{.locks = {"2"}, .lock = true};
  EXPECT_THROW(edit_chunk_boxes(original, {lock, move}, objects, {0, 0, 100, 100}, {1, 1}), std::invalid_argument);
}
TEST(FpChunks, PhysicalAspectSlidesTheEntireSharedEdgeOnGrid) {
  const auto base = tiled({
      { 0,  0,  40, 100},
      {40,  0, 100,  30},
      {40, 30, 100, 100}
  });
  std::vector<Chunk_object> objects(3);
  auto resize = [&](double ratio, bool lock_neighbor) {
    auto plan = base;
    plan.chunks[1].aspect_locked = lock_neighbor;
    edit_chunk_boxes(plan,
                     {
                         {.reshape = "0", .aspect = ratio}
    },
                     objects, {0, 0, 100, 100}, {2, 1});
    return plan;
  };
  auto result = resize(.515, false);
  EXPECT_EQ(result.chunks[0].box, (Chunk_box{0, 0, 52, 100}));
  EXPECT_EQ(result.chunks[1].box, (Chunk_box{52, 0, 100, 30}));
  EXPECT_EQ(result.chunks[2].box, (Chunk_box{52, 30, 100, 100}));
  EXPECT_THROW(resize(.52, true), std::invalid_argument);
  objects[1].macro = true;
  objects[1].width = 42;
  objects[1].worker_halo = {4, 0};
  EXPECT_THROW(resize(.52, false), std::invalid_argument);
}
TEST(FpChunks, OverlapRingUsesOnlyPhysicalAreaAndRejectsExcessDemand) {
  auto base = tiled({
      { 0,  0,  50,  50},
      {50,  0, 100,  50},
      {50, 50, 100, 100},
      { 0, 50,  50, 100}
  });
  std::vector<Chunk_object> objects(4);
  Chunk_edits ring{
      {.move = "0",   .to = {5, 0}, .overlap = .2},
      {.move = "1",  .to = {50, 5}, .overlap = .2},
      {.move = "2", .to = {45, 50}, .overlap = .2},
      {.move = "3",  .to = {0, 45}, .overlap = .2}
  };
  auto plan = base;
  edit_chunk_boxes(plan, ring, objects, {0, 0, 100, 100}, {1, 1});
  ASSERT_EQ(plan.overlaps.size(), 4);
  EXPECT_EQ(plan.overlap_cycles, 1);
  double effective = 0;
  for (const auto& c : plan.chunks) {
    EXPECT_DOUBLE_EQ(c.shared_dbu2, 450);
    effective += 2500 - .5 * c.shared_dbu2;
  }
  EXPECT_DOUBLE_EQ(effective, 9100);
  // A unit-density probe covering the core should count the union, not all four
  // rectangles, both in the plan and after placement.
  Chunk_model model;
  model.objects = objects;
  plan.density.assign(4, 1);
  plan.density_source.resize(4);
  for (const auto& c : plan.chunks) {
    plan.seeds.push_back(c.box);
  }
  Chunk_measure occupancy(model.record(plan, "ring"));
  occupancy.cell({0, 0, 100, 100}, false, "");
  auto measured = occupancy.record("ring");
  for (auto& c : measured["chunks"].GetArray()) {
    EXPECT_DOUBLE_EQ(c["fill"].GetDouble(), 1);
    EXPECT_DOUBLE_EQ(c["cell_area_dbu2"].GetDouble(), 2275);
  }
  base.chunks[0].reserved = 2450;
  EXPECT_THROW(edit_chunk_boxes(base, {ring.front()}, objects, {0, 0, 100, 100}, {1, 1}), std::invalid_argument);
}
TEST(FpChunks, WholeColorsAndMacroMemory) {
  auto run = [](double width) {
    Chunk_model m;
    for (int i = 0; i < 10; ++i) {
      m.cell("large", "", "", false, 2, 1);
    }
    m.cell("small", "", "", false, 2, 1);
    m.cell("ram", "", "", true, width, 8);
    std::vector<int> net{0, 0, 1, 2};
    m.net(net, true);
    return m.plan({0, 0, 1000, 1000}, 1, 1, 30000, .7, nullptr, "top");
  };
  auto a = run(32), b = run(350);
  ASSERT_EQ(a.chunks.size(), 2);
  const auto& big = a.chunks[a.home[0]];
  EXPECT_EQ(big.objects.size(), 1);
  EXPECT_GT(big.bytes, 30000);
  EXPECT_EQ(big.allowance, big.bytes);
  EXPECT_EQ(a.home[1], a.home[2]);
  EXPECT_EQ(a.chunks[a.home[2]].allowance, 30000);
  EXPECT_EQ(a.chunks[a.home[2]].bytes, b.chunks[b.home[2]].bytes);
  EXPECT_GE(b.seeds[2][2] - b.seeds[2][0], 350);
  EXPECT_GT(b.chunks[b.home[2]].reserved, a.chunks[a.home[2]].reserved);
}
TEST(FpChunks, DenseHomeKeepsMacroSeedsDisjointWhenLogicWhitespaceIsDisconnected) {
  Chunk_model model;
  model.add_summary({.id = "logic", .cells = 3000, .area = 3000, .width = 1, .height = 1});
  auto a = model.cell("ram_a", "", "", true, 60, 60);
  auto b = model.cell("ram_b", "", "", true, 40, 80);
  // Both SRAMs fit side by side. The remaining 3200 sites are L-shaped:
  // splitting off 3000 as a single rectangle makes the SRAM tiling impossible.
  const auto p = model.plan({0, 0, 100, 100}, 1, 1, 0, 1, nullptr, "top");
  ASSERT_EQ(p.chunks.size(), 1);
  const auto& l = p.seeds[a];
  const auto& r = p.seeds[b];
  EXPECT_TRUE(l[2] <= r[0] || r[2] <= l[0] || l[3] <= r[1] || r[3] <= l[1]);
  for (auto i : {a, b}) {
    const auto& box = p.seeds[i];
    const auto& o = model.objects[i];
    EXPECT_GE(box[0], 0);
    EXPECT_GE(box[1], 0);
    EXPECT_LE(box[2], 100);
    EXPECT_LE(box[3], 100);
    EXPECT_GE(box[2] - box[0], o.width);
    EXPECT_GE(box[3] - box[1], o.height);
  }
}
TEST(FpChunks, DenseMacroHomeKeepsRelativeLogicReservations) {
  Chunk_model model;
  // With both macros side by side, only one 35 by 35 logic envelope
  // fits the free rectangle above the shorter macro.
  for (auto id : {"a", "b"}) {
    model.add_summary({.id = id, .cells = 2000, .area = 1500, .width = 35, .height = 35});
  }
  const int left = model.cell("ram_a", "", "", true, 60, 60);
  const int right = model.cell("ram_b", "", "", true, 40, 80);
  const auto solve = [&] { return model.plan({0, 0, 100, 100}, 1, 1, 0, .6, nullptr, "top"); };
  const auto base = solve();
  model.learned_density["a"] = .6 / 1.04;
  model.learned_density["b"] = .6 / .96;
  const auto trial = solve();
  const auto area = [](const Chunk_box& box) { return (box[2] - box[0]) * (box[3] - box[1]); };
  EXPECT_EQ(base.seeds[left], trial.seeds[left]);
  EXPECT_EQ(base.seeds[right], trial.seeds[right]);
  EXPECT_EQ(base.seeds[0], base.chunks.front().box);
  EXPECT_EQ(base.seeds[1], base.chunks.front().box);
  EXPECT_EQ(area(trial.seeds[0]), 5200);
  EXPECT_EQ(area(trial.seeds[1]), 4800);
  std::swap(model.learned_density["a"], model.learned_density["b"]);
  const auto reverse = solve();
  EXPECT_EQ(area(reverse.seeds[0]), 4800);
  EXPECT_EQ(area(reverse.seeds[1]), 5200);
}

TEST(FpChunks, MultiTerminalNetCountsFullSpanOnce) {
  Chunk_model model;
  std::vector<int> pins{model.cell("c", "", "", false, 1, 1)};
  model.net(pins, true, std::array{50., 50.}, "external", Chunk_box{0, 10, 100, 90});
  auto plan = model.plan({0, 0, 100, 100}, 1, 1, 0, .6, nullptr, "top");
  EXPECT_EQ(plan.crossing_nets, 1);
  EXPECT_EQ(plan.center_hpwl, 180);
  EXPECT_EQ(plan.port_hpwl, 180);
}
TEST(FpChunks, TrialDensityChangesSpaceAndKeepsTheCut) {
  Chunk_model model;
  model.target_homes = 2;
  for (int i = 0; i < 8; ++i) {
    model.cell("logic." + std::to_string(i), "", "", false, 10, 2);
  }
  const auto solve = [&](const metadata::Bundle* input) { return model.plan({0, 0, 240, 120}, 1, 1, 0, .6, input, "top"); };
  const auto base = solve(nullptr);
  ASSERT_EQ(base.chunks.size(), 2u);
  model.learned_density["retired"] = .15;
  EXPECT_EQ(solve(nullptr).input_key, base.input_key);
  for (size_t i = 0; i < model.objects.size(); ++i) {
    model.learned_density[model.objects[i].id] = base.home[i] == 0 ? .3 : .9;
  }
  const auto trial = solve(nullptr);
  EXPECT_EQ(trial.home, base.home);
  EXPECT_NE(trial.input_key, base.input_key);
  EXPECT_NE(trial.chunks.front().box, base.chunks.front().box);
  EXPECT_GT(trial.chunks[0].reserved, base.chunks[0].reserved);
  EXPECT_LT(trial.chunks[1].reserved, base.chunks[1].reserved);
  for (size_t i = 0; i < model.objects.size(); ++i) {
    EXPECT_EQ(trial.density_source[i], "learned");
    EXPECT_DOUBLE_EQ(trial.density[i], trial.home[i] == 0 ? .3 : .9);
    EXPECT_DOUBLE_EQ(trial.chunks[trial.home[i]].density, trial.density[i]);
  }
  metadata::Bundle authored;
  authored.replace(model.record(base, "top"));
  EXPECT_EQ(solve(&authored).input_key, base.input_key);

  metadata::Bundle saved;
  saved.replace(model.record(trial, "top"));
  EXPECT_EQ(solve(&saved).input_key, trial.input_key);
  model.replay_learned_ports = true;
  const auto replay = solve(&saved);
  EXPECT_EQ(replay.input_key, trial.input_key);
  EXPECT_EQ(replay.seeds, trial.seeds);
  EXPECT_TRUE(replay.learned_ports_restored);
  model.learned_density["logic.2"] = .51;
  auto changed = solve(&saved);
  EXPECT_NE(changed.input_key, trial.input_key);
  EXPECT_FALSE(changed.learned_ports_restored);
}

TEST(FpChunks, TrialDensityDefersToAuthoredTargetsAndMacroFootprints) {
  Chunk_model model;
  for (std::string core : {"a", "b"}) {
    for (std::string color : {"x", "y"}) {
      model.cell(core + "." + color, core, "cpu", false, 10, 2);
    }
  }
  std::vector<int> net{0, 1, 2};
  model.net(net, true);
  metadata::Bundle input(R"([{"class":"livehd.placement.chunk_guidance","design":"top","id":"targets","targets":[
    {"kind":"partition","selector":"3:cpu0","density":0.55},{"kind":"chunk","selector":"1:a0","density":0.63},
    {"kind":"template_color","selector":"3:cpux","density":0.4},{"kind":"color","selector":"a.x","density":0.2}]}])");
  const auto solve = [&] { return model.plan({10, 20, 510, 320}, 1, 2, 30000, .6, &input, "top"); };
  const auto base = solve();
  model.learned_density = {
      {"a.x", .8},
      {"a.y", .8},
      {"b.x", .8},
      {"b.y", .8}
  };
  const auto trial = solve();
  EXPECT_EQ(trial.input_key, base.input_key);
  EXPECT_EQ(trial.density, (std::vector<double>{.2, .63, .4, .55}));
  EXPECT_EQ(trial.density_source, (std::vector<std::string>{"color", "chunk", "template_color", "partition"}));
  const int ram = model.cell("ram", "", "", true, 8, 8);
  model.learned_density["ram"] = .1;
  const auto one = model.plan({0, 0, 160, 120}, 1, 1, 0, .6, nullptr, "top");
  EXPECT_DOUBLE_EQ(one.density[ram], 1.);
  EXPECT_EQ(one.density_source[ram], "footprint");
}

TEST(FpChunks, DensityTrialRetainsOnlyCompleteUnchangedContacts) {
  Chunk_model model;
  model.target_homes = 2;
  std::vector<int> pins;
  for (int i = 0; i < 8; ++i) {
    pins.push_back(model.cell("group." + std::to_string(i), "", "", false, 2, 2));
  }
  model.net(pins, true, {}, "cut0");
  model.net(pins, true, {}, "cut1");
  const auto solve = [&] { return model.plan({0, 0, 140, 100}, 1, 1, 100000000, .6, nullptr, "top"); };
  const auto base = solve();
  ASSERT_EQ(base.chunks.size(), 2u);
  auto learned = base;
  for (unsigned i : {0u, 1u}) {
    auto& c = learned.chunks[i];
    ASSERT_EQ(c.ports.size(), 2u);
    for (auto& port : c.ports) {
      port.xy = {c.box[2 * i], c.box[2 * i + 1]};
    }
  }
  auto prior = model.record(learned, "top");
  const auto compare = [&] {
    model.prior_chunk_plan = std::make_shared<const std::string>(metadata::canonical(prior));
    return solve();
  };
  // A balanced transfer changes color seeds but leaves the seam untouched.
  for (const auto& c : learned.chunks) {
    ASSERT_GE(c.objects.size(), 2u);
    model.learned_density[model.objects[c.objects[0]].id] = .6 / 1.05;
    model.learned_density[model.objects[c.objects[1]].id] = .6 / .95;
  }
  auto same = compare();
  EXPECT_NE(same.input_key, base.input_key);
  EXPECT_EQ(same.retained_nets, 2u);
  for (unsigned i : {0u, 1u}) {
    EXPECT_EQ(same.chunks[i].box, base.chunks[i].box);
    EXPECT_EQ(same.chunks[i].reserved, base.chunks[i].reserved);
  }
  auto check_one = [&] {
    const auto trial = compare();
    EXPECT_EQ(trial.retained_nets, 1u);
    for (unsigned i : {0u, 1u}) {
      EXPECT_EQ(trial.chunks[i].ports[0].xy, learned.chunks[i].ports[0].xy);
      EXPECT_EQ(trial.chunks[i].ports[1].xy, base.chunks[i].ports[1].xy);
    }
  };
  auto& last = prior["chunks"][1]["ports"][1];
  last["endpoint_key"].SetUint64(last["endpoint_key"].GetUint64() + 1);
  check_one();
  last["endpoint_key"].SetUint64(learned.chunks[1].ports[1].endpoint_key);
  last["xy_dbu"][0].SetDouble(-1);
  check_one();
  prior["chunks"][0]["members"][0]["id"].SetString("stale");
  EXPECT_EQ(compare().retained_nets, 0u);
  prior = model.record(learned, "top");
  prior["chunks"][0]["box_dbu"][2].SetDouble(-1);
  EXPECT_EQ(compare().retained_nets, 0u);
}

TEST(FpChunks, DensityTrialRejectsRewiredEndpointAndMovedIO) {
  const auto make = [](int endpoint, double y) {
    Chunk_model m;
    for (const char* name : {"a", "b"}) {
      m.cell(name, "", "", false, 2, 1);
    }
    std::vector<int> pins{endpoint};
    m.net(pins, true, std::array{0., y}, "io");
    return m;
  };
  const auto solve = [](const Chunk_model& model) { return model.plan({0, 0, 100, 100}, 1, 1, 0, .6, nullptr, "top"); };
  auto base = make(0, 30);
  auto plan = solve(base);
  plan.chunks.front().ports.front().xy = {0, 99};
  auto prior = std::make_shared<const std::string>(metadata::canonical(base.record(plan, "top")));
  const auto trial = [&](int endpoint, double y) {
    auto m = make(endpoint, y);
    m.prior_chunk_plan = prior;
    return solve(m);
  };
  EXPECT_EQ(trial(0, 30).retained_nets, 1u);
  EXPECT_EQ(trial(1, 30).retained_nets, 0u);
  EXPECT_EQ(trial(0, 40).retained_nets, 0u);
}

TEST(FpChunks, LearnedContactsReplayOnlyAsACompleteMatchingInterface) {
  Chunk_model model;
  model.target_homes = 2;
  std::vector<int> pins;
  for (int i = 0; i < 8; ++i) {
    pins.push_back(model.cell("group." + std::to_string(i), "", "", false, 2, 2));
  }
  model.net(pins, true, {}, "cut");
  auto solve = [&](const metadata::Bundle* input) { return model.plan({0, 0, 140, 100}, 1, 1, 100000000, .6, input, "top"); };
  const auto original = solve(nullptr);
  ASSERT_EQ(original.chunks.size(), 2u);
  auto learned = original;
  for (unsigned i : {0u, 1u}) {
    auto& c = learned.chunks[i];
    ASSERT_EQ(c.ports.size(), 1u);
    c.ports.front().xy = {c.box[2 * i], c.box[2 * i + 1]};
    ASSERT_NE(c.ports.front().xy, original.chunks[i].ports.front().xy);
  }
  auto record = model.record(learned, "top");
  auto replay = [&] {
    metadata::Bundle input;
    input.replace(record);
    return solve(&input);
  };
  auto check_original = [&] {
    const auto p = replay();
    EXPECT_FALSE(p.learned_ports_restored);
    EXPECT_EQ(p.port_hpwl, original.port_hpwl);
    for (unsigned i : {0u, 1u}) {
      EXPECT_EQ(p.chunks[i].ports.front().xy, original.chunks[i].ports.front().xy);
    }
  };
  check_original();  // Ordinary metadata still recomputes the natural contacts.
  model.replay_learned_ports = true;
  const auto restored = replay();
  EXPECT_TRUE(restored.learned_ports_restored);
  const auto a = learned.chunks[0].ports.front().xy, b = learned.chunks[1].ports.front().xy;
  EXPECT_EQ(restored.port_hpwl, std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]));
  for (unsigned i : {0u, 1u}) {
    EXPECT_EQ(restored.chunks[i].ports.front().xy, learned.chunks[i].ports.front().xy);
    EXPECT_EQ(restored.chunks[i].incident_hpwl, restored.port_hpwl);
  }
  // Reject even a defect in the last home without partially applying the first.
  auto& last = record["chunks"][1]["ports"][0];
  last["net"].SetString("changed");
  check_original();
  last["net"].SetString("cut");
  last["net_index"].SetUint64(9);
  check_original();
  last["net_index"].SetUint64(0);
  last["xy_dbu"][0].SetDouble(-1);
  check_original();
}
TEST(FpChunks, CrossRegionRetainsExteriorEdgesAndAllowsUnusedSites) {
  Chunk_plan original;
  Fp_chunk center, northeast;
  center.id = "glue";
  center.box = {4, 0, 6, 10};
  center.ports.push_back({
      "crossing", {6, 5},
       0
  });
  northeast.id = "ne";
  northeast.box = {6, 5, 10, 10};
  original.chunks = {center, northeast};
  const std::map<std::string, std::vector<Chunk_box>> masks{
      {"glue", {{4, 0, 6, 4}, {0, 4, 10, 6}, {4, 6, 6, 10}}},
      {  "ne",                             {{7, 7, 10, 10}}}
  };
  auto frame = original;
  apply_chunk_regions(frame, masks, {}, {0, 0, 10, 10}, {1, 1});
  const auto& c = frame.chunks.front();
  EXPECT_EQ(c.perimeter.size(), 12);
  EXPECT_EQ(c.exclusions.size(), 4);
  EXPECT_EQ(c.worker_box(), (Chunk_box{0, 0, 10, 10}));
  auto edge = c.project_port({6, 5});
  EXPECT_EQ(c.ports.front().xy, edge);
  EXPECT_NE(edge, (std::array<double, 2>{6, 5}));
  auto bad = [&](std::vector<Chunk_box> tiles) {
    auto trial = original;
    auto edit = masks;
    edit["ne"] = std::move(tiles);
    apply_chunk_regions(trial, edit, {}, {0, 0, 10, 10}, {1, 1});
  };
  EXPECT_THROW(bad({
                   {6, 5, 10, 10}
  }),
               std::invalid_argument);
  EXPECT_THROW(bad({
                   {7, 7,  8,  8},
                   {8, 8, 10, 10}
  }),
               std::invalid_argument);
  EXPECT_THROW(bad({
                   {7.5, 7, 10, 10}
  }),
               std::invalid_argument);
}

TEST(FpChunks, KeepRepeatedParentOccurrencesTogetherBeforeMapping) {
  Chunk_model model;
  model.pack_scopes = true;
  model.repeated_scopes = true;
  for (std::string core : {"a", "b", "c", "d"}) {
    for (std::string unit : {"alu", "pipe"}) {
      auto scope = core + "." + unit;
      model.cell(scope + ".color", scope, unit, false, 2, 2);
    }
    model.cell(core + ".memory", core, "cpu", true, 8, 4);
  }
  model.cell("glue", "", "", false, 2, 2);
  auto run = [&] { return model.plan({0, 0, 500, 500}, 1, 1, 0, .6, nullptr, "top"); };
  auto plan = run();
  ASSERT_EQ(plan.chunks.size(), 5);
  std::set<int> homes;
  for (int i = 0; i < 12; i += 3) {
    EXPECT_EQ(plan.home[i], plan.home[i + 1]);
    EXPECT_EQ(plan.home[i], plan.home[i + 2]);
    EXPECT_TRUE(homes.insert(plan.home[i]).second);
  }
  EXPECT_TRUE(homes.insert(plan.home.back()).second);
  model.target_homes = 1;
  EXPECT_EQ(run().chunks.size(), 1);
  model.target_homes = 0;
  model.repeated_scopes = false;
  auto control = run();
  EXPECT_EQ(control.chunks.size(), 1);
  auto advice = model.record(control, "top");
  ASSERT_TRUE(advice.HasMember("repeated_scope_candidate"));
  const auto& candidate = advice["repeated_scope_candidate"];
  EXPECT_EQ(candidate["siblings"].Size(), 4);
  EXPECT_EQ(candidate["shared_color_uses_per_copy"].GetUint64(), 2);
  EXPECT_EQ(candidate["glue_cells"].GetUint64(), 1);
}

TEST(FpChunks, RepeatedCoresAndScopedGuidanceReplay) {
  Chunk_model m;
  for (std::string core : {"a", "b"}) {
    for (std::string color : {"x", "y"}) {
      m.cell(core + "." + color, core, "cpu", false, 10, 2);
    }
  }
  std::vector<int> net{0, 1, 2};
  m.net(net, true);
  auto run = [&](const metadata::Bundle* hints) { return m.plan({10, 20, 510, 320}, 1, 2, 30000, .6, hints, "top"); };
  EXPECT_EQ(m.plan({10, 20, 510, 320}, 1, 2, 100000, .6, nullptr, "top").chunks.size(), 1);
  auto base = run(nullptr);
  ASSERT_EQ(base.chunks.size(), 2);
  EXPECT_EQ(base.home[0], base.home[1]);
  EXPECT_NE(base.home[0], base.home[2]);
  EXPECT_EQ(base.chunks[0].partition, base.chunks[1].partition);
  EXPECT_NE(base.chunks[0].box, base.chunks[1].box);
  metadata::Bundle bundle(R"([{"class":"livehd.placement.chunk_guidance","design":"top","id":"explore","targets":[
    {"kind":"partition","selector":"3:cpu0","density":0.55},{"kind":"template_color","selector":"3:cpux","density":0.4},
    {"kind":"color","selector":"a.x","density":0.2}]},{"class":"other.pass","id":"keep"}])");
  auto guided = run(&bundle);
  EXPECT_DOUBLE_EQ(guided.density[0], .2);
  EXPECT_DOUBLE_EQ(guided.density[2], .4);
  EXPECT_DOUBLE_EQ(guided.chunks[0].density, .55);
  EXPECT_DOUBLE_EQ(guided.chunks[1].density, .55);
  EXPECT_GT(guided.chunks[0].reserved, guided.chunks[1].reserved);
  auto r = m.record(guided, "top");
  bundle.replace(r);
  metadata::Bundle saved(bundle.json());
  EXPECT_EQ(metadata::canonical(r), metadata::canonical(m.record(run(&saved), "top")));
  EXPECT_EQ(saved.select("other.pass", "top").size(), 1);
  auto single = m.plan({10, 20, 510, 320}, 1, 2, 0, .6, nullptr, "top");
  EXPECT_EQ(single.chunks.size(), 1);
}
TEST(FpChunks, ExportReleasesOwnedMemoryAndKeepsFixedObstacle) {
  Chunk_model m;
  int ram = m.cell("ram", "", "", true, 8, 8, Chunk_box{10, 10, 18, 18});
  int block = m.cell("fixed", "", "", true, 8, 8, Chunk_box{30, 10, 38, 18});
  m.objects[ram].worker_memory = true;
  auto plan = m.plan({0, 0, 80, 80}, 1, 1, 0, .8, nullptr, "top");
  DreamPlace::native::Design d;
  d.layout = {0, 0, 80, 80, 1, 1};
  d.num_movable = 0;
  d.node_x = {30, 10};
  d.node_y = {10, 10};
  d.node_size_x = d.node_size_y = {8, 8};
  d.node_halo_x = d.node_halo_y = {0, 1};
  d.flat_net2pin_start = {0};
  const std::vector<int> owners{block, ram};
  const std::vector<std::string> names{"fixed", "ram"};
  unsigned packets = 0;
  refine_chunk_seeds(d, m, plan, owners, names, 1, 1, [&](size_t, Chunk_job& job) {
    ++packets;
    EXPECT_EQ(job.names, (std::vector<std::string>{"ram"}));
    EXPECT_EQ(job.physical.num_movable, 1);
    EXPECT_EQ(job.physical.node_x, (std::vector<double>{10, 30}));
    EXPECT_EQ(job.physical.node_halo_x.front(), 1);
  });
  EXPECT_EQ(packets, 1);
}
TEST(FpChunks, ReusesCoreSeedAndMeasuresCrossingCellArea) {
  Chunk_model m;
  for (std::string core : {"a", "b"}) {
    for (int i = 0; i < 2; ++i) {
      m.cell(core + ".x", core, "cpu", false, 2, 1);
    }
  }
  auto plan = m.plan({0, 0, 80, 20}, 1, 1, 30000, .5, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 2);
  DreamPlace::native::Design d;
  d.layout = {0, 0, 80, 20, 1, 1};
  d.num_movable = 4;
  d.node_size_x = {2, 2, 2, 2};
  d.node_size_y = {1, 1, 1, 1};
  const auto& a = plan.chunks[plan.home[0]].box;
  const auto& b = plan.chunks[plan.home[1]].box;
  d.node_x = {a[0] + 1, a[0] + 4, b[0] + 1, b[0] + 4};
  d.node_y = {1, 1, 1, 1};
  d.pin2node = {0, 1, 2, 3};
  d.flat_net2pin = {0, 1, 2, 3};
  d.flat_net2pin_start = {0, 2, 4};
  d.pin_offset_x = d.pin_offset_y = {0, 0, 0, 0};
  d.build_maps();
  std::vector<int> owners{0, 0, 1, 1};
  std::vector<std::string> names{"inv", "buf", "inv", "buf"};
  auto stats = refine_chunk_seeds(d, m, plan, owners, names, 2, 1);
  EXPECT_EQ(stats.solved, 1);
  EXPECT_EQ(stats.reused, 1);
  EXPECT_EQ(stats.deferred, 0);
  EXPECT_NEAR(d.node_x[0] - a[0], d.node_x[2] - b[0], 1e-9);
  EXPECT_NEAR(d.node_y[1] - a[1], d.node_y[3] - b[1], 1e-9);

  metadata::Bundle policy(R"([{"class":"livehd.placement.chunk_guidance","id":"test","implementations":[
      {"partition":"3:cpu0","mode":"separate"}]}])");
  auto separate = m.plan({0, 0, 80, 20}, 1, 1, 30000, .5, &policy, "top");
  auto per_copy = refine_chunk_seeds(d, m, separate, owners, names, 2, 1);
  EXPECT_EQ(per_copy.solved, 2);
  EXPECT_EQ(per_copy.reused, 0);
  Chunk_measure measure(m.record(plan, "top"));
  measure.cell({39, 0, 41, 1}, false, "a.x");
  measure.cell({0, 3, 10, 5}, true, "");
  auto result = measure.record("top");
  for (const auto& c : result["chunks"].GetArray()) {
    EXPECT_DOUBLE_EQ(c["cell_area_dbu2"].GetDouble(), 1);
  }
  EXPECT_DOUBLE_EQ(result["colors"][0]["outside_home_dbu2"].GetDouble(), 1);
}

namespace {
// Two chunks of different modules (so nothing is shared inside one run), two cells and one net each.
struct Seed_fixture {
  Chunk_model m;
  Chunk_plan plan;
  DreamPlace::native::Design d;
  std::vector<int> owners{0, 0, 1, 1};
  std::vector<std::string> names{"inv", "buf", "inv", "buf"};
  Seed_fixture() {
    for (std::string core : {"a", "b"}) {
      for (int i = 0; i < 2; ++i) {
        m.cell(core + ".x", core, "cpu_" + core, false, 2, 1);
      }
    }
    plan = m.plan({0, 0, 80, 20}, 1, 1, 30000, .5, nullptr, "top");
    d.layout = {0, 0, 80, 20, 1, 1};
    d.num_movable = 4;
    d.node_size_x = {2, 2, 2, 2};
    d.node_size_y = {1, 1, 1, 1};
    d.pin2node = {0, 1, 2, 3};
    d.flat_net2pin = {0, 1, 2, 3};
    d.flat_net2pin_start = {0, 2, 4};
    d.pin_offset_x = d.pin_offset_y = {0, 0, 0, 0};
    start();
  }
  // Every cell where the plan's start would put it: the chunk's lower-left plus a small offset.
  void start() {
    const auto& a = plan.chunks[plan.home[0]].box;
    const auto& b = plan.chunks[plan.home[1]].box;
    d.node_x = {a[0] + 1, a[0] + 4, b[0] + 1, b[0] + 4};
    d.node_y = {1, 1, 1, 1};
    d.build_maps();
  }
};
}  // namespace

TEST(FpChunks, SeedStorePersistsLocalPlacementsAndReplacesAMovedChunk) {
  const auto dir = std::filesystem::temp_directory_path() / ("chunk_seeds_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  Seed_fixture f;
  std::vector<double> first_x, first_y;
  {  // the first run places both chunks and writes the store
    Chunk_seed_store store(dir.string(), Chunk_seed_store::Mode::translate);
    auto stats = refine_chunk_seeds(f.d, f.m, f.plan, f.owners, f.names, 4, 1, {}, std::nullopt, &store);
    EXPECT_EQ(stats.solved, 2);
    EXPECT_EQ(stats.reused, 0);
    EXPECT_EQ(stats.persisted, 0);
    EXPECT_EQ(store.size(), 2u);
    EXPECT_FALSE(store.dirty());  // saved at the end of the run
    first_x = f.d.node_x;
    first_y = f.d.node_y;
  }
  EXPECT_TRUE(std::filesystem::exists(dir / "chunk_seeds.bin"));
  {  // a new process finds them: nothing is placed, the cells come back where they were
    Seed_fixture g;
    Chunk_seed_store store(dir.string(), Chunk_seed_store::Mode::translate);
    ASSERT_EQ(store.size(), 2u);
    auto stats = refine_chunk_seeds(g.d, g.m, g.plan, g.owners, g.names, 4, 1, {}, std::nullopt, &store);
    EXPECT_EQ(stats.solved, 0);
    EXPECT_EQ(stats.refined, 0);
    EXPECT_EQ(stats.reused, 2);
    EXPECT_EQ(stats.persisted, 2);
    for (size_t i = 0; i < first_x.size(); ++i) {
      EXPECT_NEAR(g.d.node_x[i], first_x[i], 1e-9) << "cell " << i;
      EXPECT_NEAR(g.d.node_y[i], first_y[i], 1e-9) << "cell " << i;
    }
  }
  {  // a chunk that was only moved (same shape, same contents) is replaced, relative to its own box
    Seed_fixture g;
    const auto before = g.plan.chunks[g.plan.home[0]].box;
    for (auto& c : g.plan.chunks) {
      if (c.id == g.plan.chunks[g.plan.home[0]].id) {
        c.box[0] += 5;  // the box slides right inside the 80 x 20 core; width and height are unchanged
        c.box[2] += 5;
      }
    }
    g.start();
    Chunk_seed_store store(dir.string(), Chunk_seed_store::Mode::translate);
    auto stats = refine_chunk_seeds(g.d, g.m, g.plan, g.owners, g.names, 4, 1, {}, std::nullopt, &store);
    EXPECT_EQ(stats.solved, 0);
    EXPECT_EQ(stats.reused, 2);
    const auto& moved = g.plan.chunks[g.plan.home[0]].box;
    for (int i : {0, 1}) {
      EXPECT_NEAR(g.d.node_x[i] - moved[0], first_x[i] - before[0], 1e-9) << "cell " << i;
      EXPECT_NEAR(g.d.node_y[i] - moved[1], first_y[i] - before[1], 1e-9) << "cell " << i;
    }
  }
  {  // different contents are a different chunk: nothing is reused
    Seed_fixture g;
    g.names = {"inv", "and", "inv", "buf"};
    Chunk_seed_store store(dir.string(), Chunk_seed_store::Mode::translate);
    auto stats = refine_chunk_seeds(g.d, g.m, g.plan, g.owners, g.names, 4, 1, {}, std::nullopt, &store);
    EXPECT_EQ(stats.reused, 1);  // chunk b did not change
    EXPECT_EQ(stats.solved, 1);  // chunk a is new
  }
  {  // off keeps the old behavior: no file is read
    Seed_fixture g;
    Chunk_seed_store off(dir.string(), Chunk_seed_store::Mode::off);
    EXPECT_FALSE(off.enabled());
    auto stats = refine_chunk_seeds(g.d, g.m, g.plan, g.owners, g.names, 4, 1, {}, std::nullopt, &off);
    EXPECT_EQ(stats.solved, 2);
    EXPECT_EQ(stats.persisted, 0);
  }
  std::filesystem::remove_all(dir);
}

TEST(FpChunks, SeedStoreIgnoresDamagedFilesAndRefusesUnknownModes) {
  const auto dir = std::filesystem::temp_directory_path() / ("chunk_seeds_bad_" + std::to_string(::getpid()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  EXPECT_EQ(Chunk_seed_store::parse_mode("off"), Chunk_seed_store::Mode::off);
  EXPECT_EQ(Chunk_seed_store::parse_mode(""), Chunk_seed_store::Mode::off);
  EXPECT_EQ(Chunk_seed_store::parse_mode("exact"), Chunk_seed_store::Mode::exact);
  EXPECT_EQ(Chunk_seed_store::parse_mode("translate"), Chunk_seed_store::Mode::translate);
  EXPECT_THROW(Chunk_seed_store::parse_mode("always"), std::invalid_argument);
  Chunk_seed_store good(dir.string(), Chunk_seed_store::Mode::exact);
  good.put("p", "auto:1", 7, {1, 2, 10, 20, {{0.25, 0.5}}});
  ASSERT_TRUE(good.save());
  {
    Chunk_seed_store again(dir.string(), Chunk_seed_store::Mode::exact);
    ASSERT_EQ(again.size(), 1u);
    const auto* e = again.find("p", "auto:1", 7);
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(e->shape, 1u);
    EXPECT_EQ(e->ports, 2u);
    EXPECT_DOUBLE_EQ(e->xy[0][1], 0.5);
    EXPECT_EQ(again.find("p", "auto:1", 8), nullptr);
    EXPECT_EQ(again.find("q", "auto:1", 7), nullptr);
  }
  const auto file = dir / "chunk_seeds.bin";
  std::string bytes;
  {
    std::ifstream in(file, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(in), {});
  }
  for (const auto& broken : {bytes.substr(0, bytes.size() - 3), std::string("not a seed file"), std::string{}, "LHCSEED1" + std::string(4, '\xff')}) {
    std::ofstream(file, std::ios::binary | std::ios::trunc) << broken;
    Chunk_seed_store again(dir.string(), Chunk_seed_store::Mode::exact);
    EXPECT_EQ(again.size(), 0u) << "a damaged file must be ignored whole";
  }
  std::filesystem::remove_all(dir);
}

TEST(FpChunks, SmallPeripheralWrappersShareAHomeWithoutLosingTheirColor) {
  Chunk_model model;
  for (int i = 0; i < 1500; ++i) {
    model.cell("logic", "", "", false, 2, 1);
  }
  for (const char* scope : {"u0", "u1"}) {
    for (int i = 0; i < 4; ++i) {
      model.cell(std::string(scope) + ".buffer", scope, "buf", false, 1, 1);
    }
  }
  const auto plan = model.plan({0, 0, 800, 200}, 1, 1, 100000000, .5, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 1);
  EXPECT_EQ(plan.chunks.front().objects.size(), 3);
  EXPECT_EQ(plan.home, (std::vector<int>{0, 0, 0}));
}

TEST(FpChunks, ConnectedPackingKeepsPairedColorsWithinTheWorkerBudget) {
  Chunk_model model;
  model.pack_scopes = true;
  for (int i = 0; i < 6; ++i) {
    model.add_summary({.id = "c" + std::to_string(i), .cells = 1, .area = 1, .width = 1, .height = 1});
  }
  for (int i = 0; i < 3; ++i) {
    std::vector<int> pins{i, i + 3};
    model.net(pins, true);
  }
  Chunk_predictor predictor;
  predictor.rate = {1, 1, 0, 0};
  const auto plan = [&] { return model.plan({0, 0, 60, 60}, 1, 1, 2, .5, nullptr, "top", predictor); };
  auto packed = plan();
  ASSERT_EQ(packed.chunks.size(), 3);
  EXPECT_EQ(packed.crossing_nets, 0);
  for (const auto& home : packed.chunks) {
    EXPECT_EQ(home.bytes, 2);
  }
  model.connectivity = false;
  EXPECT_EQ(plan().crossing_nets, 3);
}

TEST(FpChunks, WorkerHomeIncludesMovableMacroClearance) {
  Chunk_model model;
  model.pack_scopes = true;
  int ram = model.cell("ram", "", "", true, 20, 5);
  model.cell("logic", "", "", false, 1, 1);
  model.objects[ram].worker_halo = {15, 10};
  Chunk_predictor predictor;
  predictor.rate = {1, 1, 0, 0};
  auto plan = model.plan({0, 0, 100, 40}, 1, 1, 1, .5, nullptr, "top", predictor);
  ASSERT_EQ(plan.chunks.size(), 2);
  const auto& box = plan.chunks[plan.home[ram]].box;
  EXPECT_GE(box[2] - box[0], 50);
  EXPECT_GE(box[3] - box[1], 25);
  EXPECT_THROW(model.plan({0, 0, 100, 24}, 1, 1, 1, .5, nullptr, "top", predictor), std::runtime_error);
}

TEST(FpChunks, LogicHasUsableAreaBetweenFixedMacrosAndReplaysItsIslands) {
  Chunk_model m;
  for (int i = 0; i < 200; ++i) {
    m.cell("logic", "", "", false, 2, 2);
  }
  m.cell("logic", "", "", false, 1, 1, Chunk_box{0, 0, 1, 1});
  m.cell("logic", "", "", false, 1, 1, Chunk_box{99, 99, 100, 100});
  for (int i = 0; i < 4; ++i) {
    const double x = i & 1 ? 70 : 0, y = i & 2 ? 70 : 0;
    m.cell("ram" + std::to_string(i), "", "", true, 30, 30, Chunk_box{x, y, x + 30, y + 30});
  }
  const auto run = [&](const metadata::Bundle* source) { return m.plan({0, 0, 100, 100}, 1, 1, 100000, .5, source, "top"); };
  const auto plan = run(nullptr);
  ASSERT_TRUE(plan.core_cut);
  const auto& box = plan.chunks[plan.home[0]].box;
  EXPECT_GE((box[2] - box[0]) * (box[3] - box[1]), m.objects.front().area);
  for (size_t i = 1; i < m.objects.size(); ++i) {
    const auto& fixed = *m.objects[i].fixed;
    const auto& home = plan.chunks[plan.home[i]].box;
    EXPECT_LE(home[0], fixed[0]);
    EXPECT_LE(home[1], fixed[1]);
    EXPECT_GE(home[2], fixed[2]);
    EXPECT_GE(home[3], fixed[3]);
  }
  metadata::Bundle saved;
  auto record = m.record(plan, "top");
  saved.replace(record);
  EXPECT_EQ(metadata::canonical(record), metadata::canonical(m.record(run(&saved), "top")));
}

TEST(FpChunks, MovableMacrosThatShareNoRectangleGetIslandsAndReplayThem) {
  // Two of the three fit the memory of a home. A rectangle for the tall one and a wide one leaves no room for the other.
  Chunk_model m;
  m.cell("tall", "", "", true, 40, 90);
  m.cell("wide0", "", "", true, 90, 40);
  m.cell("wide1", "", "", true, 90, 40);
  Chunk_predictor predictor;
  predictor.context = "test/flow";
  predictor.rate = {1, 10, 0, 0};
  const auto run = [&](const metadata::Bundle* source) { return m.plan({0, 0, 150, 100}, 1, 1, 25, .6, source, "top", predictor); };
  const auto plan = run(nullptr);
  ASSERT_TRUE(plan.macro_islands);
  metadata::Bundle saved;
  auto record = m.record(plan, "top");
  saved.replace(record);
  EXPECT_EQ(metadata::canonical(record), metadata::canonical(m.record(run(&saved), "top")));
}

namespace {
// Four clusters of colors, each wired to a fixed memory of its own. The memories form a pinwheel around the middle, so every
// straight cut near the middle crosses one of them.
struct Pinwheel {
  Chunk_model model;
  std::vector<int> ram;
  std::array<std::vector<int>, 4> cluster;
  Pinwheel() {
    for (const Chunk_box& b : {
             Chunk_box{ 0, 10,  60,  40},
             {60,  0,  90,  60},
             {40, 60, 100,  90},
             {10, 40,  40, 100}
    }) {
      ram.push_back(model.cell("ram" + std::to_string(ram.size()), "", "", true, b[2] - b[0], b[3] - b[1], b));
    }
    for (int k = 0; k < 5; ++k) {
      for (int c = 0; c < 4; ++c) {
        // The names order the colors across the clusters: only the wires tell where they belong.
        const auto id = "color" + std::to_string(k) + "." + std::to_string(c);
        for (int cell = 0; cell < 20; ++cell) {
          model.cell(id, "", "", false, 2, 2);
        }
        cluster[c].push_back(model.objects.size() - 1);
        std::vector<int> pins{cluster[c].back(), k ? cluster[c][k - 1] : ram[c]};
        model.net(pins, true);
      }
    }
  }
  Chunk_plan plan(uint64_t budget = 100000000, const metadata::Bundle* input = nullptr, const Chunk_predictor& predictor = {}) const {
    return model.plan({0, 0, 100, 100}, 1, 1, budget, .6, input, "top", predictor);
  }
};
double shared_area(const Chunk_box& a, const Chunk_box& b) {
  return std::max(0., std::min(a[2], b[2]) - std::max(a[0], b[0])) * std::max(0., std::min(a[3], b[3]) - std::max(a[1], b[1]));
}
}  // namespace

TEST(FpChunks, FreeAreaOfABoxLeavesOutTheMacrosInIt) {
  Free_area free;
  free.obstacles = {
      {20,  0,  60, 50},
      {90, 40, 120, 80}
  };  // the second one reaches out of the box
  const Chunk_box box{0, 0, 100, 50};
  EXPECT_DOUBLE_EQ(free.inside(box), 100 * 50 - 40 * 50 - 10 * 10);
  EXPECT_DOUBLE_EQ(free.reach(box, 0, 500), 10);
  EXPECT_DOUBLE_EQ(free.reach(box, 0, 1500), 70);  // 20 columns, the macro, 10 more
  EXPECT_DOUBLE_EQ(free.reach(box, 0, 900, true), 20);
  EXPECT_DOUBLE_EQ(free.reach(box, 0, 1e9), 100);
  const auto center = Free_area{{{20, 0, 60, 50}}}.center(box);
  EXPECT_DOUBLE_EQ(center[0], (20 * 10 + 40 * 80) / 60.);
  EXPECT_DOUBLE_EQ(center[1], 25);
  const auto full = Free_area{{{0, 0, 100, 50}}}.center(box);
  EXPECT_DOUBLE_EQ(full[0], 50);
}

TEST(FpChunks, ColorsOfACutChangeSidesForShorterWires) {
  // The nets hold c right of the middle, between a and the pins at the far right. On the side of a its wires are shorter.
  std::vector<Cut_net> nets;
  const auto wire = [&](int count, std::vector<int> objects, std::optional<double> pin = {}) {
    nets.insert(nets.end(), count, {std::move(objects), pin ? std::optional{Free_area::Box{*pin, 25, *pin, 25}} : std::nullopt});
  };
  wire(12, {0}, 20);
  wire(12, {1}, 90);
  wire(3, {0, 2});
  wire(2, {2}, 100);
  const std::vector<Cut_object> objects{
      {46, 46},
      {44, 44},
      {10, 10}
  };
  const auto homes = cut_core({0, 0, 100, 50}, {}, 2, 0, objects, nets);
  ASSERT_EQ(homes.size(), 2);
  EXPECT_EQ(homes[0].objects, (std::vector{0, 2}));
  EXPECT_EQ(homes[1].objects, std::vector{1});
  EXPECT_NEAR(homes[0].box[2], 56, 1e-6);  // both homes are equally full
}

TEST(FpChunks, MemoryOfAHomeBoundsACut) {
  // The two large objects are wired to each other, and so are the two small ones. All have the same area.
  const std::vector<Cut_object> objects{
      {25, 25, 40},
      {25, 25, 40},
      {25, 25, 10},
      {25, 25, 10}
  };
  const std::vector<Cut_net> nets{{{0, 1}}, {{2, 3}}};
  for (uint64_t capacity : {0, 50}) {
    const auto homes = cut_core({0, 0, 100, 50}, {}, 2, capacity, objects, nets);
    ASSERT_EQ(homes.size(), 2);
    uint64_t bytes = 0;
    for (int i : homes[0].objects) {
      bytes += objects[i].bytes;
    }
    EXPECT_EQ(bytes == 50, capacity == 50);
  }
}

TEST(FpChunks, ShapeSearchKeepsTheDensityTarget) {
  // The net of b to the left edge gets shorter when the wall moves left. Then a needs more than its density target.
  for (double height : {95., 70.}) {
    Chunk_model model;
    model.target_homes = 2;
    const int a = model.cell("a", "", "", false, 40, height), b = model.cell("b", "", "", false, 40, height);
    std::vector<int> pins{a, b};
    model.net(pins, true);
    for (int k = 0; k < 3; ++k) {
      pins = {b};
      model.net(pins, true, std::array<double, 2>{0, 50});
    }
    const auto plan = model.plan({0, 0, 100, 100}, 1, 1, 100000000, .8, nullptr, "top");
    ASSERT_EQ(plan.chunks.size(), 2);
    double narrow = 100;
    for (const auto& c : plan.chunks) {
      narrow = std::min(narrow, c.box[2] - c.box[0]);
      EXPECT_LE(40 * height, .8 * (c.box[2] - c.box[0]) * (c.box[3] - c.box[1]) * 1.02);
    }
    EXPECT_EQ(narrow < 49, height < 95);
  }
}

TEST(FpChunks, HomesAreCutAroundFixedMacrosAndColorsFollowTheirWires) {
  Pinwheel f;
  f.model.target_homes = 4;
  const auto plan = f.plan();
  ASSERT_EQ(plan.chunks.size(), 4);
  EXPECT_EQ(plan.crossing_nets, 0);
  size_t crossed = 0;
  double covered = 0;
  for (size_t h = 0; h < 4; ++h) {
    const auto& box = plan.chunks[h].box;
    double room = shared_area(box, box), logic = 0;
    covered += room;
    for (size_t other = 0; other < h; ++other) {
      EXPECT_EQ(shared_area(box, plan.chunks[other].box), 0);
    }
    for (int r : f.ram) {
      room -= shared_area(box, *f.model.objects[r].fixed);
    }
    for (int i : plan.chunks[h].objects) {
      EXPECT_EQ(plan.home[i], int(h));
      logic += f.model.objects[i].macro ? 0. : f.model.objects[i].area;
    }
    EXPECT_GE(room * .6, logic);  // the memories take no room from the cells
  }
  EXPECT_EQ(covered, 100 * 100);
  for (int c = 0; c < 4; ++c) {
    const auto& fixed = *f.model.objects[f.ram[c]].fixed;
    const auto& box = plan.chunks[plan.home[f.ram[c]]].box;
    const double x = (fixed[0] + fixed[2]) / 2, y = (fixed[1] + fixed[3]) / 2;
    EXPECT_TRUE(box[0] <= x && x <= box[2] && box[1] <= y && y <= box[3]);
    EXPECT_EQ(plan.seeds[f.ram[c]], fixed);
    crossed += shared_area(box, fixed) < shared_area(fixed, fixed);
    for (int i : f.cluster[c]) {
      EXPECT_EQ(plan.home[i], plan.home[f.ram[c]]);
    }
  }
  EXPECT_GT(crossed, 0);

  // The homes of a saved plan are its members, not a new partition.
  metadata::Bundle saved;
  saved.replace(f.model.record(plan, "top"));
  const auto replay = f.plan(100000000, &saved);
  EXPECT_EQ(replay.input_key, plan.input_key);
  EXPECT_EQ(replay.home, plan.home);
  EXPECT_EQ(replay.seeds, plan.seeds);
  f.model.target_homes = 2;
  EXPECT_EQ(f.plan(100000000, &saved).chunks.size(), 2);
}

TEST(FpChunks, MemoryTargetDecidesTheHomesAroundFixedMacros) {
  Pinwheel f;
  Chunk_predictor predictor;
  predictor.context = "test/flow";
  predictor.rate = {1, 10, 0, 0};
  EXPECT_EQ(f.plan(440, nullptr, predictor).chunks.size(), 1);  // 400 cells and 4 memories
  for (uint64_t budget : {300, 150}) {
    const auto plan = f.plan(budget, nullptr, predictor);
    EXPECT_GE(plan.chunks.size(), 440 / budget + 1);
    EXPECT_LE(plan.chunks.size(), 2 * (440 / budget + 1));
    for (const auto& home : plan.chunks) {
      EXPECT_LE(home.bytes, budget);
    }
    // A later run measured less memory. That decides about new plans, a saved plan keeps its homes.
    metadata::Bundle saved;
    saved.replace(f.model.record(plan, "top"));
    auto less = predictor;
    less.rate = {.4, 4, 0, 0};
    EXPECT_LT(f.plan(budget, nullptr, less).chunks.size(), plan.chunks.size());
    EXPECT_EQ(f.plan(budget, &saved, less).home, plan.home);
  }
}

TEST(FpChunks, MemoryPredictionRoundsUpAndSaturates) {
  Chunk_predictor predictor;
  predictor.rate = {1.25, 0, 0, 0};
  EXPECT_EQ(predictor.variable({1, 0, 0, 0}), 2);
  EXPECT_EQ(predictor.variable({0, 0, 0, 0}), 0);

  predictor.rate[0] = std::nextafter(0x1p64, 0.);
  EXPECT_EQ(predictor.variable({1, 0, 0, 0}), UINT64_MAX - 2047);
  predictor.rate[0] = 0x1p64;
  EXPECT_EQ(predictor.variable({1, 0, 0, 0}), UINT64_MAX);
  EXPECT_EQ(predictor.variable({2, 0, 0, 0}), UINT64_MAX);
  predictor.rate[0] = std::numeric_limits<double>::infinity();
  EXPECT_EQ(predictor.variable({1, 0, 0, 0}), UINT64_MAX);
}

TEST(FpChunks, UpperEnvelopeBoundsSamplesAndRefusesUnsupportedMix) {
  std::vector<Memory_sample> train{
      {"1",   {1000, 2, 5000, 32}, 30000000,  80000000},
      {"2", {200, 90, 1000, 9000}, 24000000, 135000000},
      {"3",  {2000, 1, 10000, 18}, 32000000, 245000000}
  };
  auto fit = Chunk_predictor::fit("tech/flow", train);
  for (const auto& s : train) {
    EXPECT_GE(fit.peak(s.counts), s.peak * 1.25);
  }
  // Pin-rich macros consume more budget even with the logic population held constant.
  EXPECT_GT(fit.peak({200, 90, 1000, 9000}), fit.peak({200, 1, 1000, 18}));
  EXPECT_TRUE(fit.covers(train[0].counts));
  EXPECT_FALSE(fit.covers({2000, 90, 10000, 9000}));
  Chunk_model m;
  m.add_summary({.id = "logic",
                 .instance = "",
                 .module = "",
                 .local = "",
                 .macro = false,
                 .cells = 2000,
                 .pins = 6000,
                 .nets = 4000,
                 .area = 4000,
                 .width = 2,
                 .height = 1});
  auto p = m.plan({0, 0, 200, 100}, 1, 1, 10000000, .5, nullptr, "top", fit);
  EXPECT_EQ(p.chunks.size(), 1);
  EXPECT_TRUE(m.record(p, "top")["memory_prediction"]["baseline_exhausts_budget"].GetBool());
}
TEST(FpChunks, MemoryHistorySeparatesContextsAndMergesWithCollateral) {
  const auto dir = std::filesystem::path(::testing::TempDir()) / "fp_chunk_history";
  std::filesystem::create_directories(dir);
  const auto history = (dir / "profile.json").string(), bundle = (dir / "bundle.json").string();
  metadata::Bundle keep(R"([{"class":"other.pass","id":"keep","n":9007199254740993}])");
  keep.write(history);
  keep.write(bundle);
  const Memory_counts small{100, 1, 100, 8}, large{3000, 0, 5000, 0};
  save_chunk_sample("techA", small, 10000, 50000, history, bundle);
  save_chunk_sample("techB", large, 12000, 200000, history, bundle);
  auto exported = metadata::Bundle::read(bundle);
  for (auto* name : {"techA", "techB"}) {
    auto fit = load_chunk_predictor(name, history, &exported);
    EXPECT_EQ(fit.samples, 1U);  // Same observation may arrive via both routes.
    EXPECT_EQ(fit.covers(large), std::string_view{name} == "techB");
  }
  EXPECT_EQ(load_chunk_predictor("unseen", history, nullptr).samples, 0U);
  EXPECT_EQ(metadata::Bundle::read(history).select("other.pass", "").size(), 1U);
  EXPECT_EQ(exported.select("other.pass", "").size(), 1U);
}
TEST(FpChunks, DirectionalDemandDeduplicatesSharedWiresAndReservesObstructedTracks) {
  Chunk_demand grid({0, 0, 40, 40}, 10, {1, 2});
  grid.reserve({0, 0, 10, 10}, {1., 0.});
  grid.internal({0, 0, 30, 0});
  grid.route({
      { 0, 0},
      {30, 0},
      {30, 0}
  });
  rapidjson::Document doc;
  const auto report = grid.record(doc, 32);
  const auto& tile = report["tiles"][0];
  EXPECT_DOUBLE_EQ(tile[0].GetDouble(), 1.);
  EXPECT_DOUBLE_EQ(tile[1].GetDouble(), 0.);
  EXPECT_GT(tile[2].GetDouble(), 0.);
  EXPECT_DOUBLE_EQ(tile[4].GetDouble(), 0.);
  EXPECT_DOUBLE_EQ(tile[5].GetDouble(), 20.);
  EXPECT_GT(tile[6].GetDouble(), 1.);
}
TEST(FpChunks, BoundaryTileHasOnlyItsPhysicalTracks) {
  Chunk_demand grid({0, 0, 12, 13}, 10, {1, 2});
  grid.reserve({10, 10, 20, 20}, {.5, 1.});
  rapidjson::Document doc;
  const auto record = grid.record(doc, 128);
  const auto& last = record["tiles"][3];
  EXPECT_DOUBLE_EQ(last[4].GetDouble(), 1.5);
  EXPECT_DOUBLE_EQ(last[5].GetDouble(), 0.);
}
TEST(FpChunks, DistinctScreenedFramesKeepBudgetAndMembership) {
  Chunk_model model;
  model.target_homes = 3;
  for (int i = 0; i < 12; ++i) {
    model.cell("group." + std::to_string(i), "", "", false, 2, 2);
  }
  auto plan = model.plan({0, 0, 150, 100}, 1, 1, 100000000, .6, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 3u);
  ASSERT_GT(plan.shape_candidates.size(), 1u);
  model.shape_rank = 1;
  auto other = model.plan({0, 0, 150, 100}, 1, 1, 100000000, .6, nullptr, "top");
  EXPECT_EQ(other.home, plan.home);
  for (size_t h = 0; h < other.chunks.size(); ++h) {
    EXPECT_EQ(other.chunks[h].box, plan.shape_candidates[1].second[h]);
    EXPECT_LE(other.chunks[h].bytes, 100000000u);
  }
}
TEST(FpChunks, AreaWeightedTargetDistributesLargeMacros) {
  Chunk_model model;
  model.target_homes = 4;
  for (int i = 0; i < 24; ++i) {
    model.cell("logic" + std::to_string(i), "", "", false, 1, 1);
  }
  for (int i = 0; i < 4; ++i) {
    model.cell("sram" + std::to_string(i), "", "", true, 20, 20);
  }
  model.area_weight = 1;
  auto plan = model.plan({0, 0, 100, 100}, 1, 1, 100000000, .6, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 4u);
  for (const auto& chunk : plan.chunks) {
    EXPECT_EQ(std::count_if(chunk.objects.begin(), chunk.objects.end(), [&](int i) { return model.objects[i].macro; }), 1);
    EXPECT_LE(chunk.bytes, 100000000u);
  }
}
TEST(FpChunks, SteppedEdgePartitionsSitesAndProjectsCoincidentTaps) {
  auto p = tiled({
      { 0, 0, 20, 40},
      {20, 0, 40, 40}
  });
  std::vector<Chunk_object> objects(2);
  for (auto& c : p.chunks) {
    c.ports.push_back({
        "net", {20, 10},
         7
    });
  }
  Chunk_edit e;
  e.step = "0";
  e.peer = "1";
  e.depth = 3;
  apply_chunk_step(p, e, objects, {1, 2});
  EXPECT_EQ(p.chunks[0].ports.front().xy, p.chunks[1].ports.front().xy);
  EXPECT_EQ(p.chunks[0].ports.front().xy, (Chunk_point{23, 10}));
  std::array<int, 2> area{};
  for (int x = 0; x < 40; ++x) {
    for (int y = 0; y < 40; ++y) {
      int owners = 0;
      for (size_t i = 0; i < p.chunks.size(); ++i) {
        const auto& c = p.chunks[i];
        auto contains = [&](const auto& b) { return x >= b[0] && x < b[2] && y >= b[1] && y < b[3]; };
        int count = std::count_if(c.region.begin(), c.region.end(), contains);
        EXPECT_EQ(int(contains(c.worker_box())), count + std::count_if(c.exclusions.begin(), c.exclusions.end(), contains));
        area[i] += count;
        owners += count;
      }
      ASSERT_EQ(owners, 1);
    }
  }
  EXPECT_EQ(area[0], area[1]);
  auto protected_home = tiled({
      { 0, 0, 20, 40},
      {20, 0, 40, 40}
  });
  objects[1].macro = true;
  objects[1].width = 4;
  objects[1].height = 3;
  objects[1].worker_halo = {2, 0};
  protected_home.seeds = {
      { 0, 0,  5,  5},
      {24, 9, 28, 12}
  };
  EXPECT_THROW(apply_chunk_step(protected_home, e, objects, {1, 2}), std::invalid_argument);
  auto wide_slot = tiled({
      { 0, 0, 20, 40},
      {20, 0, 40, 40}
  });
  wide_slot.seeds = {
      { 0, 0, 20, 40},
      {20, 0, 40, 40}
  };
  EXPECT_NO_THROW(apply_chunk_step(wide_slot, e, objects, {1, 2}));
}
TEST(FpChunks, RepeatedStepReplacesTheSameSeamAndZeroRestoresTheControl) {
  Chunk_model model;
  model.target_homes = 2;
  for (int i = 0; i < 8; ++i) {
    model.cell("group." + std::to_string(i), "", "", false, 2, 2);
  }
  auto solve = [&](const metadata::Bundle* intent) { return model.plan({0, 0, 140, 100}, 1, 1, 100000000, .6, intent, "top"); };
  const auto base = solve(nullptr);
  ASSERT_EQ(base.chunks.size(), 2u);
  const auto& a = base.chunks[0].id;
  const auto& b = base.chunks[1].id;
  auto op = [&](int depth) { return std::format(R"({{"step":"{}","peer":"{}","depth_dbu":{},"band_dbu":4,"offset_dbu":7}})", a, b, depth); };
  auto with = [&](const std::string& edits) {
    metadata::Bundle intent(std::format(R"([{{"class":"livehd.placement.chunk_guidance","id":"gui","geometry":[{}]}}])", edits));
    return solve(&intent);
  };
  auto latest = with(op(5));
  EXPECT_EQ(with(op(-3) + "," + op(5)).chunks[0].perimeter, latest.chunks[0].perimeter);
  EXPECT_FALSE(latest.chunks[0].region.empty());
  auto cleared = with(op(5) + "," + op(0));
  EXPECT_TRUE(cleared.chunks[0].region.empty());
  EXPECT_EQ(cleared.home, base.home);
  EXPECT_EQ(cleared.chunks[1].box, base.chunks[1].box);
}
TEST(FpChunks, UnderfilledMaskSurvivesPlanReplay) {
  Chunk_model model;
  model.cell("color", "", "", false, 1, 1);
  auto solve = [&](const metadata::Bundle* hints) { return model.plan({0, 0, 100, 100}, 1, 1, 0, .5, hints, "top"); };
  auto control = solve(nullptr);
  const auto& id = control.chunks.front().id;
  metadata::Bundle input(std::format(R"([{{"class":"livehd.placement.chunk_guidance","id":"gui","geometry":[{{"regions":{{"{}":[[2,2,98,98]]}}}}]}}])", id));
  auto shaped = solve(&input);
  ASSERT_EQ(shaped.chunks.front().region.size(), 1u);
  auto record = model.record(shaped, "top");
  ASSERT_TRUE(record["chunks"][0].HasMember("exclusions_dbu"));
  EXPECT_EQ(record["chunks"][0]["exclusions_dbu"].Size(), 4u);
  input.replace(record);
  auto replayed = solve(&input);
  EXPECT_EQ(replayed.chunks.front().exclusions, shaped.chunks.front().exclusions);
  EXPECT_EQ(replayed.chunks.front().ports.size(), shaped.chunks.front().ports.size());
}

TEST(FpChunks, OutdatedSelectorsAreDiagnosed) {
  Chunk_model m;
  m.cell("color", "", "", false, 1, 1);
  metadata::Bundle b(R"([{"class":"livehd.placement.chunk_guidance","id":"edit","targets":[{"kind":"color","selector":"gone","density":0.5}]}])");
  EXPECT_THROW(m.plan({0, 0, 100, 100}, 1, 1, 10000, .5, &b, "top"), std::invalid_argument);
}
}  // namespace livehd::placement
