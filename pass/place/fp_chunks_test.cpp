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
#include "chunk_slots.hpp"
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
  // 3200 sites remain. A density of .6 would reserve 5000 of them.
  EXPECT_THROW(model.plan({0, 0, 100, 100}, 1, 1, 0, .6, nullptr, "top"), Chunk_plan_infeasible);
  constexpr double density = 3000. / 3200.;
  const auto solve = [&] { return model.plan({0, 0, 100, 100}, 1, 1, 0, density, nullptr, "top"); };
  const auto base = solve();
  model.learned_density["a"] = density / 1.04;
  model.learned_density["b"] = density / .96;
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
  model.target_homes = 5;
  const auto requested = run();
  EXPECT_EQ(requested.home, plan.home);
  EXPECT_EQ(requested.seeds, plan.seeds);
  EXPECT_EQ(requested.input_key, plan.input_key);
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

TEST(FpChunks, LearningKeepsFittingSiblingsAndSplitsOnlyOversizedOnes) {
  Chunk_model model;
  model.auto_scopes = true;
  for (std::string core : {"a", "b", "c", "d"}) {
    for (std::string part : {"a", "b", "c"}) {
      auto scope = core + "." + part;
      model.cell(scope + ".logic", scope, part, false, 1, 1);
    }
    model.cell(core + ".ram", core, "cpu", true, 4, 2);
  }
  const int glue = model.cell("glue", "", "", false, 1, 1);
  // The first sibling has more interface activity. Crossings to glue
  // should not outrank its direct internal connection when it splits.
  std::vector<int> internal{3, 2}, external{1, glue};
  model.net(internal, true);
  model.net(external, true);
  model.net(external, true);
  Chunk_predictor predictor;
  predictor.baseline = 10;
  predictor.rate = {10, 10, 1, 1};
  auto run = [&](uint64_t budget) { return model.plan({0, 0, 300, 300}, 1, 1, budget, .6, nullptr, "top", predictor); };
  const auto control = run(200);
  ASSERT_EQ(control.chunks.size(), 1);
  ASSERT_EQ(control.repeated_family.members.size(), 4);
  const auto natural = run(60);
  ASSERT_EQ(natural.chunks.size(), 5);
  model.repeated_scopes = true;
  EXPECT_EQ(run(200).home, natural.home);
  model.repeated_scopes = false;
  const auto smaller = run(50);
  ASSERT_EQ(smaller.chunks.size(), 6);
  for (const auto& c : smaller.chunks) {
    EXPECT_LE(c.bytes, 50);
  }
  EXPECT_EQ(smaller.home[3], smaller.home[2]);
  EXPECT_NE(smaller.home[3], smaller.home[1]);
  for (int i = 4; i < 16; i += 4) {
    for (int k = 1; k < 4; ++k) {
      EXPECT_EQ(smaller.home[i], smaller.home[i + k]);
    }
    EXPECT_NE(smaller.home[i], smaller.home[glue]);
  }
  // Asking for the count a smaller worker already needs keeps that cut,
  // even when it subdivides a sibling. A count cannot raise the memory limit.
  model.target_homes = 5;
  EXPECT_EQ(run(200).home, natural.home);
  EXPECT_EQ(run(60).home, natural.home);
  // The connected fragment of the oversized copy fits beside the glue.
  const auto merged = run(50);
  ASSERT_EQ(merged.chunks.size(), 5);
  EXPECT_EQ(merged.home[1], merged.home[glue]);
  EXPECT_EQ(merged.home[2], merged.home[3]);
  for (const auto& c : merged.chunks) {
    EXPECT_LE(c.bytes, 50);
  }
  model.target_homes = 6;
  EXPECT_EQ(run(50).home, smaller.home);
  model.target_homes = 1;
  EXPECT_EQ(run(60).home, natural.home);
  EXPECT_EQ(run(200).home, control.home);
}

TEST(FpChunks, RequestedCountPreservesGroupsAndStopsAtLogicColors) {
  Chunk_model model;
  model.auto_scopes = true;
  for (std::string copy : {"a", "b", "c", "d"}) {
    for (std::string part : {"alu", "pipe"}) {
      const auto scope = copy + "." + part;
      const int logic = model.cell(scope + ".logic", scope, part, false, 4, 2);
      const int ram = model.cell(scope + ".memory", scope, part, true, 4, 2);
      std::vector<int> pins{logic, ram};
      model.net(pins, true);
    }
  }
  const int glue = model.cell("glue", "", "", false, 1, 1);
  model.cell("__ties", "", "", false, 1, 1);
  for (auto pins : {
           std::vector<int>{0, glue},
           std::vector<int>{4,    8}
  }) {
    model.net(pins, true);
  }
  auto run = [&](int count) {
    model.target_homes = count;
    return model.plan({0, 0, 500, 500}, 1, 1, 0, .6, nullptr, "top");
  };
  const auto joined = run(4);
  ASSERT_EQ(joined.chunks.size(), 4);
  EXPECT_EQ(joined.home[0], joined.home[glue]);
  for (int i = 0; i < glue; i += 4) {
    EXPECT_EQ(joined.home[i], joined.home[i + 3]);
  }
  const auto divided = run(6);
  ASSERT_EQ(divided.chunks.size(), 6);
  for (const auto& home : divided.chunks) {
    EXPECT_TRUE(std::ranges::all_of(home.objects, [&](int i) { return i / 4 == home.objects.front() / 4; }));
  }
  const auto max = run(1024);
  ASSERT_EQ(max.chunks.size(), 9);
  for (const auto& home : max.chunks) {
    EXPECT_EQ(std::ranges::count_if(home.objects, [&](int i) { return !model.objects[i].macro && model.objects[i].id != "__ties"; }), 1);
  }
  EXPECT_EQ(max.home, run(9).home);
}

