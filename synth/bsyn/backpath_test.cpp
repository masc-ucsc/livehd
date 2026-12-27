// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backpath.hpp"

#include <algorithm>
#include <deque>
#include <limits>
#include <numeric>
#include <random>

#include "backforms.hpp"
#include "gtest/gtest.h"
#include "test_library.hpp"

namespace livehd::bsyn {
namespace {
uint32_t named(const tmap::Match_library& lib, std::string_view name) {
  for (uint32_t id = 0; id < lib.size(); ++id) {
    if (lib.gate(id).name == name) {
      return id;
    }
  }
  throw std::runtime_error("no test cell");
}
// Every selection of this file runs twice: as in a design, and with a check that throws where a form passed over matters.
Path_selection select(std::span<const Path_window> windows, const tmap::Match_library& cells, xag::Budget& work, size_t limit = 4, Path_arcs* arcs = nullptr,
                      const Path_price& exchange = {}, float spare = 0) {
  auto again = work;
  const auto checked = select_path(windows, cells, again, limit, nullptr, exchange, spare, true);
  auto found = select_path(windows, cells, work, limit, arcs, exchange, spare);
  const auto same = [](const std::vector<Path_plan>& a, const std::vector<Path_plan>& b) {
    return std::ranges::equal(a, b, [](const Path_plan& x, const Path_plan& y) {
      return x.arrival == y.arrival && x.area == y.area
             && std::ranges::equal(x.choices, y.choices, [](const Path_choice& c, const Path_choice& d) { return c.window == d.window && c.steps == d.steps; });
    });
  };
  EXPECT_TRUE(same(found.plans, checked.plans));
  EXPECT_TRUE(same(found.singles, checked.singles));
  EXPECT_EQ(found.arrival, checked.arrival);
  EXPECT_EQ(found.candidates, checked.candidates);
  EXPECT_EQ(found.passed, checked.passed);
  EXPECT_EQ(found.thinned, checked.thinned);
  return found;
}
Pin_groups groups_of(uint64_t truth, unsigned pins) {
  synth::Cell_type type;
  type.inputs.resize(pins);
  type.truth = truth;
  return pin_groups(type);
}

// A strong inverter in front of a weak one that drives 40 fF. Swapping the two strengths keeps the area and is 105 ps
// faster, yet each half alone is refused: the first slows its stage, the second grows the path.
TEST(Backpath, StrengthMovesAlongThePathAtEqualArea) {
  const auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  const auto x1 = named(lib, "INVx1"), x2 = named(lib, "INVx2"), x4 = named(lib, "INVx4");
  std::vector<Path_window> windows(2);
  windows[0] = {.first = 0, .last = 0, .from = -1, .leaves = {{.slew = {5, 5}, .load = 4, .own = 4}}, .kept = {{x4, {0}}}, .retired = 4, .load = 1};
  windows[1] = {.first = 1, .last = 1, .from = 0, .leaves = {{.slew = {5, 5}, .load = 1, .own = 1}}, .kept = {{x1, {0}}}, .retired = 1, .load = 40};
  xag::Budget work{1000};
  const auto found = select(windows, lib, work);
  ASSERT_TRUE(found.complete);
  EXPECT_NEAR(found.arrival, 10 + 4 * 0.25f + 10 + 4 * 40, 0.01);  // x4 at 1 fF, x1 at 40 fF
  ASSERT_FALSE(found.plans.empty());
  const auto& best = found.plans.front();
  EXPECT_LE(best.area, 1e-9);
  // x2 then x4 uses one unit more than x4 then x1. With the area held, x1 then x4 is the fastest.
  ASSERT_EQ(best.choices.size(), 2u);
  EXPECT_EQ(best.choices[0].steps.front().gate, x1);
  EXPECT_EQ(best.choices[1].steps.front().gate, x4);
  EXPECT_NEAR(best.arrival, 10 + 4 * 4 + 10 + 1 * 40, 0.01);
  for (const auto& plan : found.plans) {
    EXPECT_LE(plan.area, 1e-9);
    EXPECT_LE(plan.arrival, found.arrival + 1e-3);
  }
  // The smallest plan that is no slower than the present cells gives area back.
  EXPECT_LT(found.plans.back().area, -1e-9);
  static_cast<void>(x2);
}

TEST(Backpath, OnlyLaunchedTransitionsContributeToTheNextStageSlew) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("Merge", 1, 1, {"A", "B"}, {10, 10}, 0, "A|B", 0, "positive_unate")
                                   + timed_cell("Sink", 1, 1, {"A"}, {1}, 0, "A", 0, "positive_unate"));
  auto timing = liberty::timing::parse(text);
  // One port only rises, the other only falls. Their unlaunched edges
  // would have had 60 ps slew. The sink's delay equals its input slew.
  for (auto& arc : timing.cells.at("Merge").pins.at("Y").arcs) {
    arc.slew[arc.related_pin == "A" ? 1 : 0]->values = {60, 60, 60, 60};
  }
  for (auto& table : timing.cells.at("Sink").pins.at("Y").arcs.front().delay) {
    table->values = {1, 1, 100, 100};
  }
  std::string why;
  const auto cells = tmap::Match_library::build(liberty::scan_comb_cells_text(text, tmap::kMaxGatePins), &timing, why);
  ASSERT_TRUE(cells) << why;
  constexpr float absent = -std::numeric_limits<float>::infinity();
  const Path_leaf a{
      .arrival = {0, absent},
        .load = 1, .own = 1
  };
  const Path_leaf b{
      .arrival = {absent, 0},
        .load = 1, .own = 1
  };
  const std::vector<Path_window> windows{
      {.leaves = {a, b}, .kept = {{named(*cells, "Merge"), {0, 1}}}, .retired = 1, .load = 1},
      {.first = 1, .last = 1, .from = 0, .leaves = {a}, .kept = {{named(*cells, "Sink"), {0}}}, .retired = 1, .load = 1}
  };
  xag::Budget work{1000};
  const auto found = select(windows, *cells, work);
  ASSERT_TRUE(found.complete);
  EXPECT_NEAR(found.arrival, 15, 0.01);
}

