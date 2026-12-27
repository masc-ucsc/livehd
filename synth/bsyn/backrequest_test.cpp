// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backrequest.hpp"

#include <algorithm>
#include <functional>
#include <limits>
#include <numeric>
#include <random>
#include <ranges>
#include <set>

#include "backforms.hpp"
#include "gtest/gtest.h"
#include "pass/tmap/test_library.hpp"
#include "truth.hpp"

namespace livehd::bsyn {
namespace {
TEST(Backrequest, LatePinAndDeadlines) {
  auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  Request r{
      2, {{tmap::kVar[0], 1, 1, 2}, {tmap::kVar[1], 60, 1, 1}},
       ~(tmap::kVar[0] & tmap::kVar[1]), 100, 1, 1, false
  };
  xag::Budget work{100000};
  auto plans = solve(r, lib, work, 6);
  ASSERT_FALSE(plans.empty());
  const auto& p = plans.front();
  ASSERT_EQ(p.steps.size(), 1u);
  EXPECT_EQ(p.steps.front().inputs, (std::vector<unsigned>{1, 0}));
  EXPECT_NEAR(p.deadlines[1], 87, 0.01);
  EXPECT_NEAR(p.arrival, 73, 0.01);
  auto bad = p;
  bad.steps[0].inputs[0] = 0;
  EXPECT_FALSE(verify(r, lib, bad));
}

// The rows of a function of the nine leaves given as bits.
template <typename F>
std::vector<uint64_t> table_of(unsigned leaves, const F& f) {
  std::vector<uint64_t> words(std::max(1u, (1u << leaves) / 64));
  for (unsigned row = 0; row < 64 * words.size(); ++row) {
    words[row / 64] |= uint64_t(f(row & ((1u << leaves) - 1))) << (row % 64);
  }
  return words;
}
std::vector<std::vector<Step>> deep(const tmap::Match_library& lib, unsigned leaves, const std::vector<uint64_t>& words, unsigned gates = 9,
                                    double below = std::numeric_limits<double>::infinity(), float load = 0) {
  const Cell_choices choices(lib);
  Deep_forms search(choices, lib, gates, true);  // with a check of the price of every split
  std::vector<unsigned> order(leaves);
  std::iota(order.begin(), order.end(), 0u);
  const auto forms = search.forms(words[0], std::span(words).subspan(1), order, load, below);
  Request r{
      .variables = leaves, .available = std::vector<Value>(leaves), .truth = words[0], .late = 0, .high = {words.begin() + 1, words.end()}
  };
  for (unsigned i = 0; i < leaves && i < tmap::kMaxLeaves; ++i) {
    r.available[i].truth = tmap::kVar[i];
  }
  for (const auto& form : forms) {
    EXPECT_LE(form.size(), gates);
    EXPECT_TRUE(verify(r, lib, {.steps = form, .output = leaves + static_cast<unsigned>(form.size()) - 1}));
  }
  return forms;
}
std::string wide_library() {
  return "library(wide) {\n" + tmap::test::cell("INV", 1, {"A"}, "!A") + tmap::test::cell("NAND2", 2, {"A", "B"}, "!(A&B)")
         + tmap::test::cell("NOR2", 2, {"A", "B"}, "!(A|B)") + tmap::test::cell("XOR2", 4, {"A", "B"}, "A^B")
         + tmap::test::cell("MUX2", 5, {"A", "B", "S"}, "(S&B)|(!S&A)")
         + tmap::test::cell("AOI332", 5, {"A", "B", "C", "D", "E", "F", "G", "H"}, "!((A&B&C)|(D&E&F)|(G&H))")
         + tmap::test::cell("AOI333", 6, {"A", "B", "C", "D", "E", "F", "G", "H", "I"}, "!((A&B&C)|(D&E&F)|(G&H&I))") + "}\n";
}

TEST(Deep_forms, WideCellAloneAndBehindAGate) {
  const auto lib = tmap::test::library_of(wide_library());
  const auto bit = [](unsigned row, unsigned i) { return (row >> i & 1) != 0; };
  const auto uses = [&](const std::vector<Step>& form, std::string_view name) {
    return std::ranges::any_of(form, [&](const Step& s) { return lib.gate(s.gate).name == name; });
  };
  const auto alone = deep(lib, 9, table_of(9, [&](unsigned r) { return !((r & 7) == 7 || (r >> 3 & 7) == 7 || (r >> 6 & 7) == 7); }));
  EXPECT_TRUE(std::ranges::any_of(alone, [&](const auto& f) { return f.size() == 1 && uses(f, "AOI333"); }));
  // A NAND2 on one pin of an eight-input cell: nine leaves, two gates.
  const auto behind = deep(
      lib, 9, table_of(9, [&](unsigned r) { return !((!(bit(r, 0) && bit(r, 8)) && bit(r, 1) && bit(r, 2)) || (r >> 3 & 7) == 7 || (r >> 6 & 3) == 3); }));
  EXPECT_TRUE(std::ranges::any_of(behind, [&](const auto& f) { return f.size() == 2 && uses(f, "AOI332") && uses(f, "NAND2"); }));
}

TEST(Deep_forms, OneStrengthStandsForAll) {
  const auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  bool ladder = false;
  for (uint32_t id = 0; id < lib.size(); ++id) {
    ladder |= lib.sizes(id).size() > 1;
  }
  ASSERT_TRUE(ladder);
  const auto forms = deep(lib, 3, table_of(3, [](unsigned r) { return r != 7; }));
  ASSERT_FALSE(forms.empty());
  for (const auto& form : forms) {
    for (const auto& step : form) {
      EXPECT_EQ(lib.sizes(step.gate).front(), step.gate) << lib.gate(step.gate).name;
    }
    EXPECT_EQ(std::ranges::count(forms, form), 1);
  }
}

TEST(Deep_forms, TheOutputCellIsJudgedAtItsLoad) {
  // One AO21 is the best cell in front of two pins. A large load it drives slower than an AOI21 and a strong inverter do.
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AO21", 3, 1, {"A", "B", "C"}, {12, 12, 12}, 4, "(A&B)|C")
                                   + tmap::test::timed_cell("AOI21", 2, 1, {"A", "B", "C"}, {8, 8, 8}, 4, "!((A&B)|C)"));
  const auto lib = tmap::test::timed_library_of(text);
  const auto pair_at = [&](float load) {
    const auto forms = deep(lib, 3, table_of(3, [](unsigned r) { return (r & 3) == 3 || (r & 4) != 0; }), 9, std::numeric_limits<double>::infinity(), load);
    return std::ranges::any_of(forms, [&](const auto& f) { return f.size() == 2 && lib.gate(f[0].gate).name == "AOI21" && lib.gate(f[1].gate).pins == 1; });
  };
  EXPECT_FALSE(pair_at(0));
  EXPECT_FALSE(pair_at(lib.price_load_ff()));
  EXPECT_TRUE(pair_at(40));
}

TEST(Deep_forms, EqualAreaMatchStillOffersInvertedInputs) {
  // The match index prefers the faster NAND, while the strength list keeps library order on an area tie.
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("FastNand", 2, 1, {"A", "B"}, {5, 5}, 1, "!(A&B)"));
  const auto lib = tmap::test::timed_library_of(text);
  const auto forms = deep(lib, 2, table_of(2, [](unsigned r) { return r != 0; }), 3);
  ASSERT_FALSE(forms.empty());  // OR(a,b) = NAND(!a,!b)
  EXPECT_EQ(forms.front().size(), 3u);
}

