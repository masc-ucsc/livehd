// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chunk_refine.hpp"

#include <algorithm>
#include <numeric>

#include "core/job_manager.hpp"
#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
// Three adjacent homes, with zero, one and two movable memories respectively.
// The middle one also has a fixed memory which must never become a candidate.
struct Homes {
  Chunk_model model;
  Chunk_plan plan;
  DreamPlace::native::Design d;
  std::vector<std::string> names{"a.q", "a.c", "b.q", "b.c", "b.mem", "c.q", "c.c", "c.mem0", "c.mem1", "b.fixed"};
  std::vector<int> owners;
  std::vector<std::uint8_t> flops{1, 0, 1, 0, 0, 1, 0, 0, 0, 0};

  Homes() {
    d.layout = {0, 0, 96, 32, 1, 1};
    d.num_movable = 9;
    d.node_x = {2, 20, 35, 48, 44, 72, 85, 68, 86, 53};
    d.node_y = {7, 20, 7, 20, 11, 7, 20, 9, 18, 9};
    d.node_macro = {0, 0, 0, 0, 1, 0, 0, 1, 1, 1};
    d.node_snap_class = {-1, -1, -1, -1, 0, -1, -1, 1, 1, 0};
    d.node_size_x = d.node_size_y = {1, 1, 1, 1, 4, 1, 1, 4, 4, 4};
    d.node_halo_x = d.node_halo_y = {0, 0, 0, 0, 1, 0, 0, 1, 1, 1};
    d.pin2node = {0, 1, 1, 2, 2, 3, 3, 4, 3, 5, 5, 6, 6, 7, 5, 8, 4, 9};
    d.flat_net2pin.resize(d.pin2node.size());
    std::iota(d.flat_net2pin.begin(), d.flat_net2pin.end(), 0);
    d.flat_net2pin_start = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18};
    d.pin_offset_x = d.pin_offset_y = std::vector<double>(d.pin2node.size(), .5);
    d.build_maps();
    for (int j = 0; j < 3; ++j) {
      auto& c = plan.chunks.emplace_back();
      c.id = std::to_string(j);
      c.box = {32. * j, 0, 32. * (j + 1), 32};
      c.density = .5;
    }
    plan.chunks[0].ports.push_back({
        "ab", {32, 4},
         1
    });
    plan.chunks[1].ports.push_back({
        "ab", {32, 4},
         1
    });
    plan.chunks[1].ports.push_back({
        "bc", {64, 26},
         4
    });
    plan.chunks[2].ports.push_back({
        "bc", {64, 26},
         4
    });
    for (size_t i = 0; i < names.size(); ++i) {
      owners.push_back(model.cell(names[i], "", "", d.node_macro[i], d.node_size_x[i], d.node_size_y[i]));
      plan.home.push_back(names[i].front() - 'a');
      plan.density.push_back(.5);
    }
  }

  Chunk_refine_stats run(unsigned trials, unsigned quadratic = 1, Chunk_seed_store* store = nullptr, bool macro_only = false) {
    return refine_chunk_seeds(d, model, plan, owners, names, 4, 1, {}, {}, store, {},
                              {.trials = trials, .flops = flops, .quadratic_rounds = quadratic, .macro_only = macro_only});
  }
};