// Behind INVx4, INVx2 returns 2 area units for 10 ps and INVx1 3 units for 30 ps. At one unit per ps that pays only for a path
// with time to spare.
TEST(Backpath, TimeToSpareIsLostForNothing) {
  const auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  const auto x1 = named(lib, "INVx1"), x4 = named(lib, "INVx4");
  const auto areas = [&](uint32_t kept, const Path_price& exchange, float spare) {
    const std::vector<Path_window> windows{
        {.first = 0,
         .last = 0,
         .from = -1,
         .leaves = {{.slew = {5, 5}, .load = 4, .own = 4}},
         .kept = {{kept, {0}}},
         .retired = lib.gate(kept).area,
         .load = 10}
    };
    xag::Budget work{1000};
    std::vector<double> found;
    for (const auto& plan : select(windows, lib, work, 4, nullptr, exchange, spare).plans) {
      found.push_back(plan.area);
    }
    return found;
  };
  const Path_price one{1e6, 2e6, 2};  // of a design so large that no step changes it: one unit of area for each ps
  EXPECT_TRUE(areas(x4, one, 0).empty());
  EXPECT_EQ(areas(x4, one, 20), std::vector<double>{-2});
  EXPECT_EQ(areas(x4, one, 29), (std::vector<double>{-2, -3}));
  EXPECT_FALSE(areas(x1, one, 0).empty());  // faster for its area
  EXPECT_TRUE(areas(x1, one, 1).empty());   // which gains nothing here
}

// Area x delay^2 of 100 units and 100 ps. The first ps saved is worth two units and the tenth more, the first one lost two and
// the tenth less.
TEST(Backpath, ALargeStepHasItsOwnPrice) {
  const Path_price price{100, 100, 2};
  EXPECT_TRUE(price);
  EXPECT_FALSE(Path_price{});
  EXPECT_NEAR(price(0, 0), 0, 1e-9);
  EXPECT_LT(price(22, -10), 0);
  EXPECT_GT(price(24, -10), 0);
  EXPECT_LT(price(-18, 10), 0);
  EXPECT_GT(price(-17, 10), 0);
  EXPECT_NEAR(price(0, -200), -100, 1e-9);  // no delay left to save
}

// The output of these cells rises in 10 ps and falls in 30. Behind the slow edge of one, the next one switches with its fast
// one: two in a row take 40 ps, not 60.
TEST(Backpath, TheSlowEdgesOfTwoInvertingCellsAreNotOnOnePath) {
  using tmap::test::timed_cell;
  for (const double other : {50., 35.}) {
    SCOPED_TRACE(other);
    auto text = tmap::test::sized_library();
    text.insert(text.rfind('}'), timed_cell("NOR2", 1, 1, {"A", "B"}, {10, 10}, 0, "!(A|B)", 20, "negative_unate")
                                     + timed_cell("OA21N", 1, 1, {"A", "B", "C"}, {other, other, other}, 0, "(A|B)&!C"));
    const auto lib = tmap::test::timed_library_of(text);
    const auto nor2 = named(lib, "NOR2"), single = named(lib, "OA21N");
    const std::vector<std::vector<Step>> forms{{Step{single, {0, 1, 2}}}};
    const std::vector<std::vector<Step>> present{{Step{nor2, {0, 1}}}};
    Path_leaf now;
    now.slew = {5, 5};
    now.load = now.own = 1;
    auto early = now;
    early.arrival = {-100, -100};
    std::vector<Path_window> windows(3);
    for (unsigned stage = 0; stage < 2; ++stage) {
      auto& w = windows[stage];
      w.first = w.last = stage;
      w.from = static_cast<int>(stage) - 1;
      w.leaves = {now, early};
      w.kept = present[0];
      w.retired = w.load = 1;
    }
    auto& both = windows[2];  // one cell in place of the two
    both.last = 1;
    both.leaves = {now, early, early};
    both.forms = forms;
    both.retired = 2;
    both.load = 1;
    xag::Budget work{1000};
    const auto found = select(windows, lib, work);
    ASSERT_TRUE(found.complete);
    EXPECT_NEAR(found.arrival, 40, 0.01);
    // One cell instead of the two is smaller. It only takes part when it is no slower either.
    ASSERT_EQ(found.plans.empty(), other > 40);
    if (!found.plans.empty()) {
      EXPECT_NEAR(found.plans.front().arrival, other, 0.01);
      EXPECT_NEAR(found.plans.front().area, -1, 1e-9);
    }
  }
}