TEST(Deep_forms, FormsComputeTheFunctionWithinTheGates) {
  const auto lib = tmap::test::library_of(wide_library());
  std::mt19937 random(7);
  for (unsigned trial = 0; trial < 120; ++trial) {
    // Gates over signals drawn from a pool. Read once, the function always comes apart. With a leaf read again there
    // may be no form, and those listed still have to be right.
    const bool once = trial % 2 == 0;
    const unsigned leaves = once ? 2 + trial / 2 % 5 : 3 + trial / 2 % 7;
    std::vector<unsigned> pool(leaves);
    std::iota(pool.begin(), pool.end(), 0u);
    if (!once) {
      pool.push_back(random() % leaves);
    }
    std::vector<std::array<unsigned, 3>> ops;
    while (pool.size() > 1) {
      std::array<unsigned, 3> op{static_cast<unsigned>(random() % 3)};
      for (unsigned i = 1; i < 3; ++i) {
        const auto at = pool.begin() + static_cast<ptrdiff_t>(random() % pool.size());
        op[i] = *at;
        pool.erase(at);
      }
      pool.push_back(leaves + static_cast<unsigned>(ops.size()));
      ops.push_back(op);
    }
    const auto words = table_of(leaves, [&](unsigned row) {
      unsigned last = 0, next = leaves;
      for (const auto& [op, a, b] : ops) {
        const unsigned x = row >> a & 1, y = row >> b & 1;
        last = op == 0 ? !(x & y) : op == 1 ? !(x | y) : x ^ y;
        row |= last << next++;
      }
      return last;
    });
    const auto forms = deep(lib, leaves, words, once ? 9 : 2 + trial % 8);
    if (once) {
      EXPECT_FALSE(forms.empty()) << trial;
      // Under an area bound: the smaller forms alone, down to the smallest one.
      const auto area = [&](const auto& form) {
        return std::transform_reduce(form.begin(), form.end(), 0.0, std::plus{}, [&](const Step& step) { return lib.gate(step.gate).area; });
      };
      std::set<double> areas;
      std::ranges::transform(forms, std::inserter(areas, areas.end()), area);
      for (const auto below : {*areas.begin(), *areas.rbegin(), *areas.rbegin() + 1}) {
        const auto smaller = deep(lib, leaves, words, 9, below);
        EXPECT_EQ(smaller.empty(), below == *areas.begin()) << trial;
        EXPECT_TRUE(std::ranges::all_of(smaller, [&](const auto& form) { return area(form) < below; })) << trial;
        EXPECT_TRUE(smaller.empty() || std::ranges::min(smaller | std::views::transform(area)) == *areas.begin()) << trial;
      }
    }
  }
}