TEST(ChunkRefine, MacroPlacementUsesIndependentFramesAndPublishesOnlyAfterSuccess) {
  Homes h;
  Chunk_macro_plan local{h.model, h.plan, h.owners, h.names};
  DreamPlace::native::Options ctl;
  ctl.num_threads = 1;
  ctl.bins_x = ctl.bins_y = 8;
  ctl.max_iterations = 4;
  ctl.macro_only_legalize = ctl.legalize = true;
  ctl.detailed_place = false;
  int merged = 0;
  ctl.after_macro_legalize = [&](auto& d) {
    EXPECT_EQ(d.num_movable, h.d.num_movable);
    ++merged;
  };
  const auto initial = h.d;
  auto changed = h.d;
  changed.node_x[7] = 73;
  changed.node_y[8] = 4;
  local.place(h.d, ctl);
  local.place(changed, ctl);
  EXPECT_EQ(merged, 2);
  for (int i = 0; i < h.d.num_movable; ++i) {
    int home = h.plan.home[h.owners[i]];
    const auto b = h.plan.chunks[home].box;
    EXPECT_GE(h.d.node_x[i], b[0] + h.d.node_halo_x[i]);
    EXPECT_LE(h.d.node_x[i] + h.d.node_size_x[i] + h.d.node_halo_x[i], b[2]);
    if (home < 2) {
      EXPECT_EQ(h.d.node_x[i], changed.node_x[i]);
      EXPECT_EQ(h.d.node_y[i], changed.node_y[i]);
    }
  }
  EXPECT_EQ(h.d.node_x.back(), initial.node_x.back());
  EXPECT_EQ(h.d.node_y.back(), initial.node_y.back());
  auto failed = initial;
  ctl.after_macro_legalize = [](auto&) { throw Chunk_placement_error("last", "no track access"); };
  EXPECT_THROW(local.place(failed, ctl), Chunk_placement_error);
  EXPECT_EQ(failed.node_x, initial.node_x);
  EXPECT_EQ(failed.node_y, initial.node_y);
}

TEST(ChunkRefine, ParallelMacroPlansKeepExclusionsAndMatchSerial) {
  auto& jobs = Job_manager::global();
  const auto saved = jobs.ceiling();
  auto probe = jobs.exchange_probe([] { return Host_resources{.cpus = 8, .ram = 32ull << 30, .available = 24ull << 30, .rss = 1ull << 20}; });
  Homes h;
  for (auto& home : h.plan.chunks) {
    home.bytes = 1ull << 20;
  }
  h.plan.chunks[2].exclusions.push_back({80, 16, 96, 32});
  h.plan.fine_tiles.resize(3);
  h.plan.pitch = {1, 1};
  h.plan.seeds.resize(h.names.size());
  h.plan.seeds[4] = {43, 10, 49, 16};
  h.plan.seeds[7] = {67, 8, 73, 14};
  h.plan.seeds[8] = {86, 9, 92, 15};
  Chunk_macro_plan local{h.model, h.plan, h.owners, h.names};
  DreamPlace::native::Options ctl;
  ctl.num_threads = 1;
  ctl.bins_x = ctl.bins_y = 8;
  ctl.max_iterations = 4;
  ctl.macro_only_legalize = ctl.legalize = true;
  ctl.detailed_place = false;
  auto a = h.d, b = h.d;
  jobs.configure(1);
  EXPECT_NO_THROW(local.place(a, ctl));
  EXPECT_EQ(local.peak_batch, 1u);
  jobs.configure(3);
  EXPECT_NO_THROW(local.place(b, ctl));
  EXPECT_EQ(local.peak_batch, 3u);
  EXPECT_EQ(a.node_x, b.node_x);
  EXPECT_EQ(a.node_y, b.node_y);
  for (int i : {7, 8}) {
    EXPECT_TRUE(b.node_x[i] + 5 <= 80 || b.node_y[i] + 5 <= 16);
  }
  jobs.configure(saved);
  jobs.exchange_probe(std::move(probe));
}

TEST(ChunkRefine, ParallelHomesMatchSerialLearningAndRefinement) {
  auto& jobs = Job_manager::global();
  const auto saved = jobs.ceiling();
  auto probe = jobs.exchange_probe([] { return Host_resources{.cpus = 8, .ram = 32ull << 30, .available = 24ull << 30, .rss = 1ull << 20}; });
  for (unsigned trials : {0u, 3u}) {
    Homes serial, parallel;
    for (auto& c : parallel.plan.chunks) {
      c.bytes = 1ull << 20;
    }
    serial.plan = parallel.plan;
    jobs.configure(1);
    const auto one = serial.run(trials);
    jobs.configure(3);
    const auto many = parallel.run(trials);
    EXPECT_EQ(one.peak_batch, 1u);
    EXPECT_EQ(many.peak_batch, 3u);
    EXPECT_EQ(one.learned, many.learned);
    EXPECT_EQ(one.solved, many.solved);
    EXPECT_EQ(serial.d.node_x, parallel.d.node_x);
    EXPECT_EQ(serial.d.node_y, parallel.d.node_y);
  }
  jobs.configure(saved);
  jobs.exchange_probe(std::move(probe));
}