Path_selection two_stage_path(const tmap::Match_library& lib) {
  const Path_leaf input{
      .slew = {5, 5},
      .load = 1,
      .own = 1,
  };
  const std::vector<Path_window> windows{
      {.leaves = {input, input}, .kept = {{named(lib, "Original"), {0, 1}}}, .retired = 4, .load = 1},
      {.first = 1, .last = 1, .from = 0, .leaves = {input, input}, .kept = {{named(lib, "Reader"), {0, 1}}}, .retired = 1, .load = 1}
  };
  xag::Budget work{1000};
  return select(windows, lib, work);
}

TEST(Backpath, OppositeEdgeWinsDoNotDominateABalancedCell) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("FastRise", 1, 1, {"A", "B"}, {10, 10}, 0, "A|B", 30, "positive_unate")
                                   + timed_cell("FastFall", 2, 1, {"A", "B"}, {40, 40}, 0, "A|B", -30, "positive_unate")
                                   + timed_cell("Balanced", 3, 1, {"A", "B"}, {20, 20}, 0, "A|B", 0, "positive_unate")
                                   + timed_cell("Original", 4, 1, {"A", "B"}, {50, 50}, 0, "A|B", 0, "positive_unate")
                                   + timed_cell("Reader", 1, 1, {"A", "B"}, {5, 5}, 0, "A&B", 0, "positive_unate"));
  const auto lib = tmap::test::timed_library_of(text);
  const auto found = two_stage_path(lib);
  ASSERT_FALSE(found.plans.empty());
  // No single cheaper cell has both the 10 ps rise and the 10 ps fall.
  EXPECT_EQ(found.plans.front().arrival, 25);
  EXPECT_EQ(found.plans.front().choices.front().steps.front().gate, named(lib, "Balanced"));
}

TEST(Backpath, LowLoadSlewReachesTheNextStage) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("Constant", 1, 1, {"A", "B"}, {10, 10}, 0, "A|B") + timed_cell("Light", 2, 1, {"A", "B"}, {10, 10}, 0, "A|B")
                                   + timed_cell("Original", 4, 1, {"A", "B"}, {40, 40}, 0, "A|B") + timed_cell("Reader", 1, 1, {"A", "B"}, {1, 1}, 0, "A&B"));
  auto timing = liberty::timing::parse(text);
  // At 4 fF, Light has 9 ps slew versus Constant's 5 ps. At the reader's
  // actual 1 fF, Light has 3 ps slew. The reader delay equals its input slew.
  for (auto& arc : timing.cells.at("Light").pins.at("Y").arcs) {
    for (auto& table : arc.slew) {
      table.value().values = {1, 201, 1, 201};
    }
  }
  for (auto& arc : timing.cells.at("Reader").pins.at("Y").arcs) {
    for (auto& table : arc.delay) {
      table.value().values = {1, 1, 100, 100};
    }
  }
  std::string why;
  const auto built = tmap::Match_library::build(liberty::scan_comb_cells_text(text, tmap::kMaxGatePins), &timing, why);
  ASSERT_TRUE(built) << why;
  const auto& lib = *built;
  const auto found = two_stage_path(lib);
  ASSERT_FALSE(found.plans.empty());
  EXPECT_EQ(found.plans.front().arrival, 13);
  EXPECT_EQ(found.plans.front().choices.front().steps.front().gate, named(lib, "Light"));
}

TEST(Backpath, ReportsAnInterruptedSelectionWithoutAPartialPlan) {
  const auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  const auto x1 = named(lib, "INVx1"), x4 = named(lib, "INVx4");
  std::vector<Path_window> windows(2);
  windows[0] = {.first = 0, .last = 0, .from = -1, .leaves = {{.slew = {5, 5}, .load = 4, .own = 4}}, .kept = {{x4, {0}}}, .retired = 4, .load = 1};
  windows[1] = {.first = 1, .last = 1, .from = 0, .leaves = {{.slew = {5, 5}, .load = 1, .own = 1}}, .kept = {{x1, {0}}}, .retired = 1, .load = 40};
  xag::Budget work{1};  // one credit a window
  const auto found = select(windows, lib, work);
  EXPECT_FALSE(found.complete);
  EXPECT_TRUE(found.plans.empty());
}

// The second stage is a NAND2 whose late input sits on the slow pin. A swap of its pins alone is the whole gain.
TEST(Backpath, FormsCompeteWithThePresentCell) {
  const auto lib = tmap::test::timed_library_of(tmap::test::sized_library());
  const auto inv = named(lib, "INVx1"), nand = named(lib, "NAND2x1");
  const Cell_choices choices(lib);
  const auto forms = choices.forms(~(tmap::kVar[0] & tmap::kVar[1]), 2);
  ASSERT_FALSE(forms.empty());
  std::vector<Path_window> windows(2);
  windows[0] = {.first = 0, .last = 0, .from = -1, .leaves = {{.slew = {5, 5}, .load = 1, .own = 1}}, .kept = {{inv, {0}}}, .retired = 1, .load = 1};
  // Leaf 0 is early and off the path. Leaf 1 comes from the inverter and reads pin B, 20 ps slower than pin A.
  windows[1] = {
      .first = 1,
      .last = 1,
      .from = 1,
      .leaves = {{.arrival = {-100, -100}, .slew = {5, 5}, .load = 1, .own = 1}, {.slew = {5, 5}, .load = 1, .own = 1}},
      .forms = forms,
      .kept = {{nand, {0, 1}}},
      .retired = 2,
      .load = 1
  };
  xag::Budget work{100000};
  const auto found = select(windows, lib, work);
  ASSERT_TRUE(found.complete);
  ASSERT_FALSE(found.plans.empty());
  const auto& best = found.plans.front();
  EXPECT_NEAR(found.arrival - best.arrival, 20, 0.01);
  ASSERT_EQ(best.choices.size(), 1u);
  EXPECT_EQ(best.choices.front().window, 1u);
  EXPECT_EQ(best.choices.front().steps, (std::vector<Step>{
                                            {nand, {1, 0}}
  }));
}