TEST(Backrequest, ReuseAndDecompose) {
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  auto x = tmap::kVar[0], a = tmap::kVar[1], b = tmap::kVar[2], c = tmap::kVar[3];
  Request r{
      4, {{x, 50, 1, 0}, {a, 1, 1, 0}, {b, 2, 1, 0}, {c, 2, 1, 0}, {a ^ b, 3, 1, 0}},
       (x & (a ^ b)) | (~x & (a & c)), 55, 1, 0, true
  };
  xag::Budget work{1000000}, again{1000000}, none{0};
  auto plans = solve(r, lib, work, 6);
  ASSERT_FALSE(plans.empty());
  EXPECT_EQ(plans, solve(r, lib, again, 6));
  EXPECT_TRUE(solve(r, lib, none, 6).empty());
  EXPECT_EQ(plans.front().steps.size(), 2u);
  EXPECT_TRUE(std::isfinite(plans.front().deadlines[4]));
  EXPECT_EQ(plans.front().arrival, 51);
}

TEST(Backrequest, SelectOnATiedPinPair) {
  auto lib = tmap::test::library_of(tmap::test::compound_library());
  auto s = tmap::kVar[0], a = tmap::kVar[1], b = tmap::kVar[2], c = tmap::kVar[3], d = tmap::kVar[4], t = tmap::kVar[5];
  // No mux cell: the AO22 reads the select and one shared complement.
  Request r{
      3, {{s, 1, 1, 0}, {a, 1, 1, 0}, {b, 1, 1, 0}},
       (s & a) | (~s & b), 100, 1, 0, false
  };
  xag::Budget work{1000000};
  auto plans = solve(r, lib, work, 6);
  ASSERT_FALSE(plans.empty());
  const auto& p = plans.front();
  ASSERT_EQ(p.steps.size(), 2u);
  EXPECT_EQ(p.steps.front().gate, lib.inverter());
  EXPECT_EQ(lib.gate(p.steps.back().gate).name, "AO22");
  EXPECT_EQ(std::ranges::count(p.steps.back().inputs, 0u), 1);
  EXPECT_EQ(std::ranges::count(p.steps.back().inputs, 3u), 1);
  // A 4:1 select with no late operand: both arms in parallel, then one cell, with one complement per select.
  Request wide{
      6,
      {{s, 1, 1, 0}, {a, 1, 1, 0}, {b, 1, 1, 0}, {c, 1, 1, 0}, {d, 1, 1, 0}, {t, 1, 1, 0}},
      (t & ((s & a) | (~s & b))) | (~t & ((s & c) | (~s & d))),
      100,
      1,
      0,
      false
  };
  xag::Budget more{4000000};
  plans = solve(wide, lib, more, 6);
  ASSERT_FALSE(plans.empty());
  const auto best = std::ranges::min_element(plans, {}, [](const Plan& plan) { return plan.steps.size(); });
  EXPECT_EQ(best->steps.size(), 5u);  // three select cells and the two complements
}