TEST(ChunkRefine, LearnOnlyFlopsAndGroupedMemories) {
  Homes h;
  const auto initial = h.d;
  auto learned = h.run(4);
  ASSERT_EQ(learned.decisions.size(), 3u);
  for (size_t j = 0; j < learned.decisions.size(); ++j) {
    const auto& review = learned.decisions[j];
    EXPECT_EQ(review.trials, 4u);
    EXPECT_EQ(review.flop_seeds, 1u);
    EXPECT_EQ(review.macro_seeds, j == 2 ? 2u : 0u);
    EXPECT_FALSE(review.selected.empty());
    EXPECT_EQ(review.action, "solved");
  }
  std::ranges::sort(learned.learned);
  EXPECT_EQ(learned.learned, (std::vector<int>{0, 2, 5, 7, 8}));
  for (int i : {1, 3, 4, 6, 9}) {
    EXPECT_EQ(h.d.node_x[i], initial.node_x[i]);
    EXPECT_EQ(h.d.node_y[i], initial.node_y[i]);
  }
  for (int i : learned.learned) {
    const auto& box = h.plan.chunks[h.plan.home[i]].box;
    EXPECT_GE(h.d.node_x[i], box[0]);
    EXPECT_LE(h.d.node_x[i] + h.d.node_size_x[i], box[2]);
    EXPECT_GE(h.d.node_y[i], box[1]);
    EXPECT_LE(h.d.node_y[i] + h.d.node_size_y[i], box[3]);
  }
  EXPECT_NE(h.d.node_x, initial.node_x);
  Homes same;
  same.run(4);
  EXPECT_EQ(h.d.node_x, same.d.node_x);
  EXPECT_EQ(h.d.node_y, same.d.node_y);
}

TEST(ChunkRefine, MacroTrialsRequireThreeMovableMemoriesPerHome) {
  Homes small;
  const auto before = small.d;
  const auto skipped = small.run(3, 1, nullptr, true);
  EXPECT_EQ(skipped.peak_batch, 0u);
  EXPECT_TRUE(skipped.learned.empty());
  ASSERT_EQ(skipped.decisions.size(), 3u);
  for (const auto& home : skipped.decisions) {
    EXPECT_EQ(home.action, "skipped");
    EXPECT_EQ(home.trials, 0u);
  }
  EXPECT_EQ(small.d.node_x, before.node_x);
  EXPECT_EQ(small.d.node_y, before.node_y);

  for (bool indexed : {true, false}) {
    Homes control;
    // Turn the last home's ordinary cell into a third movable memory.
    control.d.node_macro[6] = 1;
    control.model.objects[control.owners[6]].macro = true;
    control.d.node_snap_class[6] = 1;
    control.plan.chunks[2].ports.clear();  // Use the skipped neighbor's flop as the exterior contact.
    control.d.build_maps();
    if (!indexed) {
      control.d.flat_node2pin_start.clear();
    }
    Homes challenger = control;
    const auto initial = challenger.d;
    const auto all = control.run(3);
    auto result = challenger.run(3, 1, nullptr, true);
    ASSERT_EQ(all.decisions.size(), 3u);
    ASSERT_EQ(result.decisions.size(), 3u);
    EXPECT_EQ(result.decisions[0].trials, 0u);
    EXPECT_EQ(result.decisions[1].trials, 0u);
    EXPECT_EQ(result.decisions[2].trials, 3u);
    EXPECT_EQ(result.decisions[2].macro_seeds, 3u);
    EXPECT_EQ(result.peak_batch, 1u);
    std::ranges::sort(result.learned);
    EXPECT_EQ(result.learned, (std::vector<int>{5, 6, 7, 8}));
    for (size_t i = 0; i < challenger.names.size(); ++i) {
      const auto& expected = i >= 5 && i <= 8 ? control.d : initial;
      EXPECT_EQ(challenger.d.node_x[i], expected.node_x[i]);
      EXPECT_EQ(challenger.d.node_y[i], expected.node_y[i]);
    }
  }
  Homes ordinary;
  EXPECT_EQ(ordinary.run(0, 1, nullptr, true).decisions.size(), 3u);
}