// A NOR2 in front of an AOI21 on the same two operands competes with the library XOR. Which one wins is a matter
// of the load: nothing ranks the forms before it is known.
TEST(Backpath, OverlappingCellsCompeteWithNativeXorAtActualLoad) {
  auto text = tmap::test::sized_library();
  using tmap::test::timed_cell;
  text.insert(text.rfind('}'), timed_cell("NOR2", 1, 1, {"A", "B"}, {4, 4}, 1, "!(A|B)")
                                   + timed_cell("AOI21", 1, 1, {"A", "B", "C"}, {5, 5, 5}, 1, "!((A&B)|C)")
                                   + timed_cell("XOR2", 2, 1, {"A", "B"}, {5, 5}, 4, "A^B"));
  const auto lib = tmap::test::timed_library_of(text);
  const auto native = named(lib, "XOR2");
  const Cell_choices choices(lib);
  const auto forms = choices.forms(tmap::kVar[0] ^ tmap::kVar[1], 2);
  ASSERT_FALSE(forms.empty());
  for (const float load : {1.f, 10.f}) {
    SCOPED_TRACE(load);
    std::vector<Path_window> windows(1);
    windows[0] = {
        .first = 0,
        .last = 0,
        .from = -1,
        .leaves = {{.slew = {1, 1}, .load = 1, .own = 1}, {.slew = {1, 1}, .load = 1, .own = 1}},
        .forms = forms,
        .kept = {{native, {0, 1}}},
        .retired = 2,
        .load = load
    };
    xag::Budget work{1000};
    const auto found = select(windows, lib, work);
    ASSERT_TRUE(found.complete);
    if (load < 5) {
      EXPECT_NEAR(found.arrival, 9, 0.01);
      EXPECT_TRUE(found.plans.empty());  // 5 + 4 * 1 against 4 + 1 + 5 + 1
      continue;
    }
    ASSERT_FALSE(found.plans.empty());
    const auto& best = found.plans.front();
    ASSERT_EQ(best.choices.size(), 1u);
    ASSERT_EQ(best.choices.front().steps.size(), 2u);
    EXPECT_EQ(lib.gate(best.choices.front().steps.front().gate).name, "NOR2");
    EXPECT_EQ(lib.gate(best.choices.front().steps.back().gate).name, "AOI21");
    EXPECT_NEAR(best.arrival, 20, 0.01);
    EXPECT_NEAR(found.arrival, 45, 0.01);
    EXPECT_LE(best.area, 1e-9);
  }
}

// Pins the function cannot tell apart form a group: the two pins of each product of an AO22, not one of each.
TEST(Backpath, PinGroupsFollowTheFunction) {
  using tmap::kVar;
  const auto all = groups_of(kVar[0] & kVar[1] & kVar[2] & kVar[3], 4);
  EXPECT_EQ((std::array<uint8_t, 4>{all[0], all[1], all[2], all[3]}), (std::array<uint8_t, 4>{0, 0, 0, 0}));
  const auto ao22 = groups_of((kVar[0] & kVar[1]) | (kVar[2] & kVar[3]), 4);
  EXPECT_EQ((std::array<uint8_t, 4>{ao22[0], ao22[1], ao22[2], ao22[3]}), (std::array<uint8_t, 4>{0, 0, 2, 2}));
  const auto aoi21 = groups_of(~((kVar[0] & kVar[1]) | kVar[2]), 3);
  EXPECT_EQ((std::array<uint8_t, 3>{aoi21[0], aoi21[1], aoi21[2]}), (std::array<uint8_t, 3>{0, 0, 2}));
}

std::string wide_library() {
  auto text = tmap::test::sized_library();
  using tmap::test::timed_cell;
  text.insert(text.rfind('}'), timed_cell("AND2", 2, 1, {"A", "B"}, {20, 20}, 4, "A&B") + timed_cell("OR2", 2, 1, {"A", "B"}, {20, 20}, 4, "A|B")
                                   + timed_cell("AO21", 3, 1, {"A", "B", "C"}, {25, 25, 25}, 4, "(A&B)|C")
                                   + timed_cell("AO22", 4, 1, {"A", "B", "C", "D"}, {25, 25, 25, 25}, 4, "(A&B)|(C&D)"));
  return text;
}

