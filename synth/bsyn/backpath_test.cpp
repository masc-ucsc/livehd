// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backpath.hpp"

#include <limits>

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
  const auto found = select_path(windows, lib, work);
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
  const auto found = select_path(windows, *cells, work);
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
    for (const auto& plan : select_path(windows, lib, work, 4, nullptr, exchange, spare).plans) {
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
    const auto found = select_path(windows, lib, work);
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
  return select_path(windows, lib, work);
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
  const auto found = select_path(windows, lib, work);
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
  const auto found = select_path(windows, lib, work);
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
    const auto found = select_path(windows, lib, work);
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
  const auto found = select_path(windows, lib, work);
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
  const auto found = select_path(windows, lib, work);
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
}  // namespace
}  // namespace livehd::bsyn