TEST(ChunkRefine, ContactChangesRefineOnlyAffectedHomes) {
  Chunk_seed_store store(testing::TempDir() + "home-contact-test", Chunk_seed_store::Mode::exact);
  Homes h;
  auto cold = h.run(2, 0, &store);
  Homes unchanged;
  auto warm = unchanged.run(2, 0, &store);
  EXPECT_EQ(warm.reused, 3u);
  EXPECT_EQ(warm.peak_batch, 0u);
  EXPECT_EQ(unchanged.d.node_x, h.d.node_x);
  EXPECT_EQ(unchanged.d.node_y, h.d.node_y);
  for (const auto& review : cold.decisions) {
    EXPECT_EQ(review.trials, 2u);
    EXPECT_TRUE(review.selected == "control" || review.selected == "spread");
  }
  Homes updated;
  updated.plan.chunks[0].ports[0].xy[1] = updated.plan.chunks[1].ports[0].xy[1] = 12;
  auto replay = updated.run(2, 0, &store);
  EXPECT_EQ(replay.refined, 2u);
  EXPECT_EQ(replay.reused, 1u);
  ASSERT_EQ(replay.decisions.size(), 3u);
  EXPECT_FALSE(replay.decisions[0].ports_same);
  EXPECT_FALSE(replay.decisions[1].ports_same);
  EXPECT_TRUE(replay.decisions[2].ports_same);
  EXPECT_EQ(replay.decisions[2].trials, 0u);
  for (int i : {5, 7, 8}) {
    EXPECT_DOUBLE_EQ(updated.d.node_x[i], h.d.node_x[i]);
    EXPECT_DOUBLE_EQ(updated.d.node_y[i], h.d.node_y[i]);
  }
}

TEST(ChunkRefine, UnplannedCutKeepsTheSameExteriorAsAnIsolatedSolve) {
  Homes h;
  h.plan.chunks[1].ports.clear();
  // This contact uses the first home's register position. The first home
  // must not publish its new position before the second has seen the cut.
  h.d.pin2node[2] = 0;
  h.d.build_maps();
  Homes single = h;
  h.run(2);
  auto isolated
      = refine_chunk_seeds(single.d, single.model, single.plan, single.owners, single.names, 4, 1, {}, 1, nullptr, {}, {.trials = 2, .flops = single.flops});
  ASSERT_EQ(isolated.learned, (std::vector<int>{2}));
  EXPECT_EQ(h.d.node_x[2], single.d.node_x[2]);
  EXPECT_EQ(h.d.node_y[2], single.d.node_y[2]);
}

TEST(ChunkRefine, DefaultKeepsMacroProposalsAndRejectsIncompleteMask) {
  Homes h;
  const auto initial = h.d;
  auto ordinary = h.run(0);
  EXPECT_TRUE(ordinary.learned.empty());
  for (int i : {4, 7, 8, 9}) {
    EXPECT_EQ(h.d.node_x[i], initial.node_x[i]);
    EXPECT_EQ(h.d.node_y[i], initial.node_y[i]);
  }
  h.flops.pop_back();
  EXPECT_THROW(h.run(2), std::invalid_argument);
}
}  // namespace
}  // namespace livehd::placement