// A function of four leaves names the wide cell and the pairs that make it, once per choice of which signals share
// a group of pins and never once per order inside a group.
TEST(Backpath, WideFormsListSignalsPerPinGroup) {
  const auto lib = tmap::test::timed_library_of(wide_library());
  const Cell_choices choices(lib);
  using tmap::kVar;
  const auto forms = choices.forms((kVar[0] & kVar[1]) | (kVar[2] & kVar[3]), 4);
  unsigned wide = 0, pairs = 0;
  for (const auto& form : forms) {
    if (form.size() == 1) {
      EXPECT_EQ(lib.gate(form.front().gate).name, "AO22");
      EXPECT_TRUE(form.front().inputs == (std::vector<unsigned>{0, 1, 2, 3}) || form.front().inputs == (std::vector<unsigned>{2, 3, 0, 1}));
      ++wide;
    } else {
      ASSERT_EQ(form.size(), 2u);
      EXPECT_EQ(lib.gate(form.front().gate).name, "AND2");
      EXPECT_EQ(lib.gate(form.back().gate).name, "AO21");
      EXPECT_EQ(form.back().inputs.back(), 4u);  // the cell in front, after the four leaves
      ++pairs;
    }
  }
  EXPECT_EQ(wide, 2u);                                       // either product on either pair of pins
  EXPECT_EQ(pairs, 2u);                                      // either product in front
  EXPECT_TRUE(choices.forms(kVar[0] & kVar[1], 4).empty());  // not a function of four leaves
}

// The order inside a group of pins is solved. The latest signal takes the fastest pin, and one order is priced, not six.
TEST(Backpath, TheLateSignalTakesTheFastPin) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("NAND3", 3, 1, {"A", "B", "C"}, {10, 30, 50}, 4, "!(A&B&C)"));
  const auto lib = tmap::test::timed_library_of(text);
  const auto nand3 = named(lib, "NAND3");
  const Cell_choices choices(lib);
  using tmap::kVar;
  const auto forms = choices.forms(~(kVar[0] & kVar[1] & kVar[2]), 3);
  ASSERT_EQ(forms.size(), 1u);
  std::vector<Path_window> windows(1);
  // Leaf 1 is the latest and reads the slowest pin; leaf 0 is the earliest and reads the fastest.
  windows[0] = {
      .first = 0,
      .last = 0,
      .from = -1,
      .leaves = {{.slew = {5, 5}, .load = 1, .own = 1},
                 {.arrival = {100, 100}, .slew = {5, 5}, .load = 1, .own = 1},
                 {.arrival = {50, 50}, .slew = {5, 5}, .load = 1, .own = 1}},
      .forms = forms,
      .kept = {{nand3, {0, 2, 1}}},
      .retired = 3,
      .load = 1
  };
  xag::Budget work{1000};
  const auto found = select(windows, lib, work);
  ASSERT_TRUE(found.complete);
  EXPECT_NEAR(found.arrival, 100 + 50 + 4, 0.01);
  ASSERT_FALSE(found.plans.empty());
  const auto& best = found.plans.front();
  ASSERT_EQ(best.choices.size(), 1u);
  EXPECT_EQ(best.choices.front().steps, (std::vector<Step>{
                                            {nand3, {1, 2, 0}}
  }));
  EXPECT_NEAR(best.arrival, 100 + 10 + 4, 0.01);
  EXPECT_LE(found.candidates, 2u);  // the present cell and the one order
}

// Two stages and the side cell of the second are one AO22 to a window that holds all three.
TEST(Backpath, AWindowWithItsSideCellTakesTheWideCell) {
  const auto lib = tmap::test::timed_library_of(wide_library());
  const auto and2 = named(lib, "AND2"), or2 = named(lib, "OR2");
  const Cell_choices choices(lib);
  using tmap::kVar;
  std::vector<Path_window> windows(3);
  windows[0] = {
      .first = 0,
      .last = 0,
      .from = -1,
      .leaves = {{.slew = {5, 5}, .load = 1, .own = 1}, {.slew = {5, 5}, .load = 1, .own = 1}},
      .kept = {{and2, {0, 1}}},
      .retired = 2,
      .load = 1
  };
  // The OR2 reads the path and the side AND2, which is as late as the path.
  windows[1] = {
      .first = 1,
      .last = 1,
      .from = 0,
      .leaves = {{.slew = {5, 5}, .load = 1, .own = 1}, {.arrival = {24, 24}, .slew = {5, 5}, .load = 1, .own = 1}},
      .kept = {{or2, {0, 1}}},
      .retired = 2,
      .load = 1
  };
  windows[2] = {
      .first = 0,
      .last = 1,
      .from = -1,
      .leaves = {{.slew = {5, 5}, .load = 1, .own = 1},
                 {.slew = {5, 5}, .load = 1, .own = 1},
                 {.slew = {5, 5}, .load = 1, .own = 1},
                 {.slew = {5, 5}, .load = 1, .own = 1}},
      .forms = choices.forms((kVar[0] & kVar[1]) | (kVar[2] & kVar[3]), 4),
      .retired = 6,
      .load = 1
  };
  xag::Budget work{1000};
  const auto found = select(windows, lib, work);
  ASSERT_TRUE(found.complete);
  EXPECT_NEAR(found.arrival, 24 + 24, 0.01);
  ASSERT_FALSE(found.plans.empty());
  const auto& best = found.plans.front();
  ASSERT_EQ(best.choices.size(), 1u);
  EXPECT_EQ(best.choices.front().window, 2u);
  ASSERT_EQ(best.choices.front().steps.size(), 1u);
  EXPECT_EQ(lib.gate(best.choices.front().steps.front().gate).name, "AO22");
  EXPECT_NEAR(best.arrival, 25 + 4, 0.01);
  EXPECT_LT(best.area, -1e-9);  // four units for six
}