TEST(Backrequest, GroupedCutChecksEveryWord) {
  auto text = tmap::test::nand_library();
  text.insert(text.rfind('}'), tmap::test::cell("AO333", 2, {"A", "B", "C", "D", "E", "F", "G", "H", "I"}, "(A&B&C)|(D&E&F)|(G&H&I)"));
  auto lib = tmap::test::library_of(text);
  Request r{};
  r.variables = 9;
  r.high.resize(7);
  for (unsigned i = 0; i < 9; ++i) {
    r.available.push_back({i < 6 ? tmap::kVar[i] : 0, 1, 1, 0});
  }
  for (unsigned x = 0; x < 512; ++x) {
    if ((x & 73) == 73 || (x & 146) == 146 || (x & 292) == 36) {
      (x < 64 ? r.truth : r.high[x / 64 - 1]) |= uint64_t{1} << (x % 64);
    }
  }
  xag::Budget work{100000};
  auto plans = solve(r, lib, work, 6);
  ASSERT_FALSE(plans.empty());
  EXPECT_EQ(plans.front().steps.size(), 2u);
  for (auto& w : r.high) {
    w ^= 1;
    EXPECT_FALSE(verify(r, lib, plans.front()));
    w ^= 1;
  }
  r.high.pop_back();
  EXPECT_TRUE(solve(r, lib, work, 6).empty());
}
TEST(Backrequest, JointPhysicalBinding) {
  const std::string pins = "pin(a){direction: input;}pin(b){direction: input;}";
  const std::string text="library(foo){cell(HA){area:1;"+pins+
    "pin(S){direction: output; function:\"a^b\";}pin(C){direction: output; function:\"a&b\";}}"
    "cell(FA){area:1;"+pins+"pin(c){direction:input;}pin(S){direction:output;function:\"a^b^c\";}"
    "pin(C){direction:output;function:\"(a&b)|(a&c)|(b&c)\";}}"
    "cell(P){area:2;"+pins+"pin(X){direction:output;function:\"!(a&b)\";}pin(Y){direction:output;function:\"!(a|b)\";}}"
    "cell(skip){area:1;dont_use:true;"+pins+"pin(X){direction:output;function:\"a&b\";}pin(Y){direction:output;function:\"a|b\";}}}";
  auto pairs = tmap::paired_cells(text, nullptr, true);
  ASSERT_EQ(pairs.size(), 3u);
  xag::Budget work{1000000};
  auto a = tmap::kVar[0], b = tmap::kVar[1], c = tmap::kVar[2];
  // The bindings with the fewest inverters, and how many those are.
  const auto fewest = [&](const auto& pair, std::array<uint64_t, 2> functions, unsigned leaves) {
    auto found = bind_pair(pair, functions, leaves, work);
    const auto least = found.empty() ? 0 : std::ranges::min_element(found, {}, &Pair_binding::inverters)->inverters();
    std::erase_if(found, [&](const auto& binding) { return binding.inverters() != least; });
    return std::pair{found, least};
  };
  const auto majority = [](uint64_t x, uint64_t y, uint64_t z) { return (x & y) | (y & z) | (x & z); };
  EXPECT_EQ(fewest(pairs[0], {a & b, a ^ b}, 2).first.size(), 2u);
  EXPECT_EQ(fewest(pairs[1], {a ^ b ^ c, majority(a, b, c)}, 3).first.size(), 6u);
  EXPECT_TRUE(bind_pair(pairs[1], {a ^ b ^ c, a & b}, 3, work).empty());
  EXPECT_EQ(fewest(pairs[2], {~(a & b), ~(a | b)}, 2).first.size(), 2u);
  // A complemented lane is a binding too, and says which lane needs the inverter.
  const auto [flipped, one] = fewest(pairs[1], {a ^ b ^ c, ~majority(a, b, c)}, 3);
  ASSERT_EQ(flipped.size(), 6u);
  EXPECT_EQ(one, 1u);
  for (const auto& binding : flipped) {
    EXPECT_EQ(binding.flipped, 1U << (1 - binding.first));
  }
  // So is a complemented leaf, as in a difference. The binding says which pin needs the inverter.
  const auto [difference, single] = fewest(pairs[1], {~(a ^ b ^ c), majority(a, ~b, c)}, 3);
  ASSERT_EQ(difference.size(), 6u);
  EXPECT_EQ(single, 1u);
  for (const auto& binding : difference) {
    EXPECT_EQ(binding.flipped, 0u);
    EXPECT_EQ(binding.inputs[std::countr_zero(binding.negated)], 1u);
  }
}
}  // namespace
}  // namespace livehd::bsyn