TEST(FpChunks, MemoryColorsAreIndivisibleAndCountOnce) {
  Chunk_model model;
  model.auto_scopes = true;
  // A macro sharing a logic color can precede its logic in the input.
  const int a = model.cell("x.a", "x", "tile", true, 2, 4);
  const int b = model.cell("y.b", "y", "tile", true, 2, 4);
  const int c = model.cell("x.c", "x", "tile", true, 2, 4);
  const int d = model.cell("y.d", "y", "tile", true, 2, 4);
  const int x = model.cell("x.logic", "x", "tile", false, 1, 1);
  const int y = model.cell("y.logic", "y", "tile", false, 1, 1);
  model.objects[a].color_id = model.objects[c].color_id = "x.logic";
  model.objects[b].color_id = model.objects[d].color_id = "y.memory";
  model.cell("__ties", "", "", false, 1, 1);
  std::vector<int> pins{a, b, c, d, y};
  model.net(pins, true);
  Chunk_predictor predictor;
  predictor.rate = {10, 5, 0, 0};
  for (bool connected : {false, true}) {
    model.connectivity = connected;
    for (int count : {2, 1024}) {
      model.target_homes = count;
      auto plan = model.plan({0, 0, 100, 100}, 1, 1, 0, .7, nullptr, "top", predictor);
      ASSERT_EQ(plan.chunks.size(), count == 2 ? 2 : 3);
      EXPECT_EQ(plan.home[a], plan.home[x]);
      EXPECT_EQ(plan.home[c], plan.home[x]);
      EXPECT_EQ(plan.home[b], plan.home[d]);
      if (count > 2) {
        EXPECT_NE(plan.home[b], plan.home[y]);
      }
      auto record = model.record(plan, "top");
      size_t macros = 0;
      for (const auto& chunk : record["chunks"].GetArray()) {
        for (const auto& member : chunk["members"].GetArray()) {
          if (member["macro"].GetBool()) {
            ++macros;
            EXPECT_TRUE(member.HasMember("color_id"));
          }
        }
      }
      EXPECT_EQ(macros, 4);
    }
    model.target_homes = 0;
    auto plan = model.plan({0, 0, 100, 100}, 1, 1, 20, .7, nullptr, "top", predictor);
    EXPECT_EQ(plan.home[a], plan.home[x]);
    EXPECT_EQ(plan.home[c], plan.home[x]);
    EXPECT_EQ(plan.home[b], plan.home[d]);
  }
}

TEST(FpChunks, LocalMemorySlicesStayTogetherUntilTheCutNeedsTheirColors) {
  Chunk_model model;
  model.auto_scopes = true;
  const int left = model.cell("left", "", "", false, 4, 4);
  const int right = model.cell("right", "", "", false, 4, 4);
  for (int j = 0; j < 2; ++j) {
    std::vector<int> bank;
    for (int k = 0; k < 3; ++k) {
      const auto id = "bank" + std::to_string(j) + ".slice" + std::to_string(k) + ".memory";
      const int ram = model.cell(id, "", "", true, 4, 4);
      model.objects[ram].color_id = id + ".color";
      bank.push_back(ram);
      std::vector<int> pins{ram, k == 0 ? left : right};
      for (int bit = 0; bit < 5; ++bit) {
        model.net(pins, true);
      }
    }
    bank.push_back(j == 0 ? left : right);
    model.net(bank, true);
    model.net(bank, true);
  }
  model.target_homes = 2;
  auto plan = model.plan({0, 0, 100, 100}, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 2);
  EXPECT_NE(plan.home[2], plan.home[5]);
  for (int k : {2, 5}) {
    EXPECT_EQ(plan.home[k], plan.home[k + 1]);
    EXPECT_EQ(plan.home[k], plan.home[k + 2]);
  }
  model.target_homes = 1024;
  EXPECT_EQ(model.plan({0, 0, 100, 100}, 1, 1, 0, .7, nullptr, "top").chunks.size(), 8);
}