// The table of pin A ends at 10 ps, where that of pin B goes on, and its transition grows ten times as fast as the one in front. A
// signal of 100 ps leaves the NAND2 with 1005 ps, far above anything in the tables.
TEST(Backpath, ATransitionBeyondTheTableOfOnePin) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AND2", 3, 1, {"A", "B"}, {30, 30}, 4, "A&B"));
  auto timing = liberty::timing::parse(text);
  for (auto& [name, cell] : timing.cells) {
    for (auto& arc : cell.pins.at("Y").arcs) {
      const bool steep = name.starts_with("NAND2") && arc.related_pin == "A";
      for (auto& table : arc.slew) {
        table->x = {0, steep ? 10. : 10000.};
        table->values = steep ? std::vector<double>{5, 5, 105, 105} : std::vector<double>{5, 5, 5, 5};
      }
      for (auto& table : arc.delay) {
        table->x = arc.slew[0]->x;
      }
    }
  }
  std::string why;
  const auto lib = tmap::Match_library::build(liberty::scan_comb_cells_text(text, tmap::kMaxGatePins), &timing, why);
  ASSERT_TRUE(lib) << why;
  const Cell_choices choices(*lib);
  const Path_leaf leaf{
      .slew = {100, 100},
        .load = 1, .own = 1
  };
  const std::vector<Path_window> windows{
      {.leaves = {leaf, leaf}, .forms = choices.forms(tmap::kVar[0] & tmap::kVar[1], 2), .kept = {{named(*lib, "AND2"), {0, 1}}}, .retired = 3, .load = 1}
  };
  xag::Budget work{1000};
  const auto found = select(windows, *lib, work);
  EXPECT_NEAR(found.arrival, 34, 0.01);
  EXPECT_GT(found.candidates, 1u);
}

// A transition without end is read in the last segment of a table, like any other one beyond it.
TEST(Backpath, ATransitionWithoutEnd) {
  const auto text = tmap::test::sized_library();
  auto timing = liberty::timing::parse(text);
  for (auto& [name, cell] : timing.cells) {
    for (auto& arc : cell.pins.at("Y").arcs) {
      for (auto* tables : {&arc.delay, &arc.slew}) {
        for (auto& table : *tables) {
          table->x = {1, 50, 100};
          table->y = {0, 100};
          table->values = {5, 105, 10, 110, 20, 120};
        }
      }
    }
  }
  std::string why;
  const auto lib = tmap::Match_library::build(liberty::scan_comb_cells_text(text, tmap::kMaxGatePins), &timing, why);
  ASSERT_TRUE(lib) << why;
  constexpr float inf = std::numeric_limits<float>::infinity();
  const std::vector<Path_window> windows{
      {.leaves = {{.slew = {inf, inf}, .load = 1, .own = 1}}, .kept = {{named(*lib, "INVx1"), {0}}}, .retired = 1, .load = 1}
  };
  xag::Budget work{1000};
  EXPECT_EQ(select(windows, *lib, work).arrival, inf);
}

// A number between the two, the same on every machine.
float draw(std::mt19937& random, float low, float high) { return low + (high - low) * static_cast<float>(random() % 4096) / 4096; }

