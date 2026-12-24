// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "live_logic.hpp"

#include <algorithm>
#include <array>

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
constexpr Gate_price price{2, 5};
}

TEST(Live_logic, CountsTheReadersOfLiveGatesOnly) {
  Xag g;
  const auto a = g.input("a"), b = g.input("b"), c = g.input("c");
  const auto ab = g.land(a, b), sum = g.lxor(ab, c);
  g.land(ab, ~c);  // no output reads it
  const std::vector<Xsignal> outputs{sum, ~ab, sum};
  Budget work{1000};
  const auto live = live_logic(g, outputs, price, work);
  ASSERT_TRUE(live);
  EXPECT_EQ(live->order, (std::vector<Id>{ab.id, sum.id}));
  EXPECT_EQ(live->cost, 7U);
  EXPECT_EQ(live->references[ab.id], 2U);
  EXPECT_EQ(live->references[sum.id], 2U);
  EXPECT_EQ(live->references[c.id], 1U);

  const auto copy = compact(g, outputs, price, work);
  ASSERT_TRUE(copy);
  EXPECT_EQ(copy->estimated_cost, 7U);
  EXPECT_EQ(copy->graph.size(), 6U);  // the constant, three inputs, two gates
  EXPECT_EQ(copy->graph.input_names(), g.input_names());
  const std::array invalid{Xsignal{static_cast<Id>(g.size())}};
  EXPECT_FALSE(live_logic(g, invalid, price, work));
  EXPECT_FALSE(compact(g, invalid, price, work));
  Budget little{3};
  EXPECT_FALSE(live_logic(g, outputs, price, little));
  EXPECT_FALSE(compact(g, outputs, price, little));
}

TEST(Live_logic, FreeGatesStillReadTheirInputs) {
  Xag g;
  const auto a = g.input("a"), b = g.input("b"), c = g.input("c");
  const auto ab = g.land(a, b), sum = g.lxor(ab, c);
  const std::array outputs{sum};
  Budget work{1000};
  const Gate_price free_xor{1, 0};
  const auto copy = compact(g, outputs, free_xor, work);
  ASSERT_TRUE(copy);
  EXPECT_EQ(copy->estimated_cost, 1U);
  EXPECT_EQ(copy->outputs.at(0), sum);
  uint64_t visits = 0;
  Ledger ledger(g, free_xor, visits);
  ASSERT_TRUE(ledger.change(sum.id, 1, work));
  EXPECT_EQ(ledger.count(ab.id), 1U);
  EXPECT_EQ(ledger.cost, 1U);
}

TEST(Live_logic, TheLedgerFreesOnlyWhatNobodyElseReads) {
  Xag g;
  const auto a = g.input("a"), b = g.input("b"), c = g.input("c"), d = g.input("d");
  const auto ab = g.land(a, b), abc = g.land(ab, c), abd = g.land(ab, d);
  Budget work{1000};
  uint64_t visits = 0;
  Ledger ledger(g, price, visits);
  ASSERT_TRUE(ledger.change(abc.id, 1, work));
  ASSERT_TRUE(ledger.change(abd.id, 1, work));
  EXPECT_EQ(ledger.cost, 6U);
  EXPECT_EQ(ledger.count(ab.id), 2U);

  ledger.begin();
  ASSERT_TRUE(ledger.change(abc.id, -1, work));
  EXPECT_EQ(ledger.cost, 4U);  // `ab` stays for the other gate
  ASSERT_TRUE(ledger.change(abd.id, -1, work));
  EXPECT_EQ(ledger.cost, 0U);
  EXPECT_FALSE(ledger.change(abd.id, -1, work));
  ledger.rollback();
  EXPECT_EQ(ledger.cost, 6U);
  EXPECT_EQ(ledger.count(ab.id), 2U);
  EXPECT_EQ(ledger.count(a.id), 1U);

  Budget none{0};
  ledger.begin();
  EXPECT_FALSE(ledger.change(abc.id, -1, none));
  ledger.rollback();
  EXPECT_EQ(ledger.cost, 6U);
}
}  // namespace livehd::xag