TEST(FpChunks, ConnectedMacrosUseTheSameCutForAWorkerLimitOrACount) {
  Chunk_model model;
  model.auto_scopes = true;
  for (int i = 0; i < 4; ++i) {
    int logic = model.cell("logic" + std::to_string(i), "", "", false, 1, 1);
    int ram = model.cell("ram" + std::to_string(i), "", "", true, 6, 6);
    std::vector<int> pins{logic, ram};
    model.net(pins, true);
    pins = {logic};
    model.net(pins, true, std::array{i < 2 ? 0. : 100., i % 2 ? 0. : 100.});
  }
  Chunk_predictor predictor;
  predictor.rate = {10, 1, 0, 0};
  auto run = [&](int count, uint64_t bytes) {
    model.target_homes = count;
    return model.plan({0, 0, 100, 100}, 1, 1, bytes, .6, nullptr, "top", predictor);
  };
  const auto bounded = run(0, 12);
  ASSERT_EQ(bounded.chunks.size(), 4);
  for (const auto& home : bounded.chunks) {
    EXPECT_LE(home.bytes, 12);
  }
  EXPECT_EQ(run(4, 0).home, bounded.home);
  EXPECT_EQ(run(1024, 0).home, bounded.home);
  EXPECT_EQ(run(2, 12).home, bounded.home);
  for (int i = 0; i < 8; i += 2) {
    EXPECT_EQ(bounded.home[i], bounded.home[i + 1]);
  }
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
  for (const auto& chunk : r["chunks"].GetArray()) {
    double area = 0, reserved = 0;
    for (const auto& color : chunk["members"].GetArray()) {
      if (!color["macro"].GetBool()) {
        area += color["area_dbu2"].GetDouble();
        reserved += color["reserved_dbu2"].GetDouble();
      }
    }
    ASSERT_GT(reserved, 0);
    EXPECT_DOUBLE_EQ(chunk["logic_density"].GetDouble(), area / reserved);
  }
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

TEST(FpChunks, PaddedBankSlotsFitInDenseHomes) {
  Chunk_model model;
  model.auto_scopes = true;
  model.target_homes = 4;
  for (int bank = 0; bank < 4; ++bank) {
    auto scope = "bank" + std::to_string(bank);
    for (int i = 0; i < 6; ++i) {
      const auto id = scope + ".slice" + std::to_string(i);
      int ram = model.cell(id, "", "", true, 8, 18);
      model.objects[ram].color_id = scope;
      model.objects[ram].worker_halo = {1, 1};
    }
    model.cell(scope, "", "", false, 3, 2);
  }
  const auto plan = model.plan({0, 0, 82, 64}, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 4);
  for (const auto& c : plan.chunks) {
    std::vector<Chunk_box> taken;
    for (int i : c.objects) {
      if (!model.objects[i].macro) {
        continue;
      }
      const auto& b = plan.seeds[i];
      EXPECT_GE(b[2] - b[0], 10);
      EXPECT_GE(b[3] - b[1], 20);
      for (const auto& other : taken) {
        EXPECT_TRUE(b[2] <= other[0] || b[0] >= other[2] || b[3] <= other[1] || b[1] >= other[3]);
      }
      taken.push_back(b);
    }
    EXPECT_EQ(taken.size(), 6);
  }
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

TEST(FpChunks, RoutePeakIncludesChannelsAndKeepsWorkerCalibrationSeparate) {
  const Memory_counts counts{12000, 10, 42000, 500};
  auto placement = Chunk_predictor::fit("home-v1:unit", {});
  const auto worker = placement.peak(counts);
  placement.account_for_route(counts, 1000000, .5);
  EXPECT_EQ(placement.peak(counts), worker);
  EXPECT_EQ(placement.route_workspace(100, 300, 1000000), 0u);
  auto route = Chunk_predictor::fit("route-flow-v1:unit", {});
  route.account_for_route(counts, 1000000, .5);
  EXPECT_GT(route.peak(counts), worker);
  const auto tight = route.peak(counts);
  EXPECT_NEAR(double(route.route_workspace(12010, 42500, 1000000)), double(tight), 1.);
  route.account_for_route(counts, 2000000, .5);
  EXPECT_GT(route.peak(counts), tight);
  auto measured = Chunk_predictor::fit("route-flow-v1:unit", {
                                                                 {"flow", counts, 10000000, 2000000000}
  });
  const auto known = measured.peak(counts);
  measured.account_for_route(counts, 1000000, .5);
  EXPECT_EQ(measured.peak(counts), known);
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
TEST(FpChunks, UnevenColorsKeepAllExploredHomesWithinFourToOne) {
  for (Chunk_box core : {
           Chunk_box{10, 15, 130, 115},
           Chunk_box{10, 15, 110, 135}
  }) {
    Chunk_model model;
    model.target_homes = 2;
    const auto large = model.cell("large", "", "", false, 60, 60);
    const auto small = model.cell("small", "", "", false, 1, 1);
    const auto plan = model.plan(core, 2, 5, 0, .7, nullptr, "top");
    ASSERT_EQ(plan.chunks.size(), 2u);
    EXPECT_NE(plan.home[large], plan.home[small]);
    const auto check = [&](const Chunk_box& box) {
      const double w = box[2] - box[0], h = box[3] - box[1];
      EXPECT_LE(std::max(w, h), 4 * std::min(w, h));
      EXPECT_EQ(std::fmod(w, 2), 0);
      EXPECT_EQ(std::fmod(h, 5), 0);
    };
    for (const auto& c : plan.chunks) {
      check(c.box);
    }
    ASSERT_FALSE(plan.shape_candidates.empty());
    for (const auto& [cost, boxes] : plan.shape_candidates) {
      for (const auto& box : boxes) {
        check(box);
      }
    }
  }
}

TEST(FpChunks, AdaptiveBoundsUseFlopEquivalentsAndPaddedSlots) {
  Chunk_model model;
  model.target_homes = 2;
  model.cell("small", "", "", false, 1, 1);
  model.cell("large", "", "", false, 60, 60);
  model.flop_span_dbu = 1.5;
  const auto shorter = model.plan({0, 0, 128, 64}, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(shorter.chunks.size(), 2u);
  const auto& narrow = shorter.chunks[shorter.home[0]];
  EXPECT_EQ(narrow.box[2] - narrow.box[0], 12);
  model.flop_span_dbu = 1;
  const auto plan = model.plan({0, 0, 256, 128}, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 2u);
  const auto& small = plan.chunks[plan.home[0]];
  EXPECT_EQ(small.box[2] - small.box[0], 16);
  EXPECT_EQ(small.box[3] - small.box[1], 128);
  const auto longer = model.plan({0, 0, 512, 256}, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(longer.chunks.size(), 2u);
  const auto& other = longer.chunks[longer.home[0]];
  EXPECT_EQ(other.box[2] - other.box[0], 32);

  auto ram = model.cell("ram", "", "", true, 11, 3);
  model.objects[ram].worker_halo = {2, 1};
  model.objects[ram].color_id = "small";
  const auto padded = model.plan({0, 0, 256, 128}, 2, 2, 0, .7, nullptr, "top");
  ASSERT_EQ(padded.chunks.size(), 2u);
  const auto& bank = padded.chunks[padded.home[ram]];
  EXPECT_EQ(bank.shape.minimum[0], 32);  // two 16-wide slots, including both halos and site rounding
  EXPECT_EQ(bank.shape.minimum[1], 14);  // one 6-high slot and eight flop equivalents
  EXPECT_GE(bank.box[2] - bank.box[0], 32);
  EXPECT_DOUBLE_EQ(bank.reserved, 16 * 6 + 1 / .7);
  const auto record = model.record(padded, "top");
  const auto& saved = record["chunks"][padded.home[ram]];
  EXPECT_DOUBLE_EQ(saved["planned_fill"].GetDouble(), 1 / ((bank.box[2] - bank.box[0]) * (bank.box[3] - bank.box[1]) - 16 * 6));
}

TEST(FpChunks, SpreadSeparatesCoincidentColorsAndTheirMemories) {
  const Chunk_box core{0, 0, 80, 80};
  std::vector<Chunk_box> b(16, {30, 30, 50, 50});
  std::vector<Floorplan_color> groups;
  for (int j = 0; j < 4; ++j) {
    groups.push_back({
        {4 * j, 4 * j + 1, 4 * j + 2, 4 * j + 3},
        0, {}
    });
  }
  auto replay = b;
  spread_footprints(b, groups, core);
  spread_footprints(replay, groups, core);
  EXPECT_EQ(replay, b);
  for (size_t j = 0; j < b.size(); ++j) {
    const auto& a = b[j];
    EXPECT_EQ(a[2] - a[0], 20);
    EXPECT_EQ(a[3] - a[1], 20);
    EXPECT_GE(std::min(a[0], a[1]), 0);
    EXPECT_LE(std::max(a[2], a[3]), 80);
    for (size_t k = 0; k < j; ++k) {
      const auto& t = b[k];
      EXPECT_TRUE(a[0] >= t[2] || t[0] >= a[2] || a[1] >= t[3] || t[1] >= a[3]);
    }
  }
}

TEST(FpChunks, SlotAssignmentFollowsGlobalPlacementWithoutEnteringCutout) {
  const Chunk_box core{0, 0, 100, 80};
  const std::vector<Chunk_box> excluded{
      {40, 40, 100, 80}
  };
  std::vector<Macro_slot> bank{
      {  {0, 0, 20, 20}, {90, 70}},
      {{80, 0, 100, 20}, {10, 10}},
      {{20, 60, 40, 80}, {50, 70}}
  };
  fit_macro_slots(bank, core, {1, 1}, excluded);
  EXPECT_EQ(bank[1].box, (Chunk_box{0, 0, 20, 20}));
  EXPECT_EQ(bank[0].box[0], 80);
  EXPECT_GT(bank[0].box[1], 0);
  EXPECT_LE(bank[0].box[3], 40);
  EXPECT_LE(bank[2].box[2], 40);
}

TEST(FpChunks, AutomaticCutsLeaveRoomForTrackAlignment) {
  Chunk_model m;
  m.flop_span_dbu = 1;
  m.target_homes = 2;
  std::vector<int> ends;
  for (int i = 0; i < 8; ++i) {
    auto id = m.cell("mem" + std::to_string(i), "", "", true, 6, 6);
    m.objects[id].color_id = i < 4 ? "left" : "right";
    m.objects[id].worker_halo = {1, 1};
    ends.push_back(id);
  }
  m.net(ends, true);
  const auto solve = [&](double step) { return m.plan({0, 0, 32 + 2 * step, 16 + step}, 1, 1, 0, .8, nullptr, "top"); };
  EXPECT_EQ(solve(0).fine_tiles.size(), 2u);
  m.signal_pitch_dbu = 1;
  EXPECT_EQ(solve(0).fine_tiles.size(), 1u);
  auto fit = solve(1);
  ASSERT_EQ(fit.fine_tiles.size(), 2u);
  for (const auto& home : fit.chunks) {
    EXPECT_EQ(home.reserved, 4 * 8 * 8);
  }
}

TEST(FpChunks, MixedBankRowsFollowTargetsAndKeepPaddedClearance) {
  // The two short macros prefer the lower row and the tall ones the upper.
  // At this pitch a slide alone cannot reverse the two rows.
  std::vector<Macro_slot> bank{
      {  {1, 1, 11, 13},   {6, 15}},
      { {12, 1, 22, 13},  {17, 15}},
      { {1, 14, 11, 21},  {6, 4.5}},
      {{12, 14, 22, 21}, {17, 4.5}}
  };
  fit_macro_slots(bank, {0, 0, 23, 22}, {1, 1}, {});
  for (const auto& s : bank) {
    EXPECT_EQ(s.box[0] + s.box[2], 2 * s.goal[0]);
    EXPECT_EQ(s.box[1] + s.box[3], 2 * s.goal[1]);
  }
}

TEST(FpChunks, LocalEndpointAveragesChooseOneSharedSeamAndSpreadTies) {
  // The left worker wraps around the bottom and top of its neighbor.
  auto p = tiled({
      { 0,  0, 100, 100},
      {40, 20, 100,  80}
  });
  p.fine_tiles.resize(2);
  std::vector<Chunk_object> objects(2);
  apply_chunk_regions(p,
                      {
                          {"0", {{0, 0, 40, 100}, {40, 0, 100, 20}, {40, 80, 100, 100}}}
  },
                      objects, {0, 0, 100, 100}, {1, 1});
  std::vector<Interface_net> wires;
  for (int i = 0; i < 4; ++i) {
    auto& w = wires.emplace_back();
    w.index = i;
    w.name = std::to_string(i);
    w.contacts = {
        {0, "", {}},
        {1, "", {}}
    };
    w.contacts[0].origin = i == 3 ? Chunk_point{70, 90} : Chunk_point{30, 40};
    w.contacts[1].origin = i == 3 ? Chunk_point{80, 70} : Chunk_point{50, 60};
  }
  refine_templates(p, wires, objects, {}, {0, 0, 100, 100}, {1, 1}, false, {}, {}, {}, 4);
  for (int i = 0; i < 4; ++i) {
    const auto& t = wires[i].contacts;
    EXPECT_EQ(t[0].xy, t[1].xy);
    EXPECT_EQ(t[0].xy, (i == 3 ? Chunk_point{75, 80} : Chunk_point{40, 46. + 4 * i}));
  }
}

TEST(FpChunks, AdjacentTilesFollowSharedNetsAndMemory) {
  // Four equal corners. Change only the nets between the already spread tiles.
  std::vector<Chunk_object> objects(4);
  std::vector<Floorplan_color> groups;
  for (int i = 0; i < 4; ++i) {
    groups.push_back({{i}, 10, {}});
  }
  const auto plan = [&](int peer, uint64_t capacity, size_t target, bool route = false, double tracks = 0) {
    Chunk_plan p;
    if (route) {
      p.predictor.context = std::string(route_memory_prefix) + "unit";
    }
    p.pitch = {1, 1};
    p.global_footprints = {
        {10, 10, 20, 20},
        {60, 10, 70, 20},
        {10, 60, 20, 70},
        {60, 60, 70, 70}
    };
    const Chunk_box core{0, 0, 80, 80};
    tile_colors(p, core, groups, objects, 1,
                {
                    {{0, peer},   50},
                    {   {0, 3}, 1000}
    },
                capacity, target, [](auto&, auto&, auto*) { return true; }, 0, tracks);
    return p;
  };
  // Diagonal contact cannot win regardless of traffic.
  for (int peer : {1, 2}) {
    const auto merged = plan(peer, 40, 3);
    ASSERT_EQ(merged.fine_tiles.size(), 4u);
    for (const auto& tile : merged.fine_tiles) {
      EXPECT_EQ(tile.pieces.size(), 3u);
    }
    ASSERT_EQ(merged.chunks.size(), 3u);
    EXPECT_TRUE(std::ranges::any_of(merged.chunks, [&](const auto& c) { return c.objects == std::vector<int>{0, peer}; }));
    const auto limited = plan(peer, 10, 1);
    EXPECT_EQ(limited.chunks.size(), 4u);
    ASSERT_EQ(limited.tile_trials.size(), 1u);
    EXPECT_EQ(limited.tile_trials[0].terminals, 2 * 1050);
    EXPECT_EQ(limited.tile_trials[0].feedthroughs, 1000);
    EXPECT_EQ(plan(peer, 20, 1).chunks.size(), 2u);
    EXPECT_EQ(plan(peer, 40, 1).chunks.size(), 1u);
    EXPECT_THROW(plan(peer, 9, 1), Chunk_plan_infeasible);
  }
  // A diagonal bundle needs a third tile for transit. Join across each
  // overloaded edge of that path and recompute demand after the first join.
  const auto through = plan(1, 40, 4, false, 1);
  EXPECT_GE(through.congested_merges, 2u);
  EXPECT_EQ(through.congested_boundaries, 0u);
  EXPECT_TRUE(std::ranges::any_of(through.chunks, [](const auto& c) { return c.objects.size() >= 3 && c.objects.front() == 0 && c.objects.back() == 3; }));
  // The color counts are small enough to fit anywhere, but the
  // routing grid spans the full box, including excluded corners.
  Chunk_predictor route;
  route.context = std::string(route_memory_prefix) + "unit";
  const auto full = route.route_workspace(0, 0, 80 * 80);
  EXPECT_EQ(plan(1, full, 1, true).chunks.size(), 1u);
  EXPECT_GT(plan(1, full - 1, 1, true).chunks.size(), 1u);
  EXPECT_THROW(plan(1, 40, 1, true), Chunk_plan_infeasible);
}

TEST(FpChunks, OversizedColorReportsTheMemoryLowerBound) {
  Chunk_plan p;
  p.pitch = {1, 1};
  p.global_footprints = {
      { 0, 0, 10, 10},
      {10, 0, 20, 10},
      {20, 0, 30, 10}
  };
  std::vector<Chunk_object> objects(3);
  objects[0].id = "small";
  objects[1].id = "logic";
  objects[2].macro = true;
  objects[2].color_id = objects[1].id;
  const std::vector<Floorplan_color> groups{
      {   {0}, 12, {}},
      {{2, 1}, 25, {}}
  };
  try {
    tile_colors(p, {0, 0, 40, 40}, groups, objects, 1, {}, 10, 2, [](auto&, auto&, auto*) { return true; });
    FAIL() << "a worker cannot hold the memory and its logic";
  } catch (const Chunk_plan_infeasible& error) {
    const std::string_view message(error.what());
    EXPECT_TRUE(message.contains("'logic'"));
    EXPECT_TRUE(message.contains("25 bytes"));
    EXPECT_TRUE(message.contains("10 available"));
  }
}

TEST(FpChunks, MaskedClockCountsForTheCutWithoutDrivingPlacement) {
  Chunk_model m;
  std::vector<int> pins;
  for (int i = 0; i < 3; ++i) {
    pins.push_back(m.cell(std::to_string(i), "", "", false, 1, 1));
  }
  pins.push_back(2);
  m.net(pins, false, {}, "clock", {}, true);
  EXPECT_TRUE(m.shared_nets().empty());
  EXPECT_EQ(m.shared_nets(true).at({0, 1, 2}), 1u);
  m.net(pins, true, {}, "data", {}, true);
  EXPECT_EQ(m.shared_nets().at({0, 1, 2}), 1u);
  EXPECT_EQ(m.shared_nets(true).at({0, 1, 2}), 2u);
}

TEST(FpChunks, BusyAdjacentInterfaceOutweighsASmallQuietPair) {
  Chunk_plan p;
  p.pitch = {1, 1};
  p.global_footprints = {
      {10, 10, 20, 20},
      {60, 10, 70, 20},
      {10, 60, 20, 70},
      {60, 60, 70, 70}
  };
  std::vector<Floorplan_color> colors{
      {{0}, 100,  "left"},
      {{1}, 100, "right"},
      {{2},  10,   "aux"},
      {{3},  10,   "aux"}
  };
  std::vector<Chunk_object> objects(4);
  tile_colors(
      p,
      {
          0, 0, 80, 80
  },
      colors, objects, 1, {{{0, 1}, 150}, {{2, 3}, 3}}, 250, 3, [](auto&, auto&, auto*) { return true; }, 0, 2);
  ASSERT_EQ(p.chunks.size(), 3u);
  EXPECT_TRUE(std::ranges::any_of(p.chunks, [](const auto& c) { return c.objects == std::vector<int>{0, 1}; }));
}

TEST(FpChunks, TeeClearanceIncludesBothHalosAndEightFlopsBeforeMerging) {
  Chunk_model m;
  m.flop_span_dbu = 1;
  m.target_homes = 1;
  std::vector<int> pins;
  for (int i = 0; i < 4; ++i) {
    const auto name = "ram" + std::to_string(i);
    const int id = m.cell(name, "", "", true, 2, 2);
    m.objects[id].worker_halo = {1, 1};
    m.objects[id].color_id = name;
    pins.push_back(id);
  }
  m.net(pins, true);
  // Four interlocking T shapes need four pitches of 2 + 2*1 + 8 = 12.
  // Take away just one site, then just one row. Both cuts must be rejected.
  for (auto size : {
           Chunk_point{48, 48},
           Chunk_point{47, 48},
           Chunk_point{48, 47}
  }) {
    const auto p = m.plan({0, 0, size[0], size[1]}, 1, 1, 0, 1, nullptr, "top");
    ASSERT_EQ(p.chunks.size(), 1u);
    ASSERT_EQ(p.fine_tiles.size(), 4u);
    for (const auto& t : p.fine_tiles) {
      EXPECT_EQ(t.pieces.size(), size[0] == 48 && size[1] == 48 ? 3u : 1u);
      for (const auto& b : t.pieces) {
        EXPECT_GE(b[2] - b[0], 12);
        EXPECT_GE(b[3] - b[1], 12);
      }
    }
  }
}

TEST(FpChunks, LearningReplaysTheSameMergesAndRespectsTheWorkerBudget) {
  const auto solve = [](uint64_t capacity, unsigned pins, bool route = false) {
    Chunk_plan p;
    if (route) {
      p.predictor.context = std::string(route_memory_prefix) + "unit";
    }
    p.pitch = {1, 1};
    p.global_footprints = {
        { 0,  0, 40, 40},
        {40,  0, 80, 40},
        { 0, 40, 40, 80},
        {40, 40, 80, 80}
    };
    std::vector<Floorplan_color> colors;
    std::vector<Chunk_object> objects(4);
    for (int i = 0; i < 4; ++i) {
      objects[i].cells = 30000;
      colors.push_back({{i}, 1, {}});
    }
    tile_colors(
        p,
        {
            0, 0, 80, 80
    },
        colors, objects, .5, {{{0, 1, 2, 3}, pins}}, capacity, 1, [](auto&, auto&, auto*) { return true; }, 1, 1);
    return p;
  };
  const auto light = solve(4, 1), repeat = solve(4, 1), heavy = solve(4, 100000), limited = solve(1, 100000);
  EXPECT_GT(light.chunks.size(), 1u);
  ASSERT_EQ(light.tile_trials.size(), repeat.tile_trials.size());
  ASSERT_GT(light.tile_trials.size(), 1u);
  for (size_t i = 0; i < light.tile_trials.size(); ++i) {
    EXPECT_EQ(light.tile_trials[i].homes, repeat.tile_trials[i].homes);
    // A broadcast needs one link for each additional live home.
    EXPECT_EQ(light.tile_trials[i].terminals, 2 * (light.tile_trials[i].homes - 1));
    EXPECT_DOUBLE_EQ(light.tile_trials[i].score, repeat.tile_trials[i].score);
  }
  EXPECT_EQ(heavy.chunks.size(), 1u);
  EXPECT_EQ(limited.chunks.size(), 4u);
  const auto routed = solve(UINT64_MAX, 1, true);
  ASSERT_EQ(routed.tile_trials.size(), light.tile_trials.size());
  // The four interlocking tiles have overlapping grid boxes. At one
  // worker the exclusion cost vanishes.
  EXPECT_GT(routed.tile_trials.front().score, light.tile_trials.front().score);
  EXPECT_DOUBLE_EQ(routed.tile_trials.back().score, light.tile_trials.back().score);
}

TEST(FpChunks, LearnedCutBudgetsEscapeTracksWithoutForbiddingForcedCuts) {
  const auto solve = [](double tracks, uint64_t capacity, unsigned signals = 20) {
    Chunk_plan p;
    p.pitch = {1, 1};
    p.global_footprints = {
        { 0, 0,  50, 50},
        {50, 0, 100, 50}
    };
    std::vector<Chunk_object> objects(2);
    for (auto& object : objects) {
      object.cells = 30000;
    }
    tile_colors(
        p,
        {
            0, 0, 100, 50
    },
        {{{0}, 1, {}}, {{1}, 1, {}}}, objects, .5, {{{0, 1}, signals}}, capacity, 1, [](auto&, auto&, auto*) { return true; }, 1, tracks);
    return p;
  };
  const auto tight = solve(1, 2);
  const auto wide = solve(2, 2);
  ASSERT_EQ(tight.tile_trials.size(), 2u);
  const auto& cut = tight.tile_trials.front();
  ASSERT_EQ(cut.homes, 2u);
  EXPECT_DOUBLE_EQ(cut.peak_pressure, .4);
  EXPECT_DOUBLE_EQ(cut.preferred_pressure(), .8);
  EXPECT_EQ(tight.chunks.size(), 1u);
  // At this pitch splitting saves less than the connected clock handoff costs.
  EXPECT_EQ(solve(1.2, 2).chunks.size(), 1u);
  EXPECT_EQ(wide.chunks.size(), 2u);
  // Same fraction of escape tracks as wide. Connecting and checking this
  // many bridges costs more than the split saves, unless memory requires it.
  EXPECT_EQ(solve(260, 2, 2600).chunks.size(), 1u);
  EXPECT_EQ(solve(260, 1, 2600).chunks.size(), 2u);
  EXPECT_EQ(solve(1, 1).chunks.size(), 2u);
}

TEST(FpChunks, BusyCutOverridesCountButRespectsMemoryAndTrackPhase) {
  const auto solve = [](unsigned signals, uint64_t capacity, double share = 1) {
    Chunk_plan p;
    p.pitch = {1, 1};
    p.global_footprints = {
        { 0, 0,  50, 50},
        {50, 0, 100, 50}
    };
    Chunk_contact_grid grid;
    grid.share = share;
    grid.lines[0].push_back({0, 4, 25});
    grid.lines[1].push_back({.5, 1, 50});
    // The vertical boundary can use 48 tracks after clearing the corners.
    tile_colors(
        p,
        {
            0, 0, 100, 50
    },
        {{{0}, 1, {}}, {{1}, 1, {}}}, std::vector<Chunk_object>(2), .5, {{{0, 1}, signals}}, capacity, 1024, [](auto&, auto&, auto*) { return true; }, 0, 1,
        grid);
    return p;
  };
  const auto at_limit = solve(36, 2);
  EXPECT_EQ(at_limit.chunks.size(), 2u);
  EXPECT_DOUBLE_EQ(at_limit.final_contact_pressure, .75);
  const auto joined = solve(37, 2);
  EXPECT_EQ(joined.fine_tiles.size(), 2u);
  ASSERT_EQ(joined.chunks.size(), 1u);
  EXPECT_EQ(joined.chunks.front().objects, (std::vector<int>{0, 1}));
  EXPECT_EQ(joined.congested_merges, 1u);
  EXPECT_EQ(joined.congested_boundaries, 0u);
  EXPECT_DOUBLE_EQ(joined.final_contact_pressure, 0);
  EXPECT_EQ(solve(19, 2, .5).chunks.size(), 1u);
  const auto limited = solve(37, 1);
  EXPECT_EQ(limited.chunks.size(), 2u);
  EXPECT_EQ(limited.congested_boundaries, 1u);
  EXPECT_EQ(limited.congested_merges, 0u);
}

TEST(FpChunks, TeeAspectAlsoBoundsTheWholeOutline) {
  // A 30-by-10 stem with two 30-by-5 arms would span a 9:1 box.
  Chunk_plan p;
  p.pitch = {1, 1};
  p.global_footprints = {
      { 0, 0, 15, 10},
      {15, 0, 75, 10},
      {75, 0, 90, 10}
  };
  std::vector<Floorplan_color> colors{
      {{0}, 1, {}},
      {{1}, 1, {}},
      {{2}, 1, {}}
  };
  tile_colors(p, {0, 0, 90, 10}, colors, std::vector<Chunk_object>(3), .5, {}, 3, 3, [](auto&, auto&, auto*) { return true; });
  ASSERT_EQ(p.fine_tiles.size(), 3u);
  for (const auto& t : p.fine_tiles) {
    EXPECT_EQ(t.pieces.size(), 1u);
  }
}

TEST(FpChunks, TeeSplitsABankThatBlocksEveryThroughCut) {
  Chunk_model m;
  m.flop_span_dbu = 1;
  m.target_homes = 3;
  std::vector<int> pins;
  for (int i = 0; i < 104; ++i) {
    const int id = m.cell("s" + std::to_string(i), "", "", true, 8, 8);
    m.objects[id].worker_halo = {1, 1};
    m.objects[id].color_id = "bank";
    pins.push_back(id);
  }
  for (const auto* color : {"left", "right"}) {
    for (int i = 0; i < 8; ++i) {
      pins.push_back(m.cell(color, "", "", false, 10, 10));
    }
  }
  m.net(pins, true);
  const auto p = m.plan({0, 0, 120, 100}, 1, 1, 0, 1, nullptr, "top");
  ASSERT_EQ(p.fine_tiles.size(), 3u);
  ASSERT_EQ(p.chunks.size(), 3u);
  const auto& bank = p.chunks[p.home.front()];
  EXPECT_EQ(bank.objects.size(), 104u);
  EXPECT_EQ(bank.region.size(), 3u);
  EXPECT_EQ(bank.reserved, 10400);
  EXPECT_EQ(bank.exclusions.size(), 2u);
}

TEST(FpChunks, TeeAndMergedRegionsKeepSeedsContactsAndCapacityOnReplay) {
  Chunk_model m;
  m.flop_span_dbu = 1;
  std::vector<int> pins;
  for (int i = 0; i < 3; ++i) {
    const auto name = "logic" + std::to_string(i);
    pins.push_back(m.cell(name, "", "", false, 10, 10));
    auto ram = m.cell("bank" + std::to_string(i), "", "", true, 2, 2);
    m.objects[ram].color_id = name;
    m.objects[ram].worker_halo = {1, 1};
    pins.push_back(ram);
  }
  m.net(pins, true);
  auto solve = [&](int target, const metadata::Bundle* input = nullptr) {
    m.target_homes = target;
    return m.plan({0, 0, 120, 120}, 1, 1, 0, .8, input, "top");
  };
  auto p = solve(1024);
  ASSERT_EQ(p.fine_tiles.size(), 3u);
  ASSERT_EQ(p.chunks.size(), 3u);
  const auto found = std::ranges::find_if(p.chunks, [](const auto& c) { return c.region.size() == 3; });
  ASSERT_NE(found, p.chunks.end());
  const auto& c = *found;
  ASSERT_FALSE(c.exclusions.empty());
  const auto& r = c.region;
  int x = r[0][2] == r[1][0] ? 0 : 1;
  int y = x ^ 1;
  EXPECT_EQ(r[1][x + 2], r[2][x]);
  EXPECT_TRUE((r[0][y] == r[1][y] && r[1][y] == r[2][y]) || (r[0][y + 2] == r[1][y + 2] && r[1][y + 2] == r[2][y + 2]));
  for (int j : {0, 2}) {
    EXPECT_LT(r[j][y + 2] - r[j][y], r[1][y + 2] - r[1][y]);
  }
  for (const auto& piece : r) {
    EXPECT_TRUE(c.shape.fits(piece));
  }
  ASSERT_FALSE(c.ports.empty());
  EXPECT_EQ(c.ports.front().xy, c.project_port(c.ports.front().xy));
  auto record = m.record(p, "top");
  Chunk_measure measure(record);
  measure.cell(c.exclusions.front(), false, "logic0");
  const auto results = measure.record("top");
  EXPECT_EQ(results["chunks"][p.home[c.objects.front()]]["cell_area_dbu2"].GetDouble(), 0);
  metadata::Bundle saved;
  saved.replace(record);
  const auto replay = solve(1024, &saved);
  EXPECT_EQ(replay.chunks[p.home[c.objects.front()]].region, c.region);
  EXPECT_EQ(replay.seeds, p.seeds);
  EXPECT_EQ(replay.selected_overlap, p.selected_overlap);
  for (int count : {2, 1}) {
    const auto merged = solve(count);
    ASSERT_EQ(merged.chunks.size(), size_t(count));
    EXPECT_EQ(merged.seeds, p.seeds);
    EXPECT_EQ(merged.global_footprints, p.global_footprints);
    ASSERT_EQ(merged.fine_tiles.size(), 3u);
    for (size_t j = 0; j < 3; ++j) {
      EXPECT_EQ(merged.fine_tiles[j].pieces, p.fine_tiles[j].pieces);
      EXPECT_EQ(merged.home[2 * j], merged.home[2 * j + 1]);
    }
    EXPECT_GE(merged.selected_overlap, merged.fine_overlap);
  }
}

TEST(FpChunks, OversizedHintBacksOffWithoutRelaxingSpanOrBudget) {
  Chunk_model model;
  model.target_homes = 1024;
  model.flop_span_dbu = 1;
  for (int i = 0; i < 12; ++i) {
    const auto scope = "unit" + std::to_string(i);
    model.cell(scope + ".logic", scope, "unit", false, 1, 1);
  }
  Chunk_predictor predictor;
  predictor.context = "test/span";
  predictor.rate = {1, 0, 0, 0};
  const auto plan
      = [&](uint64_t budget, const metadata::Bundle* input = nullptr) { return model.plan({0, 0, 16, 16}, 1, 1, budget, .7, input, "top", predictor); };
  const auto fit = plan(12);
  ASSERT_EQ(fit.chunks.size(), 4u);
  for (const auto& c : fit.chunks) {
    EXPECT_EQ(c.box[2] - c.box[0], 8);
    EXPECT_EQ(c.box[3] - c.box[1], 8);
  }
  metadata::Bundle saved;
  saved.replace(model.record(fit, "top"));
  const auto replay = plan(12, &saved);
  EXPECT_EQ(replay.home, fit.home);
  EXPECT_EQ(replay.seeds, fit.seeds);
  EXPECT_THROW(plan(2), Chunk_plan_infeasible);
}

TEST(FpChunks, RejectsUnpackableHalosAndChecksEachColorAtItsOwnDensity) {
  Chunk_model model;
  const int a = model.cell("a", "", "", true, 6, 6);
  const int b = model.cell("b", "", "", true, 6, 6);
  model.objects[a].worker_halo = model.objects[b].worker_halo = {1, 1};
  // Two 8 by 8 slots have enough total area here but cannot fit side by side.
  EXPECT_THROW(model.plan({0, 0, 12, 12}, 1, 1, 0, 1, nullptr, "top"), Chunk_plan_infeasible);
  model.cell("left", "", "", false, 4, 4);
  model.cell("right", "", "", false, 4, 4);
  metadata::Bundle input(R"([{"class":"livehd.placement.chunk_guidance","design":"top","id":"targets","targets":[
    {"kind":"color","selector":"left","density":0.5},{"kind":"color","selector":"right","density":1}]}])");
  const auto plan = model.plan({0, 0, 16, 11}, 1, 1, 0, .5, &input, "top");
  EXPECT_EQ(plan.chunks.front().reserved, 128 + 32 + 16);
  EXPECT_THROW(model.plan({0, 0, 16, 10}, 1, 1, 0, .5, &input, "top"), Chunk_plan_infeasible);
}

TEST(FpChunks, AspectLimitAppliesToLeavesAndAllowsLongIntermediateCuts) {
  Chunk_model model;
  for (int i = 0; i < 8; ++i) {
    model.cell("logic" + std::to_string(i), "", "", false, 1, 1);
  }
  const Chunk_box core{0, 0, 320, 10};
  model.target_homes = 8;
  const auto plan = model.plan(core, 1, 1, 0, .7, nullptr, "top");
  ASSERT_EQ(plan.chunks.size(), 8u);
  for (const auto& c : plan.chunks) {
    EXPECT_EQ(c.box[2] - c.box[0], 40);
    EXPECT_EQ(c.box[3] - c.box[1], 10);
  }
  model.target_homes = 1;
  EXPECT_EQ(model.plan(core, 1, 1, 0, .7, nullptr, "top").chunks.front().box, core);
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
TEST(FpChunks, WorkerExclusionsCoalesceOnlyAcrossContiguousTileEdges) {
  auto p = tiled({
      {0, 0, 100, 100}
  });
  // An upright in the middle separates two gaps with identical heights.
  const std::vector<Chunk_box> tiles{
      { 0,  0,  25,  50},
      {25,  0,  75,  50},
      {75,  0, 100,  50},
      {40, 50,  60, 100}
  };
  apply_chunk_regions(p,
                      {
                          {"0", tiles}
  },
                      std::vector<Chunk_object>(1), {0, 0, 100, 100}, {1, 1});
  const std::vector<Chunk_box> expected{
      { 0, 50,  40, 100},
      {60, 50, 100, 100}
  };
  EXPECT_EQ(p.chunks.front().exclusions, expected);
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