// Cells of up to four inputs in three strengths, with random tables: they bend, and now and then a delay or a transition falls
// with the load or the transition in front. The pins of one group differ in capacitance, in delay and in where their tables end.
// With `close` every table has its own copy of one axis, a hair off the others. The segments between two copies are so short
// that a value far beyond them is as much rounding as slope.
tmap::Match_library uneven_library(std::mt19937& random, float uneven, bool close) {
  struct Kind {
    const char *name, *function, *sense;
    std::vector<std::string> pins;
  };
  static const std::vector<Kind> kinds{
      {  "INV",                "!A", "negative_unate",                {"A"}},
      {  "BUF",                 "A", "positive_unate",                {"A"}},
      {"NAND2",            "!(A&B)", "negative_unate",           {"A", "B"}},
      { "NOR2",            "!(A|B)", "negative_unate",           {"A", "B"}},
      { "AND2",               "A&B", "positive_unate",           {"A", "B"}},
      {  "OR2",               "A|B", "positive_unate",           {"A", "B"}},
      { "XOR2",               "A^B",               "",           {"A", "B"}},
      {"NAND3",          "!(A&B&C)", "negative_unate",      {"A", "B", "C"}},
      {"AOI21",        "!((A&B)|C)", "negative_unate",      {"A", "B", "C"}},
      { "AO21",           "(A&B)|C", "positive_unate",      {"A", "B", "C"}},
      { "MAJ3", "(A&B)|(A&C)|(B&C)", "positive_unate",      {"A", "B", "C"}},
      { "AO22",       "(A&B)|(C&D)", "positive_unate", {"A", "B", "C", "D"}},
      {"NAND4",        "!(A&B&C&D)", "negative_unate", {"A", "B", "C", "D"}},
  };
  auto text = tmap::test::sized_library();
  text.resize(text.find("  cell("));
  for (const auto& kind : kinds) {
    for (const unsigned size : {1u, 2u, 4u}) {
      text += tmap::test::timed_cell(kind.name + std::to_string(size), 1, 1, kind.pins, std::vector<double>(kind.pins.size(), 1), 1, kind.function, 0,
                                     kind.sense);
    }
  }
  text += "}\n";
  auto cells = liberty::scan_comb_cells_text(text, tmap::kMaxGatePins);
  auto timing = liberty::timing::parse(text);
  const auto axis = [&](float end) {
    std::vector<double> points;
    for (float at = draw(random, 0, end / 20); points.size() < 5; at += draw(random, end / 40, end / 3)) {
      points.push_back(at);
    }
    return points;
  };
  const float end = draw(random, 50, 250);
  auto slews = axis(end);
  const auto loads = axis(20);
  for (auto& slew : slews) {
    slew += 40;  // many transitions are in front of the tables
  }
  const auto copy = [&](std::vector<double> points) {
    for (auto& point : points) {
      point *= draw(random, 0.9999f, 1.0001f);
    }
    return points;
  };
  for (auto& cell : cells) {
    const auto size = static_cast<float>(cell.name.back() - '0');
    cell.area = cell.inputs.size() * (0.5f + 0.5f * size) + draw(random, 0, 0.3f);
    for (auto& cap : cell.input_capacitance_ff) {
      cap = size * draw(random, 1 - 2 * uneven, 1 + 2 * uneven);
    }
    const float delay = draw(random, 3, 6) * static_cast<float>(1 + cell.inputs.size());
    for (auto& arc : timing.cells.at(cell.name).pins.at("Y").arcs) {
      const float base = delay * draw(random, 1 - 2 * uneven, 1 + 2 * uneven);
      for (auto* tables : {&arc.delay, &arc.slew}) {
        for (auto& table : *tables) {
          table->x = close ? copy(slews) : axis(end * draw(random, 0.7f, 1.3f));
          table->y = close ? copy(loads) : axis(20 * size);
          table->values.clear();
          for (const auto slew : table->x) {
            for (const auto load : table->y) {
              table->values.push_back((base + 0.15 * slew + 6 * load / size) * draw(random, 1 - uneven, 1 + uneven));
            }
          }
        }
      }
    }
  }
  std::string why;
  auto library = tmap::Match_library::build(cells, &timing, why);
  if (!library) {
    throw std::runtime_error("test library: " + why);
  }
  return std::move(*library);
}

// A chain of cells, each on one pin of the next, and a window for every one, two or three of them in a row.
struct Chain {
  struct Cell {
    uint32_t gate;
    std::vector<unsigned> signals;  // per pin. A cell drives the signal of its number, the others come from beside the path.
  };
  std::vector<Cell> cells;
  std::vector<Path_leaf> signals;  // as the cells read them now
};
std::vector<Path_window> windows_of(const Chain& chain, const tmap::Match_library& lib, const Cell_choices& choices, Deep_forms& search,
                                    std::deque<std::vector<std::vector<Step>>>& found) {
  std::vector<Path_window> windows;
  const auto count = static_cast<unsigned>(chain.cells.size());
  for (unsigned last = 0; last < count; ++last) {
    for (unsigned first = last > 2 ? last - 2 : 0; first <= last; ++first) {
      Path_window w;
      w.first = first;
      w.last = last;
      std::vector<unsigned> leaves;
      for (unsigned i = first; i <= last; ++i) {
        const auto& cell = chain.cells[i];
        w.retired += lib.gate(cell.gate).area;
        for (unsigned pin = 0; pin < cell.signals.size(); ++pin) {
          const auto signal = cell.signals[pin];
          if (signal >= first && signal < i) {
            continue;  // inside the window
          }
          auto at = std::ranges::find(leaves, signal);
          if (at == leaves.end()) {
            leaves.push_back(signal);
            w.leaves.push_back(chain.signals[signal]);
            at = leaves.end() - 1;
          }
          w.leaves[static_cast<size_t>(at - leaves.begin())].own += lib.gate(cell.gate).cap[pin];
          if (first && signal == first - 1) {
            w.from = static_cast<int>(at - leaves.begin());
          }
        }
      }
      if (leaves.size() > 7) {
        continue;
      }
      w.load = chain.signals[last].load;
      const auto n = static_cast<unsigned>(leaves.size());
      std::vector<uint64_t> words(std::max(1u, (1u << n) / 64));
      for (unsigned row = 0; row < 64 * words.size(); ++row) {
        std::vector<unsigned> value(chain.signals.size());
        for (unsigned i = 0; i < n; ++i) {
          value[leaves[i]] = row >> i & 1;
        }
        for (unsigned i = first; i <= last; ++i) {
          unsigned in = 0;
          for (unsigned pin = 0; pin < chain.cells[i].signals.size(); ++pin) {
            in |= value[chain.cells[i].signals[pin]] << pin;
          }
          value[i] = lib.gate(chain.cells[i].gate).truth >> in & 1;
        }
        words[row / 64] |= uint64_t{value[last]} << row % 64;
      }
      std::vector<unsigned> order(n);
      std::iota(order.begin(), order.end(), 0u);
      std::ranges::stable_sort(order, {}, [&](unsigned leaf) { return std::max(w.leaves[leaf].arrival[0], w.leaves[leaf].arrival[1]); });
      auto& forms = found.emplace_back(search.forms(words[0], std::span(words).subspan(1), order, w.load));
      if (n <= tmap::kMaxLeaves) {
        const auto small = choices.forms(words[0], n);
        forms.insert(forms.end(), small.begin(), small.end());
      }
      w.forms = forms;
      if (first == last) {
        std::vector<unsigned> inputs;
        for (const auto signal : chain.cells[last].signals) {
          inputs.push_back(static_cast<unsigned>(std::ranges::find(leaves, signal) - leaves.begin()));
        }
        w.kept = {
            {chain.cells[last].gate, inputs}
        };
      }
      windows.push_back(std::move(w));
    }
  }
  return windows;
}

