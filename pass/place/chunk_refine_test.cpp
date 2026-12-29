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
    plan.chunks[0].ports.push_back({"ab", {32, 4}, 1});
    plan.chunks[1].ports.push_back({"ab", {32, 4}, 1});
    plan.chunks[1].ports.push_back({"bc", {64, 26}, 4});
    plan.chunks[2].ports.push_back({"bc", {64, 26}, 4});
    for (size_t i = 0; i < names.size(); ++i) {
      owners.push_back(model.cell(names[i], "", "", d.node_macro[i], d.node_size_x[i], d.node_size_y[i]));
      plan.home.push_back(names[i].front() - 'a');
      plan.density.push_back(.5);
    }
  }

  Chunk_refine_stats run(unsigned trials, unsigned quadratic = 1, Chunk_seed_store* store = nullptr) {
    return refine_chunk_seeds(d, model, plan, owners, names, 4, 1, {}, {}, store, {}, {.trials = trials, .flops = flops, .quadratic_rounds = quadratic});
  }
};

TEST(ChunkRefine, ParallelHomesMatchSerialLearningAndRefinement) {
  auto& jobs = Job_manager::global();
  const auto saved = jobs.ceiling();
  auto probe = jobs.exchange_probe([] {
    return Host_resources{.cpus = 8, .ram = 32ull << 30, .available = 24ull << 30, .rss = 1ull << 20};
  });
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

TEST(ChunkRefine, ContactChangesRefineOnlyAffectedHomes) {
  Chunk_seed_store store(testing::TempDir() + "home-contact-test", Chunk_seed_store::Mode::exact);
  Homes h;
  auto cold = h.run(2, 0, &store);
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
  auto isolated = refine_chunk_seeds(single.d, single.model, single.plan, single.owners, single.names, 4, 1, {}, 1, nullptr, {},
                                     {.trials = 2, .flops = single.flops});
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
