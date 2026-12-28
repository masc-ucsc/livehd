// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "worker_pool.hpp"

#include <atomic>
#include <stdexcept>
#include <vector>

#include "gtest/gtest.h"

TEST(WorkerPool, RunsEveryWorkerOnce) {
  constexpr size_t count = 4;
  std::vector<std::atomic<size_t>> visits(count);

  livehd::run_workers(count, [&](size_t worker) { ++visits[worker]; });

  for (const auto& visit : visits) {
    EXPECT_EQ(visit.load(), 1U);
  }
}

TEST(WorkerPool, AllowsNoWorkers) {
  bool called = false;
  livehd::run_workers(0, [&](size_t) { called = true; });
  EXPECT_FALSE(called);
}

TEST(WorkerPool, PropagatesWorkerExceptionAfterJoin) {
  EXPECT_THROW(livehd::run_workers(3,
                                   [](size_t worker) {
                                     if (worker == 1) {
                                       throw std::runtime_error("worker failed");
                                     }
                                   }),
               std::runtime_error);
}

TEST(WorkerCrew, EveryTurnRunsEachIndexOnce) {
  livehd::Worker_crew crew;
  crew.run(0, [](size_t) { FAIL() << "no index to run"; });
  // Turns that need more threads, fewer, and none but the calling one.
  for (const size_t count : {1, 4, 2, 7, 1, 7, 3}) {
    for (unsigned turn = 0; turn < 200; ++turn) {
      std::vector<std::atomic<size_t>> visits(count);
      crew.run(count, [&](size_t i) { ++visits[i]; });
      for (const auto& visit : visits) {
        ASSERT_EQ(visit.load(), 1U);
      }
    }
  }
}

TEST(WorkerCrew, AnErrorSurfacesAfterTheTurnAndTheCrewGoesOn) {
  livehd::Worker_crew crew;
  for (const size_t thrower : {0, 2}) {
    std::atomic<size_t> visits{0};
    EXPECT_THROW(crew.run(4,
                          [&](size_t i) {
                            ++visits;
                            if (i == thrower) {
                              throw std::runtime_error("worker failed");
                            }
                          }),
                 std::runtime_error);
    EXPECT_EQ(visits.load(), 4U);
  }
  std::atomic<size_t> sum{0};
  crew.run(4, [&](size_t i) { sum += i; });
  EXPECT_EQ(sum.load(), 6U);
}