// Carry chains, sums of three and chains of random cells, with signals that are read again further on and edges that never come.
// Most forms lose on their bound. select() prices those as well, and fails where one of them would have mattered.
TEST(Backpath, FormsPassedOverNeverMatter) {
  constexpr float absent = -std::numeric_limits<float>::infinity();
  std::mt19937 random(11);
  uint64_t passed = 0, priced = 0, plans = 0;
  for (unsigned trial = 0; trial < 26; ++trial) {
    SCOPED_TRACE(trial);
    const bool close = trial >= 24;
    const auto lib = uneven_library(random, close ? 0.f : std::array{0.f, 0.01f, 0.03f, 0.08f}[trial / 2 % 4], close);
    const Cell_choices choices(lib);
    Deep_forms search(choices, lib, 9, true);
    const auto arcs = path_arcs(lib);
    static const std::vector<std::vector<std::string>> arithmetic{
        { "MAJ3",  "MAJ3",  "MAJ3",  "MAJ3", "XOR2"},
        { "XOR2",  "AO21",  "AO21",  "AO22", "XOR2"},
        {"NAND2", "NAND3", "NAND2", "AOI21",  "INV"}
    };
    const auto cell = [&](const std::string& name) { return named(lib, name + std::string(1, "124"[random() % 3])); };
    Chain chain;
    for (unsigned i = 0; i < 5; ++i) {
      uint32_t gate = 0;
      if (trial % 2) {
        gate = cell(arithmetic[trial / 2 % arithmetic.size()][i]);
      } else {
        do {
          gate = static_cast<uint32_t>(random() % lib.size());
        } while (lib.gate(gate).pins < 2 && random() % 4);
      }
      chain.cells.push_back({gate, {}});
    }
    chain.signals.resize(chain.cells.size());
    for (unsigned i = 0; i < chain.cells.size(); ++i) {
      auto& [gate, signals] = chain.cells[i];
      const unsigned on_path = i ? static_cast<unsigned>(random() % lib.gate(gate).pins) : tmap::kMaxGatePins;
      for (unsigned pin = 0; pin < lib.gate(gate).pins; ++pin) {
        const auto beside = static_cast<unsigned>(chain.signals.size() - chain.cells.size());
        auto signal = static_cast<unsigned>(chain.signals.size());
        if (pin == on_path) {
          signal = i - 1;
        } else if (const auto again = static_cast<unsigned>(chain.cells.size() + random() % (beside + 3));
                   again < chain.signals.size() && !std::ranges::contains(signals, again)) {
          signal = again;
        } else {
          chain.signals.emplace_back();
        }
        signals.push_back(signal);
      }
    }
    const bool one_edge = trial % 4 == 1;  // of most signals
    for (unsigned i = 0; i < chain.signals.size(); ++i) {
      auto& leaf = chain.signals[i];
      const float at = draw(random, -20, 150);
      leaf.arrival = {at, at + draw(random, -15, 15)};
      if (i >= chain.cells.size() && random() % 8 < (one_edge ? 7 : 1)) {
        leaf.arrival[one_edge ? 0 : random() % 2] = absent;
      }
      leaf.slew = {draw(random, 2, 60), draw(random, 2, 60)};
      leaf.wire = draw(random, 0, 3);
      leaf.slope = draw(random, 0, 8);
      leaf.room = random() % 6 ? ~0u : 1;
      leaf.load = draw(random, 0, 12);
      for (const auto& reader : chain.cells) {
        for (unsigned pin = 0; pin < reader.signals.size(); ++pin) {
          leaf.load += reader.signals[pin] == i ? lib.gate(reader.gate).cap[pin] : 0;
        }
      }
    }
    std::deque<std::vector<std::vector<Step>>> forms;
    const auto windows = windows_of(chain, lib, choices, search, forms);
    const Path_price price{draw(random, 20, 200), draw(random, 100, 300), 2};
    for (const auto& exchange : {Path_price{}, price}) {
      const float spare = random() % 3 ? 0 : 10;
      xag::Budget work{1000};
      const auto found = select(windows, lib, work, 4, arcs.get(), exchange, spare);
      ASSERT_TRUE(found.complete);
      passed += found.passed;
      priced += found.candidates;
      plans += found.plans.size();
    }
  }
  EXPECT_GT(passed, priced / 5);
  EXPECT_GT(plans, 24u);
}
}  // namespace
}  // namespace livehd::bsyn
