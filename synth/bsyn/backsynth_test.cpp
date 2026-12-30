// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backsynth.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <set>

#include "backedit.hpp"
#include "backtrial.hpp"
#include "cell.hpp"
#include "finished.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/tmap/test_library.hpp"

namespace livehd::bsyn {
namespace {
namespace gu = graph_util;

TEST(Backsynth, ArithmeticTrialFollowsTheCurrentCriticalRegions) {
  synth::Backsynth_seeds seeds;
  seeds.places["joined"] = {.definition = "top", .color = 3};
  seeds.places["barrel"] = {.definition = "top", .color = 7};
  seeds.places["next"] = {.definition = "child", .color = 3};
  auto rest = std::make_shared<synth::Cone_plan>();
  rest->groups.push_back({
      .definition = "top", .colors = {2, 3}
  });
  synth::Cone_plan paths;
  paths.rest = rest;
  paths.regions["joined"].prefix = true;
  paths.regions["barrel"].reverse = true;
  paths.regions["absent"].prefix = true;
  using Colors = std::set<std::pair<std::string, int>>;
  EXPECT_EQ(Cover_search::arithmetic_colors(paths, seeds), (Colors{
                                                               {"top", 2},
                                                               {"top", 3}
  }));
  paths.regions.erase("joined");
  paths.regions["next"].prefix = true;
  EXPECT_EQ(Cover_search::arithmetic_colors(paths, seeds), (Colors{
                                                               {"child", 3}
  }));
}

TEST(Backsynth, CompareWholeDesignDelayAndArea) {
  Score base{}, smaller{};
  Options opts;
  EXPECT_EQ(opts.delay_exponent, 2.);
  base.area = 100;
  smaller.area = 95;
  base.worst = -99;
  smaller.worst = -103;
  for (double exponent : {0., 1., 2., std::numeric_limits<double>::infinity()}) {
    opts.delay_exponent = exponent;
    EXPECT_EQ(prefer_cover(smaller, base, 1, opts), exponent <= 1);
    EXPECT_EQ(prefer_cover(base, smaller, 1, opts), exponent > 1);
  }
  opts.delay_exponent = -1;
  opts.match_window_percent = 10;
  smaller.area = 80;
  EXPECT_TRUE(prefer_cover(smaller, base, 1, opts));
  EXPECT_FALSE(prefer_cover(smaller, base, 0, opts));
  smaller.worst = -105;
  EXPECT_FALSE(prefer_cover(smaller, base, 1, opts));
  base.worst = 1;
  EXPECT_FALSE(prefer_cover(smaller, base, 1000, opts));
  smaller.worst = 0;
  EXPECT_TRUE(prefer_cover(smaller, base, 1000, opts));
  // Slack past the constraint has no value. Only timing-first ranking still reads it.
  Options closed;
  base.worst = 400;
  smaller.worst = 10;
  for (double exponent : {0., 1., 2., std::numeric_limits<double>::infinity()}) {
    closed.delay_exponent = exponent;
    EXPECT_EQ(prefer_cover(smaller, base, 1000, closed), std::isfinite(exponent));
    EXPECT_EQ(prefer_cover(base, smaller, 1000, closed), !std::isfinite(exponent));
  }
}

TEST(Backsynth, SplitTargetsStillPriceTheDelayOfTheLimitingCheck) {
  Score base{};
  base.area = 100;
  base.worst = -50;
  base.endpoints["slow"] = {-30, 0, {}, {}, 1200};
  base.endpoints["fast"] = {-50, 0, {}, {}, 400};
  EXPECT_EQ(base.limiting_budget(), 400);
  auto rival = base;
  rival.area = 105;
  rival.worst = -48;
  EXPECT_FALSE(prefer_cover(rival, base, 0, {}));
  rival.worst = -35;
  EXPECT_TRUE(prefer_cover(rival, base, 0, {}));
}

TEST(Backsynth, ACoverPaysForTheBuffersThatRepairItsWeakGates) {
  Score base{}, smaller{};
  base.area = 100;
  smaller.area = 95;
  for (const float worst : {10.f, -10.f}) {
    base.worst = smaller.worst = worst;
    base.total = smaller.total = std::min(worst, 0.f);
    for (const double repair : {0., 4., 6.}) {
      smaller.repair_area = repair;
      EXPECT_EQ(prefer_cover(smaller, base, 1000, {}), repair < 5);
      EXPECT_EQ(accept(base, base, smaller, base, base, {}), repair < 5);
    }
  }
}

// How many pins it takes to cut the loops of a design varies with its netlist. A loop more is new, but for one of hundreds.
TEST(Backsynth, AFewLoopCutsMoreAreNotALossOfCoverage) {
  Score base{}, next{};
  base.area = 100;
  next.area = 95;
  base.worst = next.worst = -10;
  base.total = next.total = -10;
  for (const auto& [before, after, loops_before, loops_after, fine] : {
           std::tuple{  0U,   0U,   0U,   0U,  true},
           std::tuple{  0U,   1U,   0U,   1U, false},
           std::tuple{ 50U,  51U,  40U,  41U, false},
           std::tuple{ 16U,  17U,   2U,   2U,  true},
           std::tuple{747U, 748U, 700U, 701U,  true},
           std::tuple{747U, 760U, 700U, 712U, false}
  }) {
    base.cuts = before;
    next.cuts = after;
    base.loops = loops_before;
    next.loops = loops_after;
    std::string reason;
    EXPECT_EQ(accept(base, base, next, base, base, {}, &reason), fine) << before << " -> " << after;
    EXPECT_EQ(reason.contains("cuts"), !fine) << reason;
  }
}

TEST(Backsynth, CellRoundsTradeAreaAndDelay) {
  Options opts;
  opts.trade_period = 100;
  opts.cell_trade = false;
  EXPECT_FALSE(trade_pays(-10, -10, 100, -5, -5, 100.1, opts));
  opts.cell_trade = true;
  EXPECT_TRUE(trade_pays(-10, -10, 100, -5, -5, 100.1, opts));
  opts.trade_period = 0;  // no single period to weigh the delay with
  EXPECT_FALSE(trade_pays(-10, -10, 100, -5, -5, 100.1, opts));
  opts.trade_period = 100;
  EXPECT_TRUE(trade_pays(-10, -10, 100, -5, -5, 101, opts));
  EXPECT_FALSE(trade_pays(-10, -10, 100, -9.9f, -9.9f, 110, opts));
  EXPECT_FALSE(trade_pays(-10, -10, 100, -11, -11, 50, opts));  // a failing design gives no slack away
  EXPECT_FALSE(trade_pays(-10, -20, 100, -9, -21, 90, opts));
  EXPECT_TRUE(trade_pays(20, 0, 100, 15, 0, 80, opts));  // a passing one may, down to the constraint
  EXPECT_FALSE(trade_pays(20, 0, 100, -1, -1, 10, opts));
  opts.trade_failing = 10;  // one of ten tied endpoints improves
  EXPECT_TRUE(trade_pays(-10, -100, 100, -10, -95, 100.1, opts));
  // A clock met with a tenth of the period to spare: only area counts, down to that tenth.
  opts.trade_floor = 90;
  EXPECT_TRUE(trade_pays(20, 0, 100, 12, 0, 99.9, opts));
  EXPECT_FALSE(trade_pays(20, 0, 100, 5, 0, 99.9, opts));
  EXPECT_TRUE(trade_pays(20, 0, 100, 9, 0, 97, opts));  // 1% later than that is worth 2% of the area
  EXPECT_FALSE(trade_pays(12, 0, 100, 40, 0, 100.1, opts));
}

// The slowest path has nothing left to gain. An edit of another one adds a load to a net that both start from.
TEST(Backsynth, AStuckPathGivesUpAHairForTheOthers) {
  const auto score = [](float stuck, float near, float other) {
    Score s{};
    s.area = 100;
    s.worst = std::min({stuck, near, other});
    s.total = stuck + near + other;
    s.max_arrival = 100 - s.worst;
    s.endpoints["stuck"] = {stuck, 1, {}, {}, 100};
    s.endpoints["near"] = {near, 1, {}, {}, 100};
    s.endpoints["other"] = {other, 1, {}, {}, 100};
    return s;
  };
  Options opts{.mode = Mode::cells, .trade_period = 100, .trade_failing = 3};
  const auto from = score(-60, -50, -40);
  const auto fine = [&](const Score& before, const Score& after) { return accept(before, before, after, before, before, opts); };
  EXPECT_FALSE(fine(from, score(-60.05f, -50, -30)));
  opts.yield = .08f;
  opts.least_worst = -60.08f;
  EXPECT_TRUE(fine(from, score(-60.05f, -50, -30)));
  EXPECT_TRUE(fine(from, score(-60, -50.05f, -30))) << "any path that fails";
  EXPECT_FALSE(fine(from, score(-60, -50.2f, -30))) << "but only a hair";
  EXPECT_FALSE(fine(from, score(-60.1f, -50, -30)));
  EXPECT_FALSE(fine(from, score(-60.05f, -50, -40))) << "and only for more slack in total";
  // The hairs of several edits do not add up.
  EXPECT_TRUE(fine(score(-60.05f, -50, -30), score(-60.07f, -50, -20)));
  EXPECT_FALSE(fine(score(-60.05f, -50, -30), score(-60.1f, -50, -20)));
  opts.strict = true;
  EXPECT_FALSE(fine(from, score(-60.05f, -50, -30)));
}

TEST(Backsynth, ADesignThatMeetsSetupGivesSlackBackForArea) {
  Score seed{};
  seed.area = 100;
  seed.worst = 30;
  seed.endpoints["q"] = {.setup = 30, .hold = 5, .arrivals = {70}, .required = {100}, .budget_ps = 100};
  auto next = seed;
  next.area = 90;
  next.worst = 12;
  next.endpoints["q"].setup = 12;
  Options opts{.mode = Mode::cells};
  opts.trade_period = 100;
  opts.trade_floor = 90;
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, opts));
  auto last = next;
  last.area = 70;
  last.worst = last.endpoints["q"].setup = 1;
  EXPECT_TRUE(accept(seed, next, last, seed, next, opts));  // now against the last design
  last.worst = last.total = last.endpoints["q"].setup = -1;
  EXPECT_FALSE(accept(seed, next, last, seed, next, opts));
  opts.cell_trade = false;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, opts));
  // The backward search never does.
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {}));
}

TEST(Backsynth, GrowthPastTheConstraintPaysInAreaTimesDelay) {
  Options opts;
  // While setup fails, worst slack decides.
  EXPECT_TRUE(growth_pays(-5, 100, -1, 150, 1000, opts));
  // Once it is met: 1000 -> 990 ps is 2% of delay squared, worth 1% of area and not 3%.
  EXPECT_TRUE(growth_pays(0, 100, 10, 101, 1000, opts));
  EXPECT_FALSE(growth_pays(0, 100, 10, 103, 1000, opts));
  opts.delay_exponent = -1;  // automatic ranking weighs delay the same way
  EXPECT_FALSE(growth_pays(0, 100, 10, 103, 1000, opts));
  opts.delay_exponent = 0;  // area alone: a design that meets setup does not grow
  EXPECT_FALSE(growth_pays(0, 100, 10, 101, 1000, opts));
  opts.delay_exponent = std::numeric_limits<double>::infinity();  // timing first
  EXPECT_TRUE(growth_pays(0, 100, 10, 200, 1000, opts));
  opts.delay_exponent = 2;
  EXPECT_TRUE(growth_pays(0, 100, 10, 200, 0, opts));  // no single period to measure delay against
  opts.strict = true;
  EXPECT_TRUE(growth_pays(0, 100, 10, 103, 1000, opts));
}

TEST(Backsynth, FinalCellSearchGuardsArrivalIndependentlyOfSlack) {
  Score seed{};
  seed.worst = -5;
  seed.total = -7;
  seed.area = 100;
  seed.max_arrival = 403;
  Score next = seed;
  next.worst = -4;
  const Options options{.mode = Mode::cells, .strict = true};
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, options));
  next.max_arrival += 0.1f;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, options));
  next.max_arrival = seed.max_arrival;
  next.area += 1;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, options));
  next.area = seed.area;
  ++next.violations;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, options));
}

TEST(Backsynth, AreaCanUseOnlySlackLeftAfterClockCredit) {
  Score seed{};
  seed.worst = seed.total = -4;
  seed.area = 100;
  seed.endpoints["borrower"] = {-4, 6, {}, {}};
  seed.endpoints["lender"] = {30, 2, {}, {}};
  Options options;
  options.mode = Mode::cells;
  options.arrival_credit = options.strict = true;
  options.lent["lender"].setup_ps = 4;
  options.lent["borrower"].hold_ps = 4;
  auto next = seed;
  next.area = 99;
  next.endpoints.at("lender").setup = 4;
  next.endpoints.at("borrower").hold = 4;
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, options));
  next.endpoints.at("lender").setup = 3;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, options));
  next.endpoints.at("lender").setup = 5;
  next.endpoints.at("borrower").hold = 3;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, options));
}

TEST(Backsynth, SpacingAndHold) {
  Score seed{};
  seed.worst = -5;
  seed.total = -7;
  seed.area = 100;
  seed.endpoints["early"] = {3, 1, {}, {}};
  seed.endpoints["late"] = {-5, 1, {}, {}};
  seed.endpoints["sibling"] = {-2, -1, {}, {}};
  Score next = seed, control = seed;
  next.area = 102;
  next.worst = -3;
  next.total = -5.2;
  next.endpoints.at("early").setup = 1;
  next.endpoints.at("late").setup = -3;
  next.endpoints.at("sibling").setup = -2.2;
  control.endpoints.at("sibling").setup = -2.3;
  EXPECT_TRUE(accept(seed, seed, next, control, control, {}));
  EXPECT_FALSE(accept(seed, seed, next, control, control, {.strict = true}));
  EXPECT_FALSE(accept(seed, seed, next, control, seed, {}));
  EXPECT_FALSE(accept(seed, seed, next, control, control, {.max_area = 101}));
  // The seed already has a transfer at a 1 ps hold deficit. Another endpoint may join it, and none may go deeper.
  next.endpoints.at("early").hold = -1;
  next.endpoints.at("sibling").hold = -1.04;
  EXPECT_TRUE(accept(seed, seed, next, control, control, {}));
  next.endpoints.at("early").hold = -1.3;
  EXPECT_FALSE(accept(seed, seed, next, control, control, {}));
  next.endpoints.at("early").hold = -1;
  next.endpoints.at("sibling").hold = -1.3;
  EXPECT_FALSE(accept(seed, seed, next, control, control, {}));
  next.endpoints.erase("sibling");
  EXPECT_FALSE(accept(seed, seed, next, control, control, {}));
}

// Clocks are ideal: short paths miss hold by a few ps, and how many depends on every cell. That is measured against the longest path.
TEST(Backsynth, HoldMayFallByAShareOfTheLongestPath) {
  Score seed{};
  seed.worst = seed.total = -5;
  seed.area = 100;
  seed.max_arrival = 400;
  seed.endpoints["short"] = {50, 3, {}, {}};
  seed.endpoints["late"] = {-5, 30, {}, {}};
  auto next = seed;
  next.worst = next.total = next.endpoints["late"].setup = -3;
  for (const auto& [hold, fine] : {
           std::pair{  0.F,  true},
           std::pair{-19.F,  true},
           std::pair{-21.F, false}
  }) {
    next.endpoints["short"].hold = hold;
    std::string reason;
    EXPECT_EQ(accept(seed, seed, next, seed, seed, {}, &reason), fine) << hold << " " << reason;
    EXPECT_EQ(accept(seed, seed, next, seed, seed, {.strict = true}), hold == 0) << hold;
  }
  // From the worst slack that is there already.
  seed.endpoints["short"].hold = -10;
  next.endpoints["short"].hold = -29;
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, {}));
  next.endpoints["short"].hold = -31;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {}));
}

// A color that grows stretches all its nets. An endpoint that loses next to nothing to that does not refuse a batch.
TEST(Backsynth, WiresThatFollowTheColorsMayMoveAnEndpointALittle) {
  Score seed{};
  seed.area = 100;
  seed.worst = -16;
  seed.total = -26;
  seed.endpoints["worst"] = {-16, 1, {}, {}, 400};
  seed.endpoints["near"] = {-10, 1, {}, {}, 400};
  auto next = seed;
  next.area = 99;
  next.worst = next.endpoints["worst"].setup = -15;
  next.endpoints["near"].setup = -10.3f;
  next.total = -25.3f;
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {}));
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, {.wire_drift = 0.001}));
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {.wire_drift = 0.0005}));
  next.total = -26.1f;  // the sum still decides
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {.wire_drift = 0.001}));
}

TEST(Backsynth, CriticalBandRequiresBothGainsAndProtectsBothReferences) {
  const auto score = [](float worst, float near, float other) {
    Score s{};
    s.area = 100;
    s.worst = worst;
    s.total = worst + near + other;
    s.endpoints["worst"] = {worst, 1, {}, {}, 800};
    s.endpoints["near"] = {near, 1, {}, {}, 800};
    s.endpoints["other"] = {other, 1, {}, {}, 800};
    s.endpoints["passing"] = {2, 1, {}, {}};
    return s;
  };
  const auto seed = score(-100, -80, -40);
  const auto next = score(-75, -70, -60);
  const Options band{};
  EXPECT_DOUBLE_EQ(band.critical_band, 0.05);
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {.critical_band = 0}));
  EXPECT_TRUE(accept(seed, seed, next, seed, seed, band));
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {.strict = true, .critical_band = 0.05}));
  EXPECT_FALSE(accept(seed, seed, next, seed, seed, {.critical_band = 0.05125}));
  // At 5%, the same endpoint protects 40 ps on a full cycle, 20 on a half.
  auto half = seed;
  half.endpoints.at("other").budget_ps = 400;
  EXPECT_FLOAT_EQ(setup_floor(half.endpoints.at("other"), half, next, band), -80);
  half.endpoints.at("other").budget_ps = 0;
  EXPECT_FALSE(accept(half, half, next, half, half, band));
  const auto scaled = score(-50, -40, -20);
  auto shorter = scaled.endpoints.at("other");
  shorter.budget_ps = 400;
  EXPECT_FLOAT_EQ(setup_floor(shorter, scaled, score(-37.5, -35, -30), band), -30);
  EXPECT_FALSE(accept(seed, seed, score(-90, -70, -60), seed, seed, band));   // equal TNS
  EXPECT_FALSE(accept(seed, seed, score(-100, -45, -60), seed, seed, band));  // equal WNS
  EXPECT_FALSE(accept(seed, seed, score(-85, -81, -41), seed, seed, band));   // inside band
  const auto current = score(-95, -79, -39);
  EXPECT_FALSE(accept(seed, current, next, seed, current, band));  // current edge is -55
  auto loss = next;
  loss.endpoints.at("passing").setup = -1;
  EXPECT_FALSE(accept(seed, seed, loss, seed, seed, band));
  // On request a passing endpoint trades by the same band: 40 ps above the worst of the reference, no further.
  const Options passing{.band_passing = true};
  auto from = seed, to = loss;
  from.endpoints.at("passing").budget_ps = to.endpoints.at("passing").budget_ps = 800;
  EXPECT_TRUE(accept(from, from, to, from, from, passing));
  EXPECT_FALSE(accept(from, from, to, from, from, {.strict = true, .band_passing = true}));
  EXPECT_FLOAT_EQ(setup_floor(from.endpoints.at("passing"), from, to, passing), -60);
  EXPECT_FLOAT_EQ(setup_floor(from.endpoints.at("passing"), from, to, band), 0);
  to.endpoints.at("passing").setup = -61;
  EXPECT_FALSE(accept(from, from, to, from, from, passing));
  loss = next;
  loss.endpoints.at("other").hold = -1;
  EXPECT_FALSE(accept(seed, seed, loss, seed, seed, band));
  loss = next;
  loss.area = 101;
  EXPECT_FALSE(accept(seed, seed, loss, seed, seed, {.max_area = 100, .critical_band = 0.05}));
}

TEST(Backsynth, AFasterSmallerCoverMayCostEachFailingEndpointABand) {
  const auto cover = [](double area, float a, float b, float c, float d = 5, float hold = 0) {
    Score s{};
    s.area = area;
    for (const auto& [name, slack] : {
             std::pair{"a", a},
             {"b", b},
             {"c", c},
             {"d", d}
    }) {
      s.endpoints[name] = {slack, name == std::string_view("b") ? hold : 0, {}, {}, 400};
      s.worst = std::min(s.worst, slack);
      s.total += std::min(0.F, slack);
    }
    return s;
  };
  const auto base = cover(10, -40, -30, -30);
  const auto next = cover(9, -20, -32, -31);
  EXPECT_FALSE(accept(base, base, next, base, base, {}));
  EXPECT_TRUE(improves_cover(base, base, next, {}));
  EXPECT_FALSE(improves_cover(base, base, next, {.strict = true}));
  EXPECT_FALSE(improves_cover(base, base, next, {.critical_band = 0}));
  EXPECT_FALSE(improves_cover(base, base, cover(10, -20, -32, -31), {}));        // no smaller
  EXPECT_FALSE(improves_cover(base, base, cover(9, -20, -32, -31, -1), {}));     // one more endpoint that fails
  EXPECT_FALSE(improves_cover(base, base, cover(9, -20, -32, -31, 5, -5), {}));  // hold
  EXPECT_TRUE(improves_cover(base, cover(9.5, -35, -32, -29), next, {}));        // also better than the cover that leads
  EXPECT_FALSE(improves_cover(base, cover(9.5, -32, -32, -31), next, {}));
  const auto slow = cover(10, -60, -30, -30);
  EXPECT_TRUE(improves_cover(slow, slow, cover(9, -20, -50, -30), {}));  // 5% of 400 ps
  EXPECT_FALSE(improves_cover(slow, slow, cover(9, -20, -51, -30), {}));
}

TEST(Backsynth, ElectricalDiagnosticsDoNotVetoTiming) {
  Score seed{};
  seed.area = 100;
  seed.worst = seed.total = -5;
  seed.violations = 1;
  seed.electrical = 0.2;
  auto control = seed;
  control.electrical = 0.21;
  auto next = control;
  next.area = 101;
  next.worst = next.total = -3;
  EXPECT_TRUE(accept(seed, seed, next, control, control, {}));
  EXPECT_TRUE(accept(seed, seed, next, control, control, {.strict = true}));
  next.electrical += 0.001;
  EXPECT_TRUE(accept(seed, seed, next, control, control, {}));
  next.electrical = 0.19;
  ++next.violations;
  EXPECT_TRUE(accept(seed, seed, next, control, control, {}));
  next.total = -6;
  EXPECT_FALSE(accept(seed, seed, next, control, control, {}));
  next.total = -3;
  ++next.over;  // a physical unbuffered net still exceeds its requested limit
  EXPECT_FALSE(accept(seed, seed, next, control, control, {}));
}

struct Fixture {
  hhds::GraphLibrary library;
  fast::Report_inputs inputs;
  tmap::Match_library cells;
  std::shared_ptr<hhds::Graph> top;
  synth::Backsynth_seeds seeds;
  explicit Fixture(unsigned count, const std::string& text = tmap::test::sized_library(), unsigned inputs_count = 2)
      : cells(tmap::test::timed_library_of(text)) {
    inputs.liberty_text = text;
    inputs.sdc_text = "create_clock -name v -period 40\nset_output_delay -clock v 0 [all_outputs]\n";
    inputs.io_load_ff = 1;
    inputs.time_unit_ps = 1;
    auto io = library.create_io("top");
    for (unsigned i = 0; i < inputs_count; ++i) {
      io->add_input(std::string(1, static_cast<char>('a' + i)), i + 1);
    }
    for (unsigned k = 0; k < count; ++k) {
      io->add_output("y" + std::to_string(k), k + inputs_count + 1);
    }
    top = io->create_graph();
  }
  hhds::Pin_class make(std::string name, std::string type, std::vector<hhds::Pin_class> sources) {
    uint32_t gate = 0;
    while (gate < cells.size() && cells.gate(gate).name != type) {
      ++gate;
    }
    if (gate == cells.size()) {
      throw std::runtime_error("missing test master " + type);
    }
    auto decl = synth::declare_cell(library, cells.cells().type(gate));
    auto node = gu::create_typed_node(*top, Ntype_op::Sub);
    node.set_subnode(decl.io);
    node.attr(hhds::attrs::name).set(name);
    for (size_t i = 0; i < sources.size(); ++i) {
      sources[i].connect_sink(node.create_sink_pin(decl.input_names[i]));
    }
    auto out = node.create_driver_pin(decl.output_name);
    gu::set_ubits(out, 1);
    return out;
  }
  Pin color(std::string name, std::string type, Pin x, Pin y, bool changed) {
    auto io = library.create_io(name);
    io->add_input("x", 1);
    io->add_input("y", 2);
    io->add_output("z", 3);
    for (auto port : {"x", "y", "z"}) {
      io->set_bits(port, 1);
    }
    auto parent = top;
    top = io->create_graph();
    make("g0_" + type, type, {top->get_input_pin("x"), top->get_input_pin("y")}).connect_sink(top->get_output_pin("z"));
    top = parent;
    auto node = gu::create_typed_node(*parent, Ntype_op::Sub);
    node.set_subnode(io);
    node.attr(hhds::attrs::name).set("u" + name);
    x.connect_sink(node.create_sink_pin("x"));
    y.connect_sink(node.create_sink_pin("y"));
    auto out = node.create_driver_pin("z");
    gu::set_ubits(out, 1);
    auto seed = std::make_unique<Backseed>();
    seed->structure = changed ? "different" : name;
    seed->reverse.resize(4);
    seed->inputs = {
        {2, 4}
    };
    seed->cover = {6};
    for (unsigned i = 0; i < cells.size(); ++i) {
      if (cells.gate(i).name == type) {
        seed->types.push_back(i);
      }
    }
    seeds.regions.emplace(name, std::move(seed));
    return out;
  }
};

constexpr std::string_view kFlopCell = R"lib(
    cell(DFF) {
      area : 4;
      pin(CLK) { direction : input; capacitance : 1; clock : true; }
      pin(D) { direction : input; capacitance : 1;
        timing() { related_pin : "CLK"; timing_type : setup_rising;
          rise_constraint(scalar) { values("1"); } fall_constraint(scalar) { values("1"); } }
      }
      pin(Q) { direction : output; function : "IQ";
        timing() { related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(scalar) { values("2"); } cell_fall(scalar) { values("2"); }
          rise_transition(scalar) { values("1"); } fall_transition(scalar) { values("1"); } }
      }
      ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    })lib";

std::shared_ptr<hhds::GraphIO> flop_master(hhds::GraphLibrary& library, std::string_view type = "DFF") {
  auto master = library.create_io(type);
  master->add_input("CLK", 1);
  master->add_input("D", 2);
  master->add_output("Q", 3);
  for (const auto* port : {"CLK", "D", "Q"}) {
    master->set_bits(port, 1);
  }
  return master;
}

TEST(Backsynth, ConeDeadlineUsesTheLaunchGroupThatRequiresIt) {
  Fixture f(1);
  f.inputs.sdc_text
      = "create_clock -name v -period 100\n"
        "set_input_delay -clock v -clock_fall 50 [get_ports a]\n"
        "set_input_delay -clock v 60 [get_ports b]\n"
        "set_output_delay -clock v 0 [all_outputs]\n";
  f.color("region", "NAND2x1", f.top->get_input_pin("a"), f.top->get_input_pin("b"), false).connect_sink(f.top->get_output_pin("y0"));
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(f.inputs.liberty_text));
  Cover_search search(std::move(lib), "top", f.inputs, cells, {});
  synth::Cone_plan available;
  available.regions["region"].clean = true;
  const auto trials = search.cone_trials(available, true);
  ASSERT_TRUE(trials.critical);
  // The falling-edge launch misses its 50 ps deadline. The rising-edge launch arrives later but has a full period.
  EXPECT_EQ(trials.critical->regions.at("region").due.at("z"), static_cast<int32_t>(50 / cells->reference_delay_ps()));
}

TEST(Backsynth, ConeMatchingUsesAchievedDelayForAnImpossibleTarget) {
  const std::vector<double> delays{500, 450, 420, 350};
  auto text = tmap::test::sized_library();
  for (const auto delay : delays) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {delay, delay}, 0, "A&B"));
  }
  Fixture f(delays.size(), text);
  f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
  synth::Cone_plan available;
  for (size_t i = 0; i < delays.size(); ++i) {
    const auto name = std::format("region{}", i);
    f.color(name, std::format("AND{}", delays[i]), f.top->get_input_pin("a"), f.top->get_input_pin("b"), false)
        .connect_sink(f.top->get_output_pin(std::format("y{}", i)));
    available.regions[name].clean = true;
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  for (const auto [percent, count] : {
           std::pair{0, 1U},
           {10, 2U},
           {15, 2U},
           {20, 3U}
  }) {
    auto lib = std::make_unique<hhds::GraphLibrary>();
    ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
    Cover_search search(std::move(lib), "top", f.inputs, cells, {.match_window_percent = double(percent)});
    const auto trials = search.cone_trials(available, true);
    ASSERT_TRUE(trials.critical);
    EXPECT_EQ(trials.clean, count) << percent;
    if (percent == 0) {
      ASSERT_TRUE(trials.alternate);
      EXPECT_EQ(trials.alternate->regions.size(), delays.size());
    } else {
      EXPECT_FALSE(trials.alternate) << "cleanup should not reopen cold regions";
    }
  }
}

TEST(Backsynth, ADesignWorksTowardsAClockItCanReach) {
  const std::vector<double> delays{500, 300};
  auto text = tmap::test::sized_library();
  for (const auto delay : delays) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {delay, delay}, 0, "A&B"));
  }
  Fixture f(delays.size(), text);
  f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
  for (size_t i = 0; i < delays.size(); ++i) {
    f.color(std::format("region{}", i), std::format("AND{}", delays[i]), f.top->get_input_pin("a"), f.top->get_input_pin("b"), false)
        .connect_sink(f.top->get_output_pin(std::format("y{}", i)));
  }
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  Cover_search search(std::move(lib), "top", f.inputs, cells, {.match_window_percent = 10});
  const auto worst = search.initial().worst;
  auto reach = search.clock_reach();
  ASSERT_TRUE(reach.contains("v"));
  EXPECT_FLOAT_EQ(reach.at("v").requested_ps, 1);
  EXPECT_NEAR(reach.at("v").shortest_ps, 1 - worst, 0.01);
  // While it works towards the requested clock, a slow path needs no more than the timing window of 10%.
  EXPECT_DOUBLE_EQ(search.path_share(0.8), 0.9);
  EXPECT_DOUBLE_EQ(search.path_share(0.95), 0.95);

  search.work_towards({
      {"v", 450.F}
  });
  EXPECT_DOUBLE_EQ(search.path_share(0.8), 0.8);
  EXPECT_NEAR(search.initial().worst, worst + 449, 0.01);
  EXPECT_FLOAT_EQ(search.shortest_period(), 450);
  // The next aim is still a share of what the design reaches, never of the last aim.
  reach = search.clock_reach();
  EXPECT_FLOAT_EQ(reach.at("v").requested_ps, 1);
  EXPECT_NEAR(reach.at("v").shortest_ps, 1 - worst, 0.01);

  // Mapping again uses the measured times of every region. The one that meets the aim may use half the time it has to spare.
  const auto plan = search.whole_design(f.seeds);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->regions.empty());
  for (size_t i = 0; i < delays.size(); ++i) {
    const auto name = std::format("region{}", i);
    const auto* choice = plan->find(name);
    ASSERT_NE(choice, nullptr);
    EXPECT_FLOAT_EQ(choice->target, 450);
    EXPECT_GT(choice->price, 0);
    EXPECT_EQ(choice->form, f.seeds.regions.at(name)->form);
    EXPECT_EQ(choice->due.at("z"), static_cast<int32_t>((i == 0 ? 450 : 375) / cells->reference_delay_ps()));
  }
}

TEST(Backsynth, TheRegionsOfASlowPathAreMappedAsOne) {
  auto text = tmap::test::sized_library();
  for (const auto delay : {100, 300}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  Fixture f(3, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  // first -> second is slow, and `first` drives a fast region too.
  const auto first = f.color("first", "AND300", a, b, false);
  f.color("second", "AND300", first, b, false).connect_sink(f.top->get_output_pin("y0"));
  f.color("third", "AND100", first, b, false).connect_sink(f.top->get_output_pin("y1"));
  f.color("alone", "AND300", a, b, false).connect_sink(f.top->get_output_pin("y2"));
  const synth::Source_pin pin_a{1, 0}, pin_b{2, 0}, pin_first{3, 0}, pin_second{4, 0}, pin_third{5, 0}, pin_alone{6, 0};
  const auto place = [&](const std::string& name, int color, const std::string& x_driver, synth::Source_pin x, synth::Source_pin z) {
    f.seeds.places[name] = {
        "top", color, {{x_driver, x}, {"y", pin_b}, {"z", z}}
    };
  };
  place("first", 1, "x", pin_a, pin_first);
  place("second", 2, "x", pin_first, pin_second);
  place("third", 3, "x", pin_first, pin_third);
  place("alone", 4, "x", pin_a, pin_alone);
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  Cover_search search(std::move(lib), "top", f.inputs, cells, {});
  EXPECT_FALSE(search.join_critical(f.seeds, 0.5, 1)) << "over the size limit";

  // An earlier mapping asked every region for a form.
  auto before = std::make_shared<synth::Cone_plan>();
  for (const auto& [name, region] : f.seeds.places) {
    before->regions.emplace(name, synth::Cone_choice{.target = 400, .price = 1, .form = 2});
  }
  f.seeds.available.rest = before;
  const auto plan = search.join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->regions.empty());
  // The partition names the joined region after one of its members. It must not get the request of that one.
  EXPECT_EQ(plan->find("first"), nullptr);
  EXPECT_EQ(plan->find("second"), nullptr);
  ASSERT_EQ(plan->rest->regions.size(), 2U) << "the other regions keep their requests";
  EXPECT_EQ(*plan->find("third"), before->regions.at("third"));
  EXPECT_EQ(before->regions.size(), 4U) << "the mapping that was made with it keeps its own";
  ASSERT_EQ(plan->rest->groups.size(), 1U);
  const auto& group = plan->rest->groups.front();
  EXPECT_EQ(group.definition, "top");
  EXPECT_EQ(group.colors, (std::vector{1, 2}));
  EXPECT_FLOAT_EQ(group.target, 200);
  EXPECT_GT(group.price, 0);
  const auto units = [&](double ps) { return static_cast<int32_t>(static_cast<int32_t>(ps / cells->reference_delay_ps()) * 0.5); };
  EXPECT_EQ(group.due.at({pin_second, 0}), units(400));
  // The path through `second` no longer counts for the output that `third` reads: that one has nothing to spare for others.
  EXPECT_EQ(group.due.at({pin_first, 0}), units(300));

  // Another color on the slowest path joins the group.
  f.seeds.available.rest = plan->rest;
  f.seeds.places.at("second").color = 4;
  const auto next = search.join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(next);
  ASSERT_EQ(next->rest->groups.size(), 1U);
  EXPECT_EQ(next->rest->groups.front().colors, (std::vector{1, 2, 4}));
}

// The slowest path goes from `first` to `second`. The one through `beside` is a little faster, and ends at the same output.
TEST(Backsynth, AColorBesideTheSlowestPathJoinsIt) {
  auto text = tmap::test::sized_library();
  for (const auto& [name, late] : {std::pair{"AND300", 300}, {"ANDX", 150}, {"AND100", 100}, {"AND20", 20}}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, 1, 1, {"A", "B"}, {late == 150 ? 300. : late, double(late)}, 0, "A&B"));
  }
  Fixture f(3, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  const auto first = f.color("first", "AND300", a, b, false);
  f.color("second", "ANDX", first, f.color("beside", "AND100", first, b, false), false).connect_sink(f.top->get_output_pin("y0"));
  f.color("fast", "AND20", first, b, false).connect_sink(f.top->get_output_pin("y1"));
  int color = 0;
  for (const auto* name : {"first", "second", "beside", "fast"}) {
    f.seeds.places[name] = {.definition = "top", .color = ++color, .drivers = {}};
  }
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  Cover_search search(std::move(lib), "top", f.inputs, std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)), {});
  using Groups = std::vector<std::vector<int>>;
  const auto joined = [&](size_t limit) {
    Groups groups;
    if (const auto plan = search.join_critical(f.seeds, 0.5, limit)) {
      for (const auto& group : plan->rest->groups) {
        groups.push_back(group.colors);
      }
    }
    return groups;
  };
  EXPECT_EQ(joined(1000), (Groups{{1, 2, 3}}));
  EXPECT_EQ(joined(8), (Groups{{1, 2}})) << "with room for two regions of four nodes: the slowest crossing first";
}

// `first` holds a memory. No other color sees its pins, so only the design can tell their times. The delays at the ports of
// the top are not for them: the memory has the whole clock from its read to its write.
TEST(Backsynth, AJoinedColorKnowsTheTimesOfItsMemory) {
  auto text = tmap::test::sized_library();
  for (const auto delay : {40, 300}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  Fixture f(1, text);
  f.inputs.sdc_text = "create_clock -name v -period 200\nset_input_delay -clock v 30 [all_inputs]\nset_output_delay -clock v 50 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  f.color("second", "AND300", f.color("first", "AND300", a, b, false), b, false).connect_sink(f.top->get_output_pin("y0"));
  const auto top = std::exchange(f.top, f.library.find_io("first")->get_graph());
  auto memory = gu::create_typed_node(*f.top, Ntype_op::Memory);
  memory.attr(hhds::attrs::name).set("words");
  auto word = memory.create_driver_pin(0);
  gu::set_ubits(word, 1);
  f.make("next", "AND40", {word, f.top->get_input_pin("y")}).connect_sink(memory.create_sink_pin(3));
  f.top = top;
  const synth::Source_pin of_first{1, 0}, read{2, 0}, written{2, 3};
  f.seeds.places = {
      { "first", {.definition = "top", .color = 1, .drivers = {{"z", of_first}, {"words:in_3", written}, {"words:out_0", read}}}},
      {"second",                                                 {.definition = "top", .color = 2, .drivers = {{"x", of_first}}}}
  };
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto units = [&](double ps) { return static_cast<int>(ps / cells->reference_delay_ps()); };
  Cover_search search(std::move(lib), "top", f.inputs, cells, {});
  const auto plan = search.join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->rest->groups.size(), 1U);
  const auto& group = plan->rest->groups.front();
  EXPECT_FALSE(group.late.contains({read, 0}));
  ASSERT_TRUE(group.due.contains({written, 0}));
  EXPECT_EQ(group.due.at({written, 0}), units(200) / 2) << "for half of the clock";
}

// first -> hub -> last is the slowest path. `hub` also hands two bits on as they are: one of `first` to `other`, and one of
// `early` to `last`. No cell in it has their times.
TEST(Backsynth, AJoinedRegionKnowsTheTimesOfTheBitsThatAMemberPassesOn) {
  auto text = tmap::test::sized_library();
  for (const auto delay : {100, 300}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  Fixture f(2, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  const auto first = f.color("first", "AND300", a, b, false);
  const auto early = f.color("early", "AND100", a, b, false);

  auto io = f.library.create_io("hub");
  uint32_t port = 0;
  for (const auto* name : {"x", "y", "p"}) {
    io->add_input(name, ++port);
    io->set_bits(name, 1);
  }
  for (const auto* name : {"z", "w", "q"}) {
    io->add_output(name, ++port);
    io->set_bits(name, 1);
  }
  const auto top = std::exchange(f.top, io->create_graph());
  const auto x = f.top->get_input_pin("x");
  f.make("g0", "AND300", {x, f.top->get_input_pin("y")}).connect_sink(f.top->get_output_pin("z"));
  x.connect_sink(f.top->get_output_pin("w"));
  f.top->get_input_pin("p").connect_sink(f.top->get_output_pin("q"));
  f.top = top;
  auto hub = gu::create_typed_node(*f.top, Ntype_op::Sub);
  hub.set_subnode(io);
  hub.attr(hhds::attrs::name).set("uhub");
  first.connect_sink(hub.create_sink_pin("x"));
  b.connect_sink(hub.create_sink_pin("y"));
  early.connect_sink(hub.create_sink_pin("p"));
  f.seeds.regions.emplace("hub", std::make_unique<Backseed>());

  f.color("last", "AND300", hub.create_driver_pin("z"), hub.create_driver_pin("q"), false).connect_sink(f.top->get_output_pin("y0"));
  f.color("other", "AND100", hub.create_driver_pin("w"), b, false).connect_sink(f.top->get_output_pin("y1"));
  const synth::Source_pin of_first{1, 0}, of_early{2, 0}, z{3, 0}, w{3, 1}, q{3, 2};
  f.seeds.places = {
      {"first",                                                {.definition = "top", .color = 1, .drivers = {{"z", of_first}}}},
      {  "hub", {.definition = "top", .color = 2, .drivers = {{"x", of_first}, {"p", of_early}, {"z", z}, {"w", w}, {"q", q}}}},
      { "last",                                             {.definition = "top", .color = 3, .drivers = {{"x", z}, {"y", q}}}},
      {"early",                                                {.definition = "top", .color = 4, .drivers = {{"z", of_early}}}},
      {"other",                                                       {.definition = "top", .color = 5, .drivers = {{"x", w}}}}
  };
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  Cover_search search(std::move(lib), "top", f.inputs, cells, {});
  const auto plan = search.join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->rest->groups.size(), 1U);
  const auto& group = plan->rest->groups.front();
  EXPECT_EQ(group.colors, (std::vector{1, 2, 3}));
  ASSERT_TRUE(group.late.contains({of_early, 0})) << "an input of the joined region";
  EXPECT_EQ(group.late.at({of_early, 0}), static_cast<uint32_t>(100 / cells->reference_delay_ps()));
  ASSERT_TRUE(group.due.contains({of_first, 0}));
  ASSERT_TRUE(group.due.contains({w, 0})) << "an output of the joined region";
  EXPECT_EQ(group.due.at({w, 0}), group.due.at({of_first, 0}));
}

// `low` reads its input on the other edge of the clock, after half of the period. Behind the output of a region a register
// is part of the design around it. Joined with its driver it is not, and the mapper gives a register the whole period.
TEST(Backsynth, ARegionKnowsWhichRegistersReadBeforeThePeriodEnds) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AND300", 1, 1, {"A", "B"}, {300, 300}, 0, "A&B"));
  for (const auto& [name, clock] : {
           std::pair{ "DFF",  "CLK"},
           {"DFFN", "!CLK"}
  }) {
    auto cell = std::string(kFlopCell);
    cell.replace(cell.find("DFF"), 3, name);
    cell.replace(cell.find("clocked_on : \"CLK\""), 18, std::format("clocked_on : \"{}\"", clock));
    if (clock[0] == '!') {
      cell.replace(cell.find("setup_rising"), 12, "setup_falling");
      cell.replace(cell.find("rising_edge"), 11, "falling_edge");
    }
    text.insert(text.rfind('}'), cell);
  }
  Fixture f(2, text);
  f.inputs.sdc_text = "create_clock -name c -period 1000 [get_ports a]\nset_input_delay -clock c 0 [get_ports b]\nset_output_delay -clock c 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto clock = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  const auto first = f.color("first", "AND300", b, b, false);

  auto io = f.library.create_io("second");
  uint32_t port = 0;
  for (const auto* name : {"x", "clock"}) {
    io->add_input(name, ++port);
    io->set_bits(name, 1);
  }
  for (const auto* name : {"p", "q"}) {
    io->add_output(name, ++port);
    io->set_bits(name, 1);
  }
  const auto top = std::exchange(f.top, io->create_graph());
  const auto word = f.make("g0", "AND300", {f.top->get_input_pin("x"), f.top->get_input_pin("x")});
  for (const auto& [name, type, output] : {
           std::tuple{ "low", "DFFN", "p"},
           {"high",  "DFF", "q"}
  }) {
    auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
    node.set_subnode(flop_master(f.library, type));
    node.attr(hhds::attrs::name).set(name);
    f.top->get_input_pin("clock").connect_sink(node.create_sink_pin("CLK"));
    word.connect_sink(node.create_sink_pin("D"));
    auto q = node.create_driver_pin("Q");
    gu::set_ubits(q, 1);
    q.connect_sink(f.top->get_output_pin(output));
  }
  f.top = top;
  auto second = gu::create_typed_node(*f.top, Ntype_op::Sub);
  second.set_subnode(io);
  second.attr(hhds::attrs::name).set("usecond");
  first.connect_sink(second.create_sink_pin("x"));
  clock.connect_sink(second.create_sink_pin("clock"));
  second.create_driver_pin("p").connect_sink(f.top->get_output_pin("y0"));
  second.create_driver_pin("q").connect_sink(f.top->get_output_pin("y1"));
  f.seeds.regions.emplace("second", std::make_unique<Backseed>());
  const synth::Source_pin of_first{1, 0};
  f.seeds.places = {
      { "first", {.definition = "top", .color = 1, .drivers = {{"z", of_first}}}},
      {"second", {.definition = "top", .color = 2, .drivers = {{"x", of_first}}}}
  };
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  // Half of the period less the setup time of 1 ps.
  const auto units = [&](double share) { return static_cast<int32_t>(static_cast<int32_t>(499 / cells->reference_delay_ps()) * share); };
  using Registers = std::map<std::string, int32_t, std::less<>>;
  const auto search = [&] {
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return std::make_unique<Cover_search>(std::move(lib), "top", f.inputs, cells, Options{});
  };
  const auto apart = search()->whole_design(f.seeds);
  ASSERT_TRUE(apart);
  const auto* alone = apart->find("second");
  ASSERT_NE(alone, nullptr);
  EXPECT_EQ(alone->due.at("=low"), units(1));
  EXPECT_FALSE(alone->due.contains("=high"));
  const auto joined = search()->join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(joined);
  ASSERT_EQ(joined->rest->groups.size(), 1U);
  EXPECT_EQ(joined->rest->groups.front().registers, (Registers{
                                                        {"=low", units(.5)}
  }));
}

// The design pays for the area of a region once for each place where it stands, and gains the time only once.
TEST(Backsynth, EveryCopyOfARegionPaysForItsArea) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AND300", 1, 1, {"A", "B"}, {300, 300}, 0, "A&B"));
  Fixture f(3, text);
  f.inputs.sdc_text = "create_clock -name v -period 200\nset_output_delay -clock v 0 [all_outputs]\n";
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  f.color("once", "AND300", a, b, false).connect_sink(f.top->get_output_pin("y0"));
  f.color("twice", "AND300", a, b, false).connect_sink(f.top->get_output_pin("y1"));
  auto copy = gu::create_typed_node(*f.top, Ntype_op::Sub);
  copy.set_subnode(f.library.find_io("twice"));
  copy.attr(hhds::attrs::name).set("copy");
  a.connect_sink(copy.create_sink_pin("x"));
  b.connect_sink(copy.create_sink_pin("y"));
  copy.create_driver_pin("z").connect_sink(f.top->get_output_pin("y2"));
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  Cover_search search(std::move(lib), "top", f.inputs, std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)), {});
  const auto plan = search.whole_design(f.seeds);
  ASSERT_TRUE(plan);
  ASSERT_GT(plan->find("once")->price, 0);
  EXPECT_FLOAT_EQ(plan->find("twice")->price, plan->find("once")->price / 2);
}

// first -> second -> third is the slowest path, and `third` alone drives another slow output.
TEST(Backsynth, OnlyAChangedRegionJoinsOthersThanTheLastRunDid) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AND300", 1, 1, {"A", "B"}, {300, 300}, 0, "A&B"));
  Fixture f(2, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  const auto first = f.color("first", "AND300", a, b, false);
  const auto second = f.color("second", "AND300", first, b, false);
  f.color("third", "AND300", second, b, false).connect_sink(f.top->get_output_pin("y0"));
  f.color("fourth", "AND300", second, b, false).connect_sink(f.top->get_output_pin("y1"));
  const std::vector<std::string> names{"first", "second", "third", "fourth"};
  for (uint64_t i = 0; i < names.size(); ++i) {
    const auto color = static_cast<int>(i) + 1;
    const synth::Source_pin x{i == 0 ? 10 : i == 1 ? 1 : 2, 0};
    f.seeds.places[names[i]] = {
        "top", color, {{"x", x}, {"y", {11, 0}}, {"z", {i + 1, 0}}}
    };
  }
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  Cover_search search(std::move(lib), "top", f.inputs, std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)), {});
  using Groups = std::vector<std::vector<int>>;
  const auto joined = [&](const std::optional<Cone_record::Joined>& last) {
    Groups groups;
    if (const auto plan = search.join_critical(f.seeds, 0.5, 1000, last)) {
      for (const auto& group : plan->rest->groups) {
        groups.push_back(group.colors);
      }
    }
    return groups;
  };
  EXPECT_EQ(joined({
  }),
            (Groups{{1, 2, 3, 4}}));
  // Without a new region the groups are those of the last run, also when it had none.
  EXPECT_EQ(joined(Cone_record::Joined{
                .groups = {{"first", "second"}},
                  .changed = {                  }
  }),
            (Groups{{1, 2}}));
  EXPECT_EQ(joined(Cone_record::Joined{}), Groups{});
  // A new region joins what a slow path runs through next to it.
  EXPECT_EQ(joined(Cone_record::Joined{
                .groups = {{"first", "second"}},
                  .changed = {            "third"}
  }),
            (Groups{{1, 2, 3}}));
  // A group with a new or a missing region is made again from the crossings of all its regions.
  EXPECT_EQ(joined(Cone_record::Joined{
                .groups = {{"first", "third"}},
                  .changed = {           "first"}
  }),
            (Groups{{1, 2, 3}}));
  EXPECT_EQ(joined(Cone_record::Joined{
                .groups = {{"first", "gone"}},
                  .changed = {                }
  }),
            (Groups{{1, 2}}));
  EXPECT_EQ(joined(Cone_record::Joined{
                .groups = {{"first", "second", "third", "fourth"}},
                  .changed = {                               "third"}
  }),
            (Groups{{1, 2, 3, 4}}));
}

TEST(Backsynth, ARegionMaySpendMostOfTheTimeTheDesignLeavesIt) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("AND100", 1, 1, {"A", "B"}, {100, 100}, 0, "A&B"));
  Fixture f(4, text);
  f.inputs.io_load_ff = 0;
  const std::vector<std::string> names{"open", "smallest", "one", "other"};
  for (size_t i = 0; i < names.size(); ++i) {
    f.color(names[i], "AND100", f.top->get_input_pin("a"), f.top->get_input_pin("b"), false).connect_sink(f.top->get_output_pin(std::format("y{}", i)));
    f.seeds.places[names[i]] = {.definition = "top", .color = static_cast<int>(i) + 1, .drivers = {}};
  }
  for (const auto& [name, form, tight] : {
           std::tuple{    "open", 3U,  true},
           {"smallest", 0U, false}
  }) {
    auto seed = std::make_unique<Backseed>();
    seed->form = form;
    seed->tight = tight;
    f.seeds.regions.at(name) = std::move(seed);
  }
  auto slow = std::make_shared<synth::Cone_plan>();
  slow->groups.push_back({.definition = "top", .colors = {3, 4}, .target = 200, .price = 1});
  f.seeds.available.rest = slow;
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto search = [&](int period) {
    f.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", period);
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return std::make_unique<Cover_search>(std::move(lib), "top", f.inputs, cells, Options{});
  };
  auto met = search(400);
  EXPECT_NEAR(met->initial().worst, 300, 1);
  EXPECT_TRUE(met->relaxed_setup(.7));
  EXPECT_FALSE(met->relaxed_setup(.8));
  const auto plan = met->spare_time(f.seeds, .9);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->regions.empty());
  ASSERT_EQ(plan->rest->regions.size(), 2U) << "what a slow path joined keeps its request";
  ASSERT_EQ(plan->rest->groups.size(), 1U);
  EXPECT_EQ(plan->rest->groups.front().colors, (std::vector{3, 4}));
  const auto& open = plan->rest->regions.at("open");
  EXPECT_EQ(open.form, 3U);
  ASSERT_EQ(open.spare.size(), 1U);
  EXPECT_NEAR(open.spare.at("z"), 270, 9);
  EXPECT_TRUE(plan->rest->regions.at("smallest").form);
  EXPECT_TRUE(plan->rest->regions.at("smallest").spare.empty()) << "more time cannot make it smaller";

  EXPECT_FALSE(search(90)->spare_time(f.seeds, .9)) << "no output can wait";
}

// The clock is out of reach for first -> second. `third` and `fourth` compute with the same word and are much faster.
TEST(Backsynth, FastColorsJoinBesideTheSlowPath) {
  auto text = tmap::test::sized_library();
  for (const auto delay : {300, 570}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  Fixture f(4, text);
  f.inputs.sdc_text = "create_clock -name v -period 200\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  f.color("second", "AND300", f.color("first", "AND300", a, b, false), b, false).connect_sink(f.top->get_output_pin("y0"));
  f.color("third", "AND300", a, b, false).connect_sink(f.top->get_output_pin("y1"));
  f.color("fourth", "AND300", a, b, false).connect_sink(f.top->get_output_pin("y2"));
  f.color("near", "AND570", a, b, false).connect_sink(f.top->get_output_pin("y3"));  // within a timing window of the slowest path
  const synth::Source_pin of_first{1, 0}, word{10, 0};
  f.seeds.places = {
      { "first", {.definition = "top", .color = 1, .drivers = {{"z", of_first}}, .reads = {{word, 8}}, .writes = {{of_first, 1}}}},
      {"second",             {.definition = "top", .color = 2, .drivers = {{"x", of_first}}, .reads = {{of_first, 1}}, .writes = {}}},
      { "third",                                   {.definition = "top", .color = 3, .drivers = {}, .reads = {{word, 8}}, .writes = {}}},
      {"fourth",                                   {.definition = "top", .color = 4, .drivers = {}, .reads = {{word, 8}}, .writes = {}}},
      {  "near",                                   {.definition = "top", .color = 5, .drivers = {}, .reads = {{word, 8}}, .writes = {}}}
  };
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  Cover_search search(std::move(lib),
                      "top",
                      f.inputs,
                      std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)),
                      {.match_window_percent = 10});
  const auto plan = search.join_critical(f.seeds, 0.5, 1000);
  ASSERT_TRUE(plan);
  const auto& groups = plan->rest->groups;
  ASSERT_EQ(groups.size(), 2U);
  EXPECT_EQ(groups[0].colors, (std::vector{1, 2}));
  EXPECT_FALSE(groups[0].spare);
  EXPECT_FLOAT_EQ(groups[0].target, 100) << "the slow path is asked for more";
  EXPECT_EQ(groups[1].colors, (std::vector{3, 4}));
  EXPECT_TRUE(groups[1].spare);
  EXPECT_FLOAT_EQ(groups[1].target, 200);
}

TEST(Backsynth, ColorsWithTimeToSpareJoinWhatTheyShareTheMostWith) {
  auto text = tmap::test::sized_library();
  for (const auto delay : {70, 100, 300}) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(std::format("AND{}", delay), 1, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  Fixture f(3, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 0;
  const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  const auto sum = f.color("sum", "AND100", a, b, false);
  f.color("much", "AND100", sum, b, false).connect_sink(f.top->get_output_pin("y0"));
  f.color("little", "AND100", sum, b, false).connect_sink(f.top->get_output_pin("y1"));
  // A path that leaves 30 ps, less than one timing window.
  f.color("tail", "AND70", f.color("slow", "AND300", a, b, false), b, false).connect_sink(f.top->get_output_pin("y2"));
  const synth::Source_pin word{1, 0}, flag{1, 1}, of_slow{2, 0};
  f.seeds.places = {
      {   "sum", {.definition = "top", .color = 1, .drivers = {}, .reads = {}, .writes = {{word, 16}, {flag, 1}}}},
      {  "much",              {.definition = "top", .color = 2, .drivers = {}, .reads = {{word, 16}}, .writes = {}}},
      {"little",               {.definition = "top", .color = 3, .drivers = {}, .reads = {{flag, 1}}, .writes = {}}},
      {  "slow",           {.definition = "top", .color = 4, .drivers = {}, .reads = {}, .writes = {{of_slow, 16}}}},
      {  "tail",           {.definition = "top", .color = 5, .drivers = {}, .reads = {{of_slow, 16}}, .writes = {}}}
  };
  auto lib = std::make_unique<hhds::GraphLibrary>();
  ASSERT_TRUE(copy_with_callees(*lib, f.library, "top"));
  Cover_search search(std::move(lib),
                      "top",
                      f.inputs,
                      std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)),
                      {.match_window_percent = 10});
  using Groups = std::vector<std::vector<int>>;
  const auto joined = [&](size_t limit, const std::optional<Cone_record::Joined>& last = {}) {
    Groups groups;
    const auto plan = search.spare_time(f.seeds, .9, limit, last);
    EXPECT_TRUE(plan);
    for (const auto& group : plan->rest->groups) {
      groups.push_back(group.colors);
      EXPECT_FLOAT_EQ(group.target, 400);
      for (const auto& [name, place] : f.seeds.places) {
        EXPECT_FALSE(std::ranges::contains(group.colors, place.color) && plan->rest->find(name)) << name << " has a request of its own";
      }
    }
    return groups;
  };
  // Every region has four nodes.
  EXPECT_EQ(joined(0), Groups{});
  EXPECT_EQ(joined(7), Groups{});
  EXPECT_EQ(joined(8), (Groups{{1, 2}, {4, 5}}));
  EXPECT_EQ(joined(100), (Groups{{1, 2, 3}, {4, 5}}));

  // A group of the last run stays while its logic does.
  Cone_record::Joined last{.groups = {}, .spare = {{"little", "sum"}, {"slow", "tail"}}, .changed = {}};
  EXPECT_EQ(joined(7, last), Groups{}) << "a smaller limit also applies to groups from the previous run";
  EXPECT_EQ(joined(8, last), (Groups{{1, 3}, {4, 5}}));
  last.changed = {"little"};
  EXPECT_EQ(joined(8, last), (Groups{{4, 5}, {1, 2}}));

  // What an earlier mapping joined to save area gets the times of today, also when nothing is left to join it with.
  auto earlier = std::make_shared<synth::Cone_plan>();
  earlier->groups.push_back({.definition = "top", .colors = {2, 7}, .target = 100, .price = 1, .spare = true});
  f.seeds.available.rest = earlier;
  EXPECT_EQ(joined(7), (Groups{{2, 7}}));

  // What it joined along a slow path stays as it is.
  auto slow = std::make_shared<synth::Cone_plan>();
  slow->groups.push_back({.definition = "top", .colors = {2, 3}, .target = 400, .price = 1});
  f.seeds.available.rest = slow;
  EXPECT_EQ(joined(100), (Groups{{2, 3}, {4, 5}}));

  // The colors of a module that the design does not use have no netlist in it.
  f.color("unused", "AND100", a, b, false).get_master_node().del_node();
  f.color("too", "AND100", a, b, false).get_master_node().del_node();
  f.seeds.places.emplace("unused", synth::Backsynth_seeds::Place{.definition = "other", .color = 8, .drivers = {}, .reads = {}, .writes = {{word, 16}}});
  f.seeds.places.emplace("too", synth::Backsynth_seeds::Place{.definition = "other", .color = 9, .drivers = {}, .reads = {{word, 16}}, .writes = {}});
  EXPECT_EQ(joined(100), (Groups{
                             {2, 3},
                             {8, 9},
                             {4, 5}
  }));
}

TEST(Backsynth, AnotherMappingOfTheDesignWinsByAreaAndDelay) {
  // Name, area and delay. Against the first one the area x delay^2 is 0.91 for the second and 1.13 for the third.
  const std::vector<std::tuple<std::string, double, double>> gates{
      { "ANDbase", 4, 400},
      {"ANDsmall", 3, 440},
      { "ANDfast", 8, 300}
  };
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay] : gates) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {delay, delay}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate, Fixture& f) {
    f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    f.inputs.io_load_ff = 0;
    f.color("region", gate, f.top->get_input_pin("a"), f.top->get_input_pin("b"), false).connect_sink(f.top->get_output_pin("y0"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  for (const auto& [exponent, small, fast] : {
           std::tuple{                                     2.,  true, false},
           {std::numeric_limits<double>::infinity(), false,  true}
  }) {
    Fixture f(1, text);
    Cover_search search(design("ANDbase", f), "top", f.inputs, cells, {.delay_exponent = exponent});
    Fixture g(1, text), h(1, text), same(1, text);
    const auto smaller = search.compare(design("ANDsmall", g));
    EXPECT_NEAR(smaller.area, 0.75, 0.01);
    EXPECT_NEAR(smaller.period, 1.1, 0.01);
    EXPECT_EQ(smaller.wins, small);
    const auto faster = search.compare(design("ANDfast", h));
    EXPECT_NEAR(faster.period, 0.75, 0.01);
    EXPECT_EQ(faster.wins, fast);
    if (!faster.wins) {
      // The rejected mapping misses by less. The baseline still needs its own critical cone.
      synth::Cone_plan available;
      available.regions["region"].clean = true;
      const auto trials = search.cone_trials(available, true);
      ASSERT_TRUE(trials.critical);
      EXPECT_TRUE(trials.critical->regions.contains("region"));
    }
    EXPECT_FALSE(search.compare(design("ANDbase", same)).wins);
    // The same gates as numbers. The area is that of the whole design, and the delay does not depend on the clock.
    const auto unit = search.initial().area / 4;
    for (const auto& [name, gate_area, delay] : gates) {
      EXPECT_EQ(search.would_lead(delay, gate_area * unit), name == "ANDsmall" ? small : name == "ANDfast" && fast) << name;
    }
    // The baseline is still the design of the search.
    search.work_towards({
        {"v", 360.F}
    });
    EXPECT_NEAR(search.initial().worst, -40, 1);
  }
}

// The aims move after a generated cover took the lead. The cover it displaced was timed for the old ones, and has to publish.
TEST(Backsynth, ACoverTakenBackIsTimedForTheAimsOfTheSearch) {
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay] : {
           std::tuple{  "ANDbase", 4, 400},
           {"ANDnative", 3, 390},
           {  "ANDware", 2, 380}
  }) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate) {
    Fixture f(1, text);
    f.make("out", gate, {f.top->get_input_pin("a"), f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y0"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  Fixture f(1, text);
  f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
  for (const bool first : {false, true}) {  // `first`: the baseline itself was displaced
    SCOPED_TRACE(first);
    auto in = f.inputs;
    Options opts;
    opts.rounds = 0;
    Cover_search search(design("ANDbase"), "top", in, cells, opts);
    if (!first) {
      ASSERT_TRUE(search.consider(design("ANDnative")).keep);
    }
    std::optional<Score> native;
    ASSERT_TRUE(search.consider(design("ANDware"), Cover_search::Wires::nominal, &native).keep);
    EXPECT_EQ(native.has_value(), !first);
    in.setup_periods = {
        {"v", 395.F}
    };
    search.work_towards(in.setup_periods);
    search.restore(std::move(native), first ? nullptr : design("ANDnative"));
    const auto selection = std::move(search).finish();
    EXPECT_EQ(selection.winner.has_value(), !first);
    opts.covers = &selection;
    const auto published = design(first ? "ANDbase" : "ANDnative");
    EXPECT_NEAR(optimize(*published, "top", in, *cells, f.seeds, opts).before, first ? -5 : 5, 1);
  }
}

// One slow or large region must not cost what all the others gain. It gets the request back that it had before.
TEST(Backsynth, EachRegionOfTwoMappingsTakesTheBetterRequest) {
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay] : {
           std::tuple{ "ANDbase",  8, 400},
           {"ANDsmall",  4, 390},
           { "ANDslow",  4, 600},
           {"ANDlarge", 14, 390},
           { "ANDfast",  9, 300}
  }) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& second, const std::string& other, Fixture& f) {
    f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    f.inputs.io_load_ff = 0;
    int color = 0;
    for (const auto& [name, gate] : {
             std::pair{  "one",  other},
             {  "two", second},
             {"three",  other}
    }) {
      f.color(name, gate, f.top->get_input_pin("a"), f.top->get_input_pin("b"), false).connect_sink(f.top->get_output_pin(std::format("y{}", color)));
      f.seeds.places[name] = {.definition = "top", .color = ++color, .drivers = {}};
    }
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  Fixture f(3, text), g(3, text);
  Cover_search search(design("ANDbase", "ANDbase", f), "top", f.inputs, cells, {});
  const auto before = search.initial().worst;
  using Back = std::set<std::string, std::less<>>;
  const auto refused = search.compare(design("ANDslow", "ANDsmall", g), &f.seeds, &g.seeds);
  EXPECT_FALSE(refused.wins);
  EXPECT_NEAR(refused.area, 0.5, 0.01);
  EXPECT_NEAR(refused.period, 1.5, 0.01);
  ASSERT_TRUE(refused.mix);
  EXPECT_EQ(refused.mix->back, Back{"two"});
  EXPECT_NEAR(refused.mix->area, 2. / 3, 0.01);
  EXPECT_NEAR(refused.mix->period, 1, 0.01);
  EXPECT_FLOAT_EQ(search.shortest_period(), 1) << "checked against the requested clock again";
  EXPECT_FLOAT_EQ(search.initial().worst, before);
  {
    Fixture h(3, text);
    const auto mixed = search.compare(design("ANDbase", "ANDsmall", h), &f.seeds, &h.seeds);
    EXPECT_TRUE(mixed.wins);
    EXPECT_FALSE(mixed.mix) << "no region was better before";
    EXPECT_TRUE(search.prefers(mixed, refused));
    EXPECT_FALSE(search.prefers(refused, mixed));
  }
  {
    Fixture h(3, text);
    const auto larger = search.compare(design("ANDlarge", "ANDsmall", h), &f.seeds, &h.seeds);
    EXPECT_TRUE(larger.wins) << "though one region got larger for nothing";
    ASSERT_TRUE(larger.mix);
    EXPECT_EQ(larger.mix->back, Back{"two"});
  }
  {
    Fixture h(3, text);
    const auto faster = search.compare(design("ANDfast", "ANDfast", h), &f.seeds, &h.seeds);
    EXPECT_TRUE(faster.wins);
    EXPECT_FALSE(faster.mix) << "each region has to be as fast as the slowest one of the design";
  }

  // What each region asked for in the refused mapping, and in the one it was measured on.
  auto asked = std::make_shared<synth::Cone_plan>();
  for (const auto* name : {"one", "two", "three"}) {
    asked->regions[name] = {.target = 400, .price = 2};
  }
  synth::Cone_plan plan;
  plan.rest = asked;
  const auto back = Cover_search::keep_lead(plan, f.seeds, g.seeds, refused.mix->back, 80);
  ASSERT_TRUE(back);
  EXPECT_EQ(back->rest->regions.at("one"), asked->regions.at("one"));
  EXPECT_EQ(back->rest->regions.at("two"), (synth::Cone_choice{.budget = 80})) << "the budget of the flow";
  EXPECT_FALSE(Cover_search::keep_lead(plan, f.seeds, g.seeds, refused.mix->back, 0)->rest->regions.contains("two"))
      << "the same budget as in the refused mapping";
  EXPECT_FALSE(Cover_search::keep_lead(plan, f.seeds, g.seeds, {}, 80));
  EXPECT_FALSE(Cover_search::keep_lead(*back, f.seeds, g.seeds, refused.mix->back, 80)) << "it already has it";
  auto first = std::make_shared<synth::Cone_plan>();
  first->regions["two"] = {.target = 500, .price = 1};
  f.seeds.available.rest = first;
  EXPECT_EQ(Cover_search::keep_lead(plan, f.seeds, g.seeds, refused.mix->back, 80)->rest->regions.at("two"), first->regions.at("two"));

  // A region that was joined from several: all of them go back.
  auto joined = std::make_shared<synth::Cone_plan>();
  joined->regions["one"] = asked->regions.at("one");
  joined->groups = {
      {.definition = "top", .colors = {2, 3}, .target = 300, .price = 1},
      {.definition = "top",    .colors = {4}, .target = 300, .price = 1}
  };
  plan.rest = joined;
  const auto apart = Cover_search::keep_lead(plan, f.seeds, g.seeds, {"three"}, 0);
  ASSERT_TRUE(apart);
  ASSERT_EQ(apart->rest->groups.size(), 1U);
  EXPECT_EQ(apart->rest->groups.front().colors, std::vector{4});
  EXPECT_EQ(apart->rest->regions.at("two"), first->regions.at("two"));
  EXPECT_FALSE(apart->rest->regions.contains("three"));
}

// A cover that saves much area may cost each path a little of its delay, also when the clocks have targets of their own.
TEST(Backsynth, ASmallerCoverMayBeALittleSlowerUnderSeveralTargets) {
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay] : {
           std::tuple{ "ANDbase", 8, 400},
           {"ANDsmall", 4, 410},
           { "ANDslow", 4, 440}
  }) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate, Fixture& f) {
    f.inputs.sdc_text
        = "create_clock -name v -period 1\ncreate_clock -name w -period 1\nset_output_delay -clock v 0 [get_ports y0]\nset_output_delay -clock w 0 [get_ports y1]\n";
    f.inputs.io_load_ff = 0;
    for (const int i : {0, 1}) {
      f.color(std::format("part{}", i), gate, f.top->get_input_pin("a"), f.top->get_input_pin("b"), false)
          .connect_sink(f.top->get_output_pin(std::format("y{}", i)));
    }
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  using Wires = Cover_search::Wires;
  for (const bool aimed : {false, true}) {
    for (const auto wires : {Wires::scaled, Wires::local}) {
      for (const std::string gate : {"ANDsmall", "ANDslow"}) {
        Fixture f(2, text), g(2, text);
        Cover_search search(design("ANDbase", f), "top", f.inputs, cells, {});
        if (aimed) {
          search.work_towards({
              {"v", 320.F},
              {"w", 320.F}
          });
        }
        const auto cover = search.consider(design(gate, g), wires);
        // The logic beside a cover of some regions stays as it is, so only a target that follows each gain lets it cost delay.
        EXPECT_EQ(cover.keep, gate == "ANDsmall" && (aimed || wires != Wires::local)) << gate << aimed << (wires == Wires::local) << cover.reason;
      }
    }
  }
}

// Whether a path is just in time or just late makes no difference to a trade, only how much slower it gets.
TEST(Backsynth, APathThatIsJustInTimeMayTradeLikeALateOne) {
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay] : {
           std::tuple{"ANDworst", 8, 540},
           { "ANDedge", 8, 499},
           { "ANDfast", 8, 440},
           {"ANDcheap", 4, 505}
  }) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {double(delay), double(delay)}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate, Fixture& f) {
    f.inputs.sdc_text = "create_clock -name v -period 500\nset_output_delay -clock v 0 [all_outputs]\n";
    const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("worst", "ANDworst", {a, b}).connect_sink(f.top->get_output_pin("y0"));
    f.make("beside", gate, {a, b}).connect_sink(f.top->get_output_pin("y1"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  for (const std::string gate : {"ANDedge", "ANDfast"}) {
    for (const bool passing : {true, false}) {
      Fixture f(2, text), g(2, text);
      Cover_search search(design(gate, f), "top", f.inputs, cells, {.band_passing = passing});
      const auto cover = search.consider(design("ANDcheap", g));
      EXPECT_EQ(cover.keep, gate == "ANDedge" && passing) << gate << passing << cover.reason;
    }
  }
}

// What a cover gave away is settled. An edit on another path is compared with that cover, not with the first one.
TEST(Backsynth, EditsAfterATradeStartFromTheCover) {
  // Only the first cover has the faster gate, so that no edit can bring it back.
  auto small = tmap::test::sized_library();
  small.insert(small.rfind('}'), tmap::test::timed_cell("XORsmall", 4, 1, {"A", "B"}, {61.5, 61.5}, 0, "A^B"));
  auto text = small;
  text.insert(text.rfind('}'), tmap::test::timed_cell("XORbase", 8, 1, {"A", "B"}, {60.5, 60.5}, 0, "A^B"));
  const auto design = [&](const std::string& gate, Fixture& f) {
    const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("chain", "NAND2x1", {b, f.make("two", "INVx1", {f.make("one", "INVx1", {a})})}).connect_sink(f.top->get_output_pin("y0"));
    f.make("beside", gate, {a, b}).connect_sink(f.top->get_output_pin("y1"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  for (const bool aims : {false, true}) {
    Fixture f(2, text), g(2, small);
    Options opts;
    Cover_search search(design("XORbase", f), "top", f.inputs, std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text)), opts);
    ASSERT_FLOAT_EQ(search.initial().worst, -22);
    const auto trade = search.consider(design("XORsmall", g));
    ASSERT_TRUE(trade.keep) << trade.reason;
    if (aims) {
      search.work_towards({
          {"v", 40.F}
      });
    }
    const auto selection = std::move(search).finish();
    ASSERT_LT(selection.winner->endpoints.at("port:y1").setup, selection.base.endpoints.at("port:y1").setup);
    opts.covers = &selection;
    const auto result = optimize(g.library, "top", g.inputs, g.cells, g.seeds, opts);
    EXPECT_EQ(result.commits, 1U) << aims << result.report_json;
    EXPECT_FLOAT_EQ(result.after, -21.5);
  }
}

// Logic that is joined can turn out constant, and an endpoint behind it has no path any more. One that lost its driver has none
// either, and that mapping is no better however small it is.
TEST(Backsynth, AnotherMappingMayFindAnEndpointConstant) {
  const auto text = tmap::test::sized_library();
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  enum class Second : uint8_t { logic, constant, undriven };
  const auto design = [&](Second second, Fixture& f) {
    const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("first", "NAND2x1", {a, b}).connect_sink(f.top->get_output_pin("y0"));
    if (second == Second::logic) {
      f.make("second", "NAND2x1", {a, b}).connect_sink(f.top->get_output_pin("y1"));
    } else if (second == Second::constant) {
      gu::create_const(*f.top, *Dlop::create_integer(1)).connect_sink(f.top->get_output_pin("y1"));
    }
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  for (const auto second : {Second::logic, Second::constant, Second::undriven}) {
    Fixture f(2, text), g(2, text);
    f.inputs.sdc_text = "create_clock -name v -period 1\nset_output_delay -clock v 0 [all_outputs]\n";
    Cover_search search(design(Second::logic, f), "top", f.inputs, cells, {});
    EXPECT_EQ(search.compare(design(second, g)).wins, second == Second::constant) << static_cast<int>(second);
  }
}

TEST(Backsynth, ADesignThatMeetsItsClockOnlyLosesToASmallerOne) {
  // Name, area and delay against 400 ps, and whether it takes the place of the first one.
  const std::vector<std::tuple<std::string, double, double, bool>> gates{
      {  "ANDbase",    4, 380, false},
      { "ANDsmall",    3, 398,  true},
      {  "ANDlate",    3, 403,  true}, // the steps after this one gain more than that
      { "ANDlater",    3, 420, false},
      {"ANDslight", 3.98, 403, false}, // but not for nothing
      {  "ANDfast",  4.5, 300, false}
  };
  auto text = tmap::test::sized_library();
  for (const auto& [name, area, delay, wins] : gates) {
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, area, 1, {"A", "B"}, {delay, delay}, 0, "A&B"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate, Fixture& f) {
    f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
    f.inputs.io_load_ff = 0;
    f.color("region", gate, f.top->get_input_pin("a"), f.top->get_input_pin("b"), false).connect_sink(f.top->get_output_pin("y0"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  Fixture f(1, text);
  Cover_search search(design("ANDbase", f), "top", f.inputs, cells, {});
  for (const auto& [name, area, delay, wins] : gates) {
    Fixture other(1, text);
    EXPECT_EQ(search.compare(design(name, other)).wins, wins) << name;
  }
}

std::string fold_library(int unit_ps = 1) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library(unit_ps);
  text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {25, 25}, 1, "A&B") + timed_cell("OR2", 1, 1, {"A", "B"}, {25, 25}, 1, "A|B")
                                   + timed_cell("AO21", 2, 1, {"A", "B", "C"}, {5, 5, 5}, 1, "(A&B)|C"));
  return text;
}

// Two colors that each get smaller and faster with one cell in place of two.
class Finished_cells : public testing::Test {
protected:
  std::string text_ = fold_library();
  int unit_ps_ = 1;  // of the library and of the constraints
  void set_unit(int ps) { text_ = fold_library(unit_ps_ = ps); }
  const std::filesystem::path directory_ = std::filesystem::path(testing::TempDir()) / testing::UnitTest::GetInstance()->current_test_info()->name();
  void SetUp() override { std::filesystem::remove_all(directory_); }

  struct Design {
    Fixture f;
    Finished::Modules mapped;
    explicit Design(const std::string& text) : f(2, text, 6) {}
  };
  // `longer`: the logic of color `two` has one more gate. `folded`: this run found the better cell of both by itself.
  std::unique_ptr<Design> design(bool longer, bool folded = false) const {
    auto made = std::make_unique<Design>(text_);
    auto& f = made->f;
    f.inputs.time_unit_ps = unit_ps_;
    const auto build = [&](Fixture& to, bool fold) {
      for (const unsigned i : {0U, 1U}) {
        const std::string name = i ? "two" : "one";
        auto io = to.library.create_io(name);
        for (unsigned p = 0; p < 3; ++p) {
          io->add_input(std::string(1, static_cast<char>('a' + p)), p + 1);
        }
        io->add_output("y", 4);
        for (const auto* port : {"a", "b", "c", "y"}) {
          io->set_bits(port, 1);
        }
        auto top = to.top;
        to.top = io->create_graph();
        const auto a = to.top->get_input_pin("a"), b = to.top->get_input_pin("b"), c = to.top->get_input_pin("c");
        auto out = fold ? to.make("g0", "AO21", {a, b, c}) : to.make("g1", "OR2", {to.make("g0", "AND2", {a, b}), c});
        if (i && longer) {
          out = to.make("g2", "AND2", {out, a});
        }
        out.connect_sink(to.top->get_output_pin("y"));
        to.top = top;
        auto site = gu::create_typed_node(*top, Ntype_op::Sub);
        site.set_subnode(io);
        site.attr(hhds::attrs::name).set("u" + name);
        for (const char port : std::string("abc")) {
          top->get_input_pin(std::string(1, static_cast<char>(port + 3 * i))).connect_sink(site.create_sink_pin(std::string(1, port)));
        }
        auto wire = site.create_driver_pin("y");
        gu::set_ubits(wire, 1);
        wire.connect_sink(top->get_output_pin("y" + std::to_string(i)));
      }
    };
    Fixture mapper(2, text_, 6);
    build(mapper, false);
    made->mapped = Finished::digests(mapper.library);
    build(f, folded);
    return made;
  }
  Stats rounds(Design& d, unsigned count) const {
    Options options{.rounds = count};
    options.cache_directory = directory_.string();
    options.replay = Replay::adaptive;
    options.mapped = d.mapped;
    return optimize_cells(d.f.library, "top", d.f.inputs, d.f.cells, options);
  }
  static std::vector<std::string> cells(Design& d, const std::string& module) {
    std::vector<std::string> result;
    for (const auto node : d.f.library.find_io(module)->get_graph()->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        result.emplace_back(node.get_subnode_io()->get_name());
      }
    }
    std::ranges::sort(result);
    return result;
  }
};
using Cells = std::vector<std::string>;

TEST_F(Finished_cells, OnlyTheColorsThatChangedGoThroughTheRounds) {
  auto first = design(false);
  const auto cold = rounds(*first, 4);
  EXPECT_EQ(cold.edited, (std::set<std::string, std::less<>>{"one", "two"})) << cold.report_json;
  EXPECT_EQ(cold.replayed, 0U);
  EXPECT_FALSE(cold.recorded);
  ASSERT_EQ(cells(*first, "one"), Cells{"AO21"});

  auto same = design(false);
  const auto again = rounds(*same, 4);
  EXPECT_EQ(again.commits, 0U);
  EXPECT_EQ(again.cell_rounds, 0U);
  EXPECT_EQ(again.replayed, 3U) << "both colors and the top";
  EXPECT_TRUE(again.recorded);
  EXPECT_EQ(again.open_colors, 0U);
  EXPECT_EQ(again.after, cold.after);
  EXPECT_EQ(cells(*same, "two"), Cells{"AO21"});

  auto changed = design(true);
  const auto edit = rounds(*changed, 4);
  EXPECT_EQ(edit.replayed, 2U);
  EXPECT_EQ(edit.open_colors, 1U);
  EXPECT_EQ(edit.edited, (std::set<std::string, std::less<>>{"two"})) << edit.report_json;
  EXPECT_EQ(cells(*changed, "one"), Cells{"AO21"});
  EXPECT_EQ(cells(*changed, "two").size(), 2U);
}

// The caller then goes on another way, which must not find the netlists that it refused.
TEST_F(Finished_cells, ADesignThatTheCallerRefusesLeavesNoRecord) {
  rounds(*design(false), 4);
  for (const bool takes : {false, true}) {
    const auto changed = design(true);
    Options options{.rounds = 4};
    options.cache_directory = directory_.string();
    options.replay = Replay::adaptive;
    options.mapped = changed->mapped;
    std::vector<float> asked;
    options.accepts = [&](float worst) {
      asked.push_back(worst);
      return takes;
    };
    const auto edit = optimize_cells(changed->f.library, "top", changed->f.inputs, changed->f.cells, options);
    EXPECT_EQ(cells(*changed, "two").size(), 2U);
    ASSERT_FALSE(asked.empty());
    EXPECT_EQ(asked.back(), edit.after);
    const auto next = design(true);
    EXPECT_EQ(restore_finished(next->f.library, "top", next->f.inputs, options),
              takes ? (Finished::Names{"one", "top", "two"}) : (Finished::Names{"one", "top"}));
  }
}

// The steps in front of the rounds then have only the other colors to work on.
TEST_F(Finished_cells, TheColorsOfTheLastRunCanComeBackAheadOfTheRounds) {
  using Names = std::set<std::string, std::less<>>;
  Options options;
  options.cache_directory = directory_.string();
  options.replay = Replay::adaptive;
  const auto restored = [&](Design& d) {
    options.mapped = d.mapped;
    return restore_finished(d.f.library, "top", d.f.inputs, options);
  };
  EXPECT_EQ(restored(*design(false)), Names{}) << "no record yet";
  const auto first = design(false);
  rounds(*first, 4);

  // The same logic with different clock trees must enter realization again.
  options.fanout.clock_max = 3;
  EXPECT_EQ(restored(*design(false)), Names{});
  options.fanout.clock_max = 0;
  options.fanout.icg_fanout = 3;
  EXPECT_EQ(restored(*design(false)), Names{});
  options.fanout.icg_fanout = 0;
  auto marked = design(false);
  marked->f.inputs.wire.clock_buffers.insert("BUFx1");
  EXPECT_EQ(restored(*marked), Names{});

  const auto changed = design(true);
  EXPECT_EQ(restored(*changed), (Names{"one", "top"}));
  EXPECT_EQ(cells(*changed, "one"), Cells{"AO21"});
  EXPECT_EQ(cells(*changed, "two"), (Cells{"AND2", "AND2", "OR2"}));
  // They can still build a tree in a finished color. The rounds keep it.
  auto& f = changed->f;
  const auto top = f.top;
  f.top = f.library.find_io("one")->get_graph();
  const auto port = f.top->get_output_pin("y");
  const auto cell = port.get_driver_pin();
  port.del_sink(cell);
  f.make("tree", "BUFx1", {cell}).connect_sink(port);
  f.top = top;
  options.rounds = 4;
  options.finished.modules = {"one", "top"};
  const auto edit = optimize_cells(f.library, "top", f.inputs, f.cells, options);
  EXPECT_EQ(edit.replayed, 2U);
  EXPECT_EQ(edit.edited, Names{"two"}) << edit.report_json;
  EXPECT_EQ(cells(*changed, "one"), (Cells{"AO21", "BUFx1"}));

  options.finished = {};
  options.edited = {"one"};  // this run has something else for it
  const auto better = design(true);
  EXPECT_EQ(restored(*better), (Names{"top", "two"}));
  EXPECT_EQ(cells(*better, "one"), (Cells{"AND2", "OR2"}));
}

// The search of the last run changed `one` and the top together. This one goes on without a search.
TEST_F(Finished_cells, ADesignThatGoesOnWithoutASearchTakesBackItsEdits) {
  Options options{.rounds = 4};
  options.cache_directory = directory_.string();
  options.mapper_directory = directory_.string() + "/mapper";
  options.replay = Replay::adaptive;
  const auto first = design(false);
  options.mapped = first->mapped;
  Finished::save_mapper(options.mapper_directory, first->f.library, "top", options.mapped);
  Finished::crossed(options.mapped, {
                                        {"one", {7, 1}},
                                        {"top", {7, 0}}
  });
  optimize_cells(first->f.library, "top", first->f.inputs, first->f.cells, options);

  for (const bool longer : {false, true}) {
    const auto now = design(longer);
    options.mapped = now->mapped;
    EXPECT_EQ(restore_finished(now->f.library, "top", now->f.inputs, options), longer ? Finished::Names{} : Finished::Names{"two"});
    const auto carried = carry_finished(now->f.library, "top", now->f.inputs, now->f.cells, options);
    EXPECT_EQ(carried.part.modules, longer ? (Finished::Names{"one", "top"}) : (Finished::Names{"one", "top", "two"}));
    EXPECT_EQ(cells(*now, "one"), Cells{"AO21"});
    EXPECT_EQ(options.mapped.at("one").edits, 7U) << "the rounds then find it unchanged, and the next run too";
    options.finished = carried.part;
    const auto rounds = optimize_cells(now->f.library, "top", now->f.inputs, now->f.cells, options);
    EXPECT_EQ(rounds.replayed, carried.part.modules.size());
    EXPECT_EQ(rounds.edited, Finished::Names{});
    EXPECT_EQ(cells(*now, "two"), longer ? (Cells{"AND2", "AO21"}) : Cells{"AO21"}) << "the gate of the last run and the one that the edit added";
    options.finished = {};
  }
  // The other way round the edits have nobody to work with: `one` changed. So the top is as this run mapped it.
  auto other = design(false);
  other->mapped.at("one").mapped = "another";
  options.mapped = other->mapped;
  EXPECT_EQ(carry_finished(other->f.library, "top", other->f.inputs, other->f.cells, options).part.modules, Finished::Names{});
}

// All paths get slower, by a heavier output load. The colors have the logic of the last run. Only a missed clock is worth another search.
TEST_F(Finished_cells, ASlowerColorThatMeetsTheClockStaysAsItIs) {
  for (const bool meets : {true, false}) {
    std::filesystem::remove_all(directory_);
    for (const bool heavy : {false, true}) {
      const auto d = design(false);
      d->f.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", meets ? 40 : 4);
      d->f.inputs.io_load_ff = heavy ? 9 : 1;
      const auto stats = rounds(*d, 4);
      EXPECT_EQ(stats.after >= 0, meets) << stats.after;
      EXPECT_EQ(stats.replayed, heavy ? 3U : 0U);
      EXPECT_EQ(stats.reopened, heavy && !meets ? 2U : 0U) << stats.report_json;
    }
  }
}

// The path takes 6 units of time and misses its clock. A heavier load makes it slower by what it adds.
TEST_F(Finished_cells, AColorReopensWhenItLostAShareOfTheCriticalPath) {
  for (const int unit : {1, 100}) {
    set_unit(unit);
    const auto reopened = [&](std::initializer_list<double> loads) {  // of the last of these runs
      std::filesystem::remove_all(directory_);
      Stats stats;
      for (const auto load : loads) {
        const auto d = design(false);
        d->f.inputs.sdc_text = "create_clock -name v -period 4\nset_output_delay -clock v 0 [all_outputs]\n";
        d->f.inputs.io_load_ff = load;
        stats = rounds(*d, 4);
      }
      EXPECT_EQ(stats.replayed, 3U);
      return stats.reopened;
    };
    SCOPED_TRACE(unit);
    EXPECT_EQ(reopened({1, 1.5}), 2U);
    EXPECT_EQ(reopened({1, 1.04}), 0U);
    EXPECT_EQ(reopened({1, 1.04, 1.08}), 2U) << "small losses add up until the next search";
  }
}

TEST_F(Finished_cells, ARunThatFoundSomethingBetterKeepsIt) {
  auto first = design(false);
  rounds(*first, 0);  // records the slow cells of both colors
  auto better = design(false, true);
  better->mapped.erase("two");
  const auto result = rounds(*better, 0);
  EXPECT_EQ(cells(*better, "one"), Cells{"AO21"});
  EXPECT_EQ(result.replayed, 0U);
  EXPECT_EQ(result.after, result.before);
}

// The output of a memory belongs to no cell. The module around the memory has the buffer in front of its readers, and it needs
// that only while one of them is an inverter. The last run had none, and its netlist of the module has no buffer.
TEST_F(Finished_cells, AMemoryKeepsTheBufferThatAnEditedReaderNeeds) {
  const auto memory = [&](bool inverts, bool buffered) {
    auto made = std::make_unique<Design>(text_);
    auto& f = made->f;
    const auto top = f.top;
    auto bits = gu::create_typed_node(*top, Ntype_op::Memory);
    bits.attr(hhds::attrs::name).set("bits");
    auto word = bits.create_driver_pin(0);
    gu::set_ubits(word, 1);
    const auto read = buffered ? f.make("shield", "BUFx1", {word}) : word;
    for (const unsigned i : {0U, 1U}) {
      const std::string name = i ? "two" : "one";
      auto io = f.library.create_io(name);
      io->add_input("a", 1);
      io->add_input("b", 2);
      io->add_output("y", 3);
      for (const auto* port : {"a", "b", "y"}) {
        io->set_bits(port, 1);
      }
      f.top = io->create_graph();
      auto a = f.top->get_input_pin("a");
      const auto b = f.top->get_input_pin("b");
      if (!i && inverts) {
        a = f.make("g0", "INVx1", {a});
      }
      f.make("g1", "AND2", {a, b}).connect_sink(f.top->get_output_pin("y"));
      f.top = top;
      auto site = gu::create_typed_node(*top, Ntype_op::Sub);
      site.set_subnode(io);
      site.attr(hhds::attrs::name).set("u" + name);
      read.connect_sink(site.create_sink_pin("a"));
      top->get_input_pin("a").connect_sink(site.create_sink_pin("b"));
      auto wire = site.create_driver_pin("y");
      gu::set_ubits(wire, 1);
      wire.connect_sink(top->get_output_pin("y" + std::to_string(i)));
    }
    // The mapper leaves the module around the memory as it was. The fanout step adds the buffer.
    made->mapped = {
        {"top",                       {.mapped = "same"}},
        {"one", {.mapped = inverts ? "edited" : "first"}},
        {"two",                       {.mapped = "same"}}
    };
    return made;
  };
  Options options{.rounds = 0};
  options.cache_directory = directory_.string();
  options.replay = Replay::adaptive;
  options.max_fanout = 16;
  options.fanout = {.color_edges = true, .direct_data = true};
  const auto broken = [&](Design& d) {
    return tmap::check_design_fanout(*d.f.library.find_io("top")->get_graph(), d.f.inputs, d.f.cells, options.max_fanout, options.fanout).broken.size();
  };
  EXPECT_EQ(broken(*memory(true, false)), 1U);
  for (const bool inverts : {false, true}) {
    auto design = memory(inverts, inverts);
    ASSERT_EQ(broken(*design), 0U);
    options.mapped = design->mapped;
    const auto stats = optimize_cells(design->f.library, "top", design->f.inputs, design->f.cells, options);
    EXPECT_EQ(stats.recorded, inverts);
    EXPECT_EQ(broken(*design), 0U);
    EXPECT_EQ(cells(*design, "top").size(), inverts ? 3U : 2U);
  }
}

TEST(Backsynth, FinalCellChoicesUsePublishedWireScaleEvenWhenAreaShrinks) {
  Fixture f(1);
  f.make("out", "INVx2", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  f.inputs.wire.cap_ff_um = 1;
  f.inputs.wire.fanout_um[1] = 1;
  const Options options{.mode = Mode::cells};
  Stats counts;
  Timer timer(*f.top, f.inputs, f.cells, options, counts);
  ASSERT_GT(timer.initial.wire_cap_ff, 0);
  const auto measured = timer.measure(*f.top, timer.initial.area / 2);
  EXPECT_DOUBLE_EQ(measured.wire_cap_ff, timer.initial.wire_cap_ff);
  EXPECT_EQ(measured.worst, timer.initial.worst);
}

TEST(Backsynth, CoversRetainOriginalWireScaleThroughPublication) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("INVbig", 8, 1, {"A"}, {9}, 3, "!A"));
  auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto circuit = [&](const std::string& type) {
    Fixture f(1, text);
    f.make("out", type, {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  Fixture f(1, text);
  auto& in = f.inputs;
  in.io_load_ff = 10;
  in.wire.cap_ff_um = 1;
  in.wire.fanout_um[1] = 1;
  Options opts;
  opts.rounds = 0;
  opts.calls = 8;
  Cover_search search(circuit("INVx1"), "top", in, cells, opts);
  auto big = circuit("INVbig");
  Stats counts;
  Timer nominal(*big->find_io("top")->get_graph(), in, *cells, opts, counts);
  ASSERT_GT(nominal.initial.worst, search.initial().worst);
  auto slow = search.consider(circuit("INVbig"));
  EXPECT_FALSE(slow.keep);
  EXPECT_LT(slow.wns, search.initial().worst);
  auto fast = search.consider(circuit("INVx2"));
  ASSERT_TRUE(fast.keep);
  auto selection = std::move(search).finish();
  ASSERT_TRUE(selection.winner);
  EXPECT_GT(selection.base.wire_cap_ff, 0);
  EXPECT_DOUBLE_EQ(selection.winner->wire_cap_ff, 2 * selection.base.wire_cap_ff);
  opts.covers = &selection;
  auto chosen = circuit("INVx2");
  auto result = optimize(*chosen, "top", in, *cells, f.seeds, opts);
  EXPECT_EQ(result.before, fast.wns);
  EXPECT_EQ(result.after, fast.wns);
  EXPECT_EQ(result.calls, selection.calls + 2);
  EXPECT_LE(result.calls, opts.calls);
  EXPECT_THROW(optimize(*big, "top", in, *cells, f.seeds, opts), std::runtime_error);
}

// The first mapping can find a register constant that a cover still computes. That is one more path in the sums. A cover without
// an endpoint of the first mapping hides a check.
TEST(Backsynth, ACoverMayComputeARegisterThatTheFirstOneFoundConstant) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), kFlopCell);
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  const auto design = [&](const std::string& gate, bool state, Fixture& f) {
    f.inputs.sdc_text = "create_clock -name a -period 40 [get_ports a]\nset_output_delay -clock a 0 [all_outputs]\n";
    f.inputs.io_load_ff = 10;
    const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("first", gate, {b}).connect_sink(f.top->get_output_pin("y0"));
    if (state) {
      auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
      node.set_subnode(flop_master(f.library));
      node.attr(hhds::attrs::name).set("state");
      a.connect_sink(node.create_sink_pin("CLK"));
      b.connect_sink(node.create_sink_pin("D"));
      auto q = node.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      q.connect_sink(f.top->get_output_pin("y1"));
    } else {
      gu::create_const(*f.top, *Dlop::create_integer(1)).connect_sink(f.top->get_output_pin("y1"));
    }
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  for (const bool adds : {true, false}) {
    Fixture f(2, text), g(2, text);
    auto first = design("INVx1", !adds, f);
    Cover_search search(std::move(first), "top", f.inputs, cells, {});
    const auto cover = search.consider(design("INVx2", adds, g));
    EXPECT_EQ(cover.coverage, !adds) << cover.reason;
    EXPECT_EQ(cover.keep, adds) << cover.reason;
  }
}

// Unnamed state is called by its node id, which another cover of the same design gives to something else.
TEST(Backsynth, UnnamedStateKeepsItsEndpointAcrossCovers) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), kFlopCell);
  const auto endpoints = [&](std::vector<std::string> names) {
    Fixture f(static_cast<unsigned>(names.size()), text);
    f.inputs.sdc_text = "create_clock -name a -period 40 [get_ports a]\nset_output_delay -clock a 0 [all_outputs]\n";
    const auto master = flop_master(f.library);
    for (size_t i = 0; i < names.size(); ++i) {
      auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
      node.set_subnode(master);
      node.attr(hhds::attrs::name).set(names[i]);
      f.top->get_input_pin("a").connect_sink(node.create_sink_pin("CLK"));
      f.top->get_input_pin("b").connect_sink(node.create_sink_pin("D"));
      auto q = node.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      q.connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
    }
    Options opts;
    opts.rounds = 0;
    Stats counts;
    Timer timer(*f.top, f.inputs, f.cells, opts, counts);
    std::vector<std::string> found;
    for (const auto& [name, e] : timer.initial.endpoints) {
      if (!name.starts_with("port:")) {
        found.push_back(name);
      }
    }
    std::ranges::sort(found);
    return found;
  };
  const auto base = endpoints({"latch_31", "u.flop_7", "u.flop_12", "count_3"});
  EXPECT_EQ(base, (std::vector<std::string>{"count_3:D", "latch#0:D", "u.flop#0:D", "u.flop#1:D"}));
  EXPECT_EQ(endpoints({"latch_40", "u.flop_9", "u.flop_100", "count_3"}), base);
  EXPECT_EQ(endpoints({"__flat___sub_20.push_credit[0]"}), endpoints({"__flat___sub_38.push_credit[0]"}));
  EXPECT_EQ(endpoints({"a.__flat___sub_20.flag", "b.__flat___sub_40.flag"}), endpoints({"a.flag", "b.flag"}));
  EXPECT_EQ(endpoints({"__flat___sub_20.flag", "__flat___sub_40.flag"}), (std::vector<std::string>{"__flat___sub_20.flag:D", "__flat___sub_40.flag:D"}));
}

// A clock gate made of logic is cells of a region, which every cover numbers again. The check in it has the name of what it
// clocks, and the checks in front of the same registers count as one.
TEST(Backsynth, AGateOfLogicKeepsItsEndpointAcrossCovers) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), kFlopCell);
  text.insert(text.rfind('}'), R"lib(
    cell(LATCH) {
      area : 3;
      latch(IQ, IQN) { enable : "CLK"; data_in : "D"; }
      pin(CLK) { direction : input; capacitance : 1; clock : true; }
      pin(D) { direction : input; capacitance : 1;
        timing() { related_pin : "CLK"; timing_type : setup_falling;
          rise_constraint(scalar) { values("1"); } fall_constraint(scalar) { values("1"); } }
      }
      pin(Q) { direction : output; function : "IQ";
        timing() { related_pin : "CLK"; timing_type : rising_edge;
          cell_rise(scalar) { values("2"); } cell_fall(scalar) { values("2"); }
          rise_transition(scalar) { values("1"); } fall_transition(scalar) { values("1"); } }
        timing() { related_pin : "D"; timing_sense : positive_unate;
          cell_rise(scalar) { values("2"); } cell_fall(scalar) { values("2"); }
          rise_transition(scalar) { values("1"); } fall_transition(scalar) { values("1"); } }
      }
    })lib");
  for (const auto& [name, delay] : {
           std::pair{ "AND10",  10},
           {"BUF100", 100},
           {"BUF200", 200}
  }) {
    const bool gate = delay == 10;
    text.insert(text.rfind('}'), tmap::test::timed_cell(name, 1, 1, gate ? std::vector<std::string>{"A", "B"} : std::vector<std::string>{"A"},
                                                        std::vector<double>(gate ? 2 : 1, delay), 0, gate ? "A&B" : "A"));
  }
  const auto cells = std::make_shared<tmap::Match_library>(tmap::test::timed_library_of(text));
  // One gate for each enable, one after the other. The clock behind them goes to two registers or latches.
  const auto design = [&](Fixture& f, const std::vector<std::string>& enables, int id, std::string_view state = "DFF") {
    f.inputs.sdc_text = "create_clock -name a -period 400 [get_ports a]\nset_input_delay -clock a 0 [get_ports b]\nset_output_delay -clock a 0 [all_outputs]\n";
    f.inputs.io_load_ff = 0;
    auto clock = f.top->get_input_pin("a");
    const auto b = f.top->get_input_pin("b");
    for (const auto& type : enables) {
      const auto enable = f.make(std::format("g{}", ++id), type, {b});
      clock = f.make(std::format("g{}", ++id), "AND10", {clock, enable});
    }
    const auto master = flop_master(f.library, state);
    for (const auto& [name, output] : {
             std::pair{"second", "y0"},
             { "first", "y1"}
    }) {
      auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
      node.set_subnode(master);
      node.attr(hhds::attrs::name).set(name);
      clock.connect_sink(node.create_sink_pin("CLK"));
      b.connect_sink(node.create_sink_pin("D"));
      auto q = node.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      q.connect_sink(f.top->get_output_pin(output));
    }
    auto lib = std::make_unique<hhds::GraphLibrary>();
    EXPECT_TRUE(copy_with_callees(*lib, f.library, "top"));
    return lib;
  };
  const auto checks = [&](const std::vector<std::string>& enables, int id, std::string_view state = "DFF") {
    Fixture f(2, text);
    const auto lib = design(f, enables, id, state);
    Options opts;
    opts.rounds = 0;
    Stats counts;
    Timer timer(*f.top, f.inputs, f.cells, opts, counts);
    std::map<std::string, float> found;
    for (const auto& [name, e] : timer.initial.endpoints) {
      if (!name.starts_with("port:")) {
        found.emplace(name, e.setup);
      }
    }
    return found;
  };
  const auto names = [](const std::map<std::string, float>& found) {
    std::vector<std::string> keys;
    for (const auto& [name, slack] : found) {
      keys.push_back(name);
    }
    return keys;
  };
  const auto early = checks({"BUF100"}, 0), late = checks({"BUF200"}, 40);
  EXPECT_EQ(names(early), (std::vector<std::string>{"first:D", "first:gate", "second:D"}));
  EXPECT_EQ(names(late), names(early));
  EXPECT_EQ(names(checks({"BUF100"}, 7, "LATCH")), names(early));
  EXPECT_NEAR(early.at("first:gate") - late.at("first:gate"), 100, 1);
  for (const auto& both : {checks({"BUF200", "BUF100"}, 0), checks({"BUF100", "BUF200"}, 0)}) {
    EXPECT_EQ(names(both), names(early));
    EXPECT_NEAR(both.at("first:gate"), late.at("first:gate"), 1) << "the tightest of the two";
  }

  // So a cover with another gate is compared with the first one.
  Fixture f(2, text), g(2, text);
  Cover_search search(design(f, {"BUF200", "BUF200"}, 0), "top", f.inputs, cells, {});
  const auto cover = search.consider(design(g, {"BUF100"}, 7));
  EXPECT_TRUE(cover.keep) << cover.reason;
}

TEST(Backsynth, MovingAFanoutViolationToAnotherDriverIsANewViolation) {
  const auto build = [](Fixture& f, unsigned left_loads) {
    const auto left = f.make("left", "INVx1", {f.top->get_input_pin("a")});
    const auto right = f.make("right", "INVx1", {f.top->get_input_pin("b")});
    for (unsigned i = 0; i < 4; ++i) {
      f.make("sink" + std::to_string(i), "INVx1", {i < left_loads ? left : right}).connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
    }
  };
  Fixture first(4), moved(4), repaired(4);
  build(first, 3);
  build(moved, 1);
  build(repaired, 2);
  Options options{.mode = Mode::cells, .max_fanout = 2};
  Stats stats;
  Timer timer(*first.top, first.inputs, first.cells, options, stats);
  const auto before = timer.broken_drivers();
  ASSERT_EQ(before.size(), 1U);
  EXPECT_TRUE(timer.new_fanout_violations(before, first.top.get()).empty());
  EXPECT_TRUE(timer.new_fanout_violations(before, repaired.top.get()).empty());
  EXPECT_EQ(timer.new_fanout_violations(before, moved.top.get()).size(), 1U);
  EXPECT_TRUE(timer.new_fanout_violations(before).empty());
  timer.measure(*moved.top);
  EXPECT_EQ(timer.broken_drivers().size(), before.size());
  EXPECT_EQ(timer.new_fanout_violations(before).size(), 1U);
}

// A flop may drive several loads of another color directly while none of them is a buffer or an inverter. The best
// edit here makes one an inverter. Its trial refuses it, so the batch it would have been in lands whole.
// `broken`: there is an inverter from the start. No edit is to blame for that, and none is refused.
TEST(Backsynth, OneIllegalCellEditDoesNotHoldBackTheOthers) {
  constexpr unsigned others = 48;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), kFlopCell);
  text.insert(text.rfind('}'), tmap::test::timed_cell("INVslow", 1, 1, {"A"}, {25}, 4, "!A")
                                   + tmap::test::timed_cell("ANDN", 4, 1, {"A", "B"}, {100, 100}, 4, "!A&B")
                                   + tmap::test::timed_cell("AND2", 1, 1, {"A", "B"}, {5, 5}, 4, "A&B"));
  for (const auto& [ruled, broken] : {
           std::pair{ true, false},
           std::pair{false, false},
           std::pair{ true,  true}
  }) {
    SCOPED_TRACE(std::format("ruled {} broken {}", ruled, broken));
    Fixture f(others + 3, text);
    f.inputs.sdc_text = "create_clock -name a -period 5 [get_ports a]\nset_output_delay -clock a 0 [all_outputs]\n";
    const auto b = f.top->get_input_pin("b");
    auto flop = gu::create_typed_node(*f.top, Ntype_op::Sub);
    flop.set_subnode(flop_master(f.library));
    flop.attr(hhds::attrs::name).set("state");
    gu::set_color(flop, 1);
    f.top->get_input_pin("a").connect_sink(flop.create_sink_pin("CLK"));
    b.connect_sink(flop.create_sink_pin("D"));
    auto q = flop.create_driver_pin("Q");
    gu::set_ubits(q, 1);
    const auto gate = [&](std::string name, std::string type, std::vector<hhds::Pin_class> from, unsigned output) {
      auto out = f.make(std::move(name), std::move(type), std::move(from));
      gu::set_color(out.get_master_node(), 2);
      out.connect_sink(f.top->get_output_pin("y" + std::to_string(output)));
    };
    gate("late", "ANDN", {q, b}, 0);  // faster and smaller as an inverter and AND2
    gate("both", "NAND2x1", {q, b}, 1);
    gate("other", broken ? "INVx1" : "AND2", broken ? std::vector{q} : std::vector{b, b}, others + 2);
    for (unsigned i = 0; i < others; ++i) {
      gate("slow" + std::to_string(i), "INVslow", {b}, i + 2);
    }
    Options options{.mode = Mode::cells};
    options.rounds = 8;
    options.max_fanout = 64;
    options.fanout = {.color_edges = ruled, .direct_data = true};
    const auto count = [&](std::string_view type) {
      unsigned n = 0;
      for (auto node : f.library.find_io("top")->get_graph()->body().nodes()) {
        n += gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io()->get_name() == type;
      }
      return n;
    };
    ASSERT_EQ(tmap::check_design_fanout(*f.top, f.inputs, f.cells, options.max_fanout, options.fanout).broken.size(), broken ? 1U : 0U);
    const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
    EXPECT_EQ(count("ANDN"), ruled && !broken ? 1u : 0u) << stats.report_json;
    EXPECT_EQ(stats.rejected, 0u) << stats.report_json;
    EXPECT_EQ(count("INVslow"), 0u) << stats.report_json;
    const auto after = f.library.find_io("top")->get_graph();
    EXPECT_EQ(tmap::check_design_fanout(*after, f.inputs, f.cells, options.max_fanout, options.fanout).broken.size(), broken ? 1U : 0U);
  }
}

// A chain of three gates sets the speed. Next to it are strong inverters that nothing needs to be strong.
TEST(Backsynth, EveryCellGetsATurnToShrink) {
  constexpr unsigned others = 40;
  const auto shrink = [&](unsigned period, bool sweeps = true) {
    SCOPED_TRACE(period);
    Fixture f(others + 1);
    f.inputs.sdc_text = std::format("create_clock -name v -period {}\nset_output_delay -clock v 0 [all_outputs]\n", period);
    const auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    auto late = a;
    for (unsigned i = 0; i < 3; ++i) {
      late = f.make("late" + std::to_string(i), "NAND2x2", {b, late});
    }
    late.connect_sink(f.top->get_output_pin("y0"));
    for (unsigned i = 0; i < others; ++i) {
      f.make("early" + std::to_string(i), "INVx4", {b}).connect_sink(f.top->get_output_pin("y" + std::to_string(i + 1)));
    }
    Options options{.mode = Mode::cells};
    options.rounds = 16;
    options.match_window_percent = 10;
    options.cell_sweeps = sweeps;
    const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
    std::map<std::string, unsigned, std::less<>> count;
    for (auto node : f.library.find_io("top")->get_graph()->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        ++count[std::string(node.get_subnode_io()->get_name())];
      }
    }
    const unsigned turns = sweeps ? others : 31;  // without the sweeps, the inverters on the 32 slowest paths
    EXPECT_EQ(count["INVx1"], turns) << stats.report_json;
    EXPECT_EQ(count["INVx4"], others - turns);
    return std::pair{stats, count["NAND2x2"]};
  };
  // Out of reach: the slowest path keeps its strength and its speed.
  const auto [missed, strong] = shrink(20);
  EXPECT_LT(missed.after, 0);
  EXPECT_GE(missed.after, missed.before);
  EXPECT_GT(strong, 0u);
  // Met with room: the chain shrinks as well, and leaves a tenth of the period.
  const auto [met, left] = shrink(400);
  EXPECT_EQ(left, 0u);
  EXPECT_GE(met.after, 40);
  shrink(20, false);
}

TEST(Backsynth, TwoClockSweepShrinksCellsOutsideTheSlowestPaths) {
  Fixture f(41);
  f.inputs.sdc_text = R"(create_clock -name fast -period 20
create_clock -name slow -period 100
set_input_delay -clock fast 0 [get_ports a]
set_input_delay -clock slow 0 [get_ports b]
set_output_delay -clock fast 0 [get_ports y0]
)";
  f.make("fixed", "BUFx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  for (unsigned i = 1; i <= 40; ++i) {
    const auto y = std::format("y{}", i);
    f.inputs.sdc_text += std::format("set_output_delay -clock slow 0 [get_ports {}]\n", y);
    f.make("early" + y, "INVx4", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin(y));
  }
  Options options{.mode = Mode::cells};
  options.rounds = 16;
  options.match_window_percent = 10;
  const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  EXPECT_FLOAT_EQ(stats.after, stats.before);
  EXPECT_DOUBLE_EQ(stats.area_before - stats.area_after, 40 * 3) << stats.report_json;
}

TEST(Backsynth, AreaSweepKeepsTheDriveOfALoadedOutputBuffer) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("BUFx4", 8, 4, {"A"}, {20}, 1, "A"));
  Fixture f(2, text);
  f.inputs.sdc_text = "create_clock -name v -period 2000\nset_output_delay -clock v 0 [all_outputs]\nset_load 100 [get_ports y0]\n";
  f.make("pad", "BUFx4", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  f.make("early", "INVx4", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y1"));
  Options options{.mode = Mode::cells};
  options.rounds = 16;
  const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  EXPECT_FLOAT_EQ(stats.after, stats.before);
  EXPECT_DOUBLE_EQ(stats.area_before - stats.area_after, 3) << stats.report_json;
}

// The weakest inverter may not drive the output load. The others may, so each of the strong ones stops above it. One batch
// holds them all, and it would land for none of them if a trial did not look at the limits.
TEST(Backsynth, AnEditBeyondAnElectricalLimitDoesNotHoldBackTheOthers) {
  constexpr unsigned others = 40;
  auto text = tmap::test::sized_library();
  const auto output = text.find("direction : output;", text.find("cell(INVx1)"));
  text.insert(output, "max_capacitance : 5; ");
  Fixture f(others, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 12;
  for (unsigned i = 0; i < others; ++i) {
    f.make("early" + std::to_string(i), "INVx4", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
  }
  Options options{.mode = Mode::cells};
  options.rounds = 16;
  options.match_window_percent = 10;
  const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  unsigned shrunk = 0;
  for (auto node : f.library.find_io("top")->get_graph()->body().nodes()) {
    shrunk += gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io()->get_name() == "INVx2";
  }
  EXPECT_EQ(shrunk, others) << stats.report_json;
}

// Every strength drives the output load beyond its limit, a weaker one by more. The area it saves does not pay for that.
TEST(Backsynth, AnEditDoesNotTakeANetFurtherBeyondItsLimit) {
  constexpr unsigned outputs = 8;
  auto text = tmap::test::sized_library();
  for (const auto& [cell, limit] : {
           std::pair{"cell(INVx1)",  5},
           std::pair{"cell(INVx2)",  8},
           std::pair{"cell(INVx4)", 10}
  }) {
    text.insert(text.find("direction : output;", text.find(cell)), std::format("max_capacitance : {}; ", limit));
  }
  Fixture f(outputs, text);
  f.inputs.sdc_text = "create_clock -name v -period 400\nset_output_delay -clock v 0 [all_outputs]\n";
  f.inputs.io_load_ff = 12;
  for (unsigned i = 0; i < outputs; ++i) {
    f.make("early" + std::to_string(i), "INVx4", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
  }
  Options options{.mode = Mode::cells};
  options.rounds = 16;
  options.match_window_percent = 10;
  const auto stats = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  EXPECT_EQ(stats.commits, 0u) << stats.report_json;
}

TEST(Backsynth, SharedParentVsSeparateDefinitions) {
  // One round. A shared parent applies one proved edit to both tied paths. Two specialized definitions take one
  // edit each, and the round commits both.
  for (bool together : {false, true}) {
    Fixture f(2, fold_library(), 6);
    auto top = f.top;
    for (unsigned i = 0; i < 2; ++i) {
      auto suffix = std::to_string(together ? 0 : i);
      auto io = f.library.find_io("pair" + suffix);
      if (!io) {
        io = f.library.create_io("pair" + suffix);
        io->add_input("a", 1);
        io->add_input("b", 2);
        io->add_input("c", 3);
        io->add_output("y", 4);
        for (auto port : {"a", "b", "c", "y"}) {
          io->set_bits(port, 1);
        }
        f.top = io->create_graph();
        auto product = f.color("A" + suffix, "AND2", f.top->get_input_pin("a"), f.top->get_input_pin("b"), false);
        f.color("B" + suffix, "OR2", product, f.top->get_input_pin("c"), false).connect_sink(f.top->get_output_pin("y"));
        f.top = top;
      }
      auto site = gu::create_typed_node(*top, Ntype_op::Sub);
      site.set_subnode(io);
      site.attr(hhds::attrs::name).set("u" + std::to_string(i));
      for (char c : std::string("abc")) {
        top->get_input_pin(std::string(1, static_cast<char>(c + 3 * i))).connect_sink(site.create_sink_pin(std::string(1, c)));
      }
      auto out = site.create_driver_pin("y");
      gu::set_ubits(out, 1);
      out.connect_sink(top->get_output_pin("y" + std::to_string(i)));
    }
    Options opts;
    opts.rounds = 1;
    auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
    EXPECT_EQ(result.crossed, together ? 1u : 2u) << result.report_json;
    EXPECT_EQ(result.boundary.ports, together ? 2u : 4u);
    EXPECT_GT(result.tns_after, result.tns_before);
    EXPECT_GT(result.after, 0);
    EXPECT_EQ(result.tns_after, 0);
  }
}

TEST(Backsynth, AdaptiveReplayRequiresStableTiming) {
  Options options;
  options.cache_directory = (std::filesystem::path(testing::TempDir()) / "adaptive").string();
  options.replay = Replay::adaptive;
  options.rounds = 1;
  const auto run = [&](std::string_view variation) {
    Fixture f(variation == "coverage" ? 3 : 2, fold_library(), 4);
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b"), c = f.top->get_input_pin("c");
    // Folding across A and B moves the critical path to the independent inverter.
    auto product = f.color("A", "AND2", a, b, variation == "changed");
    f.color("B", "OR2", product, c, false).connect_sink(f.top->get_output_pin("y0"));
    auto source = variation == "path" ? a : f.top->get_input_pin("d");
    f.make("neighbor", "INVx1", {source}).connect_sink(f.top->get_output_pin("y1"));
    if (variation == "coverage") {
      f.make("added", "INVx1", {b}).connect_sink(f.top->get_output_pin("y2"));
    }
    if (variation == "clock") {
      f.inputs.sdc_text = "create_clock -name v -period 41\nset_output_delay -clock v 0 [all_outputs]\n";
    }
    if (variation == "load") {
      f.inputs.io_load_ff = 2;
    }
    auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
    EXPECT_LE(result.calls, result.call_limit);
    EXPECT_LE(result.call_limit, options.calls);
    return result;
  };
  const auto cold = run("");
  ASSERT_EQ(cold.stored, 1u) << cold.report_json;
  EXPECT_EQ(cold.call_limit, options.calls);
  EXPECT_EQ(cold.budget_reason, "no_edits");
  const auto warm = run("");
  ASSERT_EQ(warm.replayed, 1u);
  EXPECT_EQ(warm.budget_reason, "stable");
  // The replay is the only measurement before the search: the timer already holds the seed.
  EXPECT_EQ(warm.call_limit, 2 + (options.calls - 2) / 4);
  EXPECT_EQ(warm.after, cold.after);

  // Keep using the same journal for every invalidation.
  options.rounds = 0;
  for (const auto& [variation, reason] : {
           std::pair{   "clock",  "constraints"},
           {    "path", "path_changed"},
           {    "load",     "wns_loss"},
           { "changed",      "partial"},
           {"coverage",     "coverage"}
  }) {
    const auto result = run(variation);
    EXPECT_EQ(result.budget_reason, reason) << variation << result.report_json;
    EXPECT_EQ(result.call_limit, options.calls);
  }
  options.max_area = 0.5;
  const auto refused = run("");
  EXPECT_TRUE(refused.reverted);
  EXPECT_EQ(refused.budget_reason, "rejected");
  EXPECT_EQ(refused.call_limit, options.calls);
  options.max_area = 0;
  options.calls = 8;
  EXPECT_EQ(run("").call_limit, options.calls);
}

TEST(Backsynth, CrossColorFoldAndAtomicReplay) {
  auto text = fold_library();
  for (std::string_view mode : {"write", "read", "packed", "repeated"}) {
    const bool packed = mode == "packed";
    const bool shared = mode != "write";
    Options opts;
    opts.rounds = 1;
    opts.cache_directory = (std::filesystem::path(testing::TempDir()) / mode).string();
    for (int pass = 0; pass < (packed ? 7 : 6); ++pass) {
      SCOPED_TRACE(testing::Message() << mode << "/" << pass);
      Fixture f(shared ? 2 : 1, text, 3);
      auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b"), c = f.top->get_input_pin("c");
      for (auto port : {"a", "b", "c"}) {
        f.top->get_io()->set_bits(port, 1);
      }
      auto product = f.color("A", "AND2", a, b, pass == 2);
      if (packed) {
        // A.z → {product, a} → wrapper.bus[1] → B.x. Keep bit 0 live.
        // Pass 6 moves the same signal to bit 0, changing only the route.
        auto wrapper = f.library.create_io("wrapper");
        wrapper->add_input("bus", 1);
        wrapper->add_input("side", 2);
        wrapper->add_output("out", 3);
        wrapper->set_bits("bus", 2);
        wrapper->set_bits("side", 1);
        wrapper->set_bits("out", 1);
        auto parent = f.top;
        f.top = wrapper->create_graph();
        auto select = gu::create_get_mask(*f.top, f.top->get_input_pin("bus"), pass == 4 || pass == 6 ? 0 : 1).create_driver_pin(0);
        gu::set_ubits(select, 1);
        f.color("B", "OR2", select, f.top->get_input_pin("side"), pass == 3).connect_sink(f.top->get_output_pin("out"));
        f.top = parent;
        auto site = gu::create_typed_node(*parent, Ntype_op::Sub);
        site.set_subnode(wrapper);
        site.attr(hhds::attrs::name).set("uw");
        auto pack = gu::create_typed_node(*parent, Ntype_op::Concat);
        auto one = gu::create_const(*parent, *Dlop::create_integer(1));
        (pass == 6 ? a : product).connect_sink(pack.create_sink_pin(0));
        one.connect_sink(gu::setup_sink_pid(pack, 1));
        (pass == 6 ? product : a).connect_sink(pack.create_sink_pin(2));
        one.connect_sink(gu::setup_sink_pid(pack, 3));
        auto bus = pack.create_driver_pin(0);
        gu::set_ubits(bus, 2);
        bus.connect_sink(site.create_sink_pin("bus"));
        c.connect_sink(site.create_sink_pin("side"));
        auto out = site.create_driver_pin("out");
        gu::set_ubits(out, 1);
        out.connect_sink(parent->get_output_pin("y0"));
        auto untouched = gu::create_get_mask(*parent, bus, 0).create_driver_pin(0);
        gu::set_ubits(untouched, 1);
        untouched.connect_sink(parent->get_output_pin("y1"));
      } else {
        if (mode == "repeated") {
          auto other = gu::create_typed_node(*f.top, Ntype_op::Sub);
          other.set_subnode(f.library.find_io("A"));
          other.attr(hhds::attrs::name).set("other");
          b.connect_sink(other.create_sink_pin("x"));
          c.connect_sink(other.create_sink_pin("y"));
          auto out = other.create_driver_pin("z");
          gu::set_ubits(out, 1);
          out.connect_sink(f.top->get_output_pin("y1"));
        } else if (shared) {
          product.connect_sink(f.top->get_output_pin("y1"));
        }
        f.color("B", "OR2", pass == 4 ? a : product, c, pass == 3).connect_sink(f.top->get_output_pin("y0"));
      }
      opts.replay = pass ? Replay::only : Replay::off;
      opts.max_area = pass == 5 ? 0.5 : 0;
      auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
      const bool applied = pass < 2;
      if (!pass) {
        EXPECT_GT(result.cross_windows, 0u) << result.report_json;
        ASSERT_EQ(result.stored, 1u) << result.report_json;
      } else {
        EXPECT_EQ(result.trials, 0u);
        EXPECT_EQ(result.replayed, unsigned(applied));
        EXPECT_EQ(result.skipped, unsigned(pass >= 2 && pass != 5));
        EXPECT_EQ(result.reverted, pass == 5);
      }
      EXPECT_EQ(result.crossed, unsigned(applied)) << result.report_json;
      EXPECT_EQ(result.read_only, unsigned(applied && shared));
      auto left = f.library.find_io("A"), right = f.library.find_io("B");
      EXPECT_EQ(left->get_output_pin_decls().size(), applied && !shared ? 2u : 1u);
      EXPECT_EQ(right->get_input_pin_decls().size(), applied ? (packed ? 4u : 3u) : 2u);
      if (packed) {
        EXPECT_EQ(result.boundary.ports, applied ? 4u : 0u);
        EXPECT_EQ(f.library.find_io("wrapper")->get_input_pin_decls().size(), applied ? 4u : 2u);
        auto top = f.library.find_io("top")->get_graph();
        auto select = top->get_output_pin("y1").get_driver_pin().get_master_node();
        auto lanes = gu::concat_lanes(gu::get_driver_of_sink_name(select, "a").get_master_node());
        ASSERT_EQ(lanes.size(), 2u);
        EXPECT_EQ(lanes[pass == 6 ? 0 : 1].value, top->get_input_pin("a"));
        if (!pass) {
          EXPECT_GT(result.boundary.packed, 0u);
          EXPECT_GT(result.boundary.nested, 0u);
        }
      }
      auto term = left->get_graph()->get_output_pin("z").get_driver_pin();
      if (applied && !shared) {
        EXPECT_TRUE(gu::is_graph_input_pin(term));
      } else {
        EXPECT_EQ(term.get_master_node().get_subnode_io()->get_name(), "AND2");
      }
      auto root = right->get_graph()->get_output_pin("z").get_driver_pin().get_master_node();
      EXPECT_EQ(root.get_subnode_io()->get_name(), applied ? "AO21" : "OR2");
      if (applied) {
        EXPECT_GT(result.after, result.before);
        EXPECT_EQ(root.get_sink_pin("C").get_driver_pin(), right->get_graph()->get_input_pin("y"));
      }
    }
  }
}

TEST(Backsynth, ThreeBranchesFoldIntoNineInputMaster) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'),
              timed_cell("AND3", 2, 1, {"A", "B", "C"}, {25, 25, 25}, 1, "A&B&C") + timed_cell("OR3", 2, 1, {"A", "B", "C"}, {25, 25, 25}, 1, "A|B|C")
                  + timed_cell("AO333", 4, 1, {"A", "B", "C", "D", "E", "F", "G", "H", "I"}, std::vector<double>(9, 10), 1, "(A&B&C)|(D&E&F)|(G&H&I)"));
  Fixture f(1, text, 9);
  std::vector<hhds::Pin_class> terms;
  for (unsigned i = 0; i < 3; ++i) {
    std::vector<hhds::Pin_class> pins;
    for (unsigned k = 0; k < 3; ++k) {
      pins.push_back(f.top->get_input_pin(std::string(1, static_cast<char>('a' + 3 * i + k))));
    }
    terms.push_back(f.make("term" + std::to_string(i), "AND3", pins));
  }
  f.make("sum", "OR3", terms).connect_sink(f.top->get_output_pin("y0"));
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  EXPECT_EQ(result.commits, 1u);
  EXPECT_GT(result.after, result.before);
  EXPECT_EQ(result.area_after, 4);
  auto out = f.library.find_io("top")->get_graph()->get_output_pin("y0").get_driver_pin();
  EXPECT_EQ(out.get_master_node().get_subnode_io()->get_name(), "AO333");
}

TEST(Backsynth, SharedProductWithFullInputDriver) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {25, 25}, 1, "A&B") + timed_cell("OR2", 1, 1, {"A", "B"}, {25, 25}, 1, "A|B")
                                   + timed_cell("AO21", 2, 1, {"A", "B", "C"}, {5, 5, 5}, 1, "(A&B)|C"));
  Fixture f(3, text, 3);
  f.inputs.sdc_text += "set_input_delay -clock v 50 [get_ports b]\n";
  auto inv = f.make("inverter", "INVx1", {f.top->get_input_pin("a")});
  auto term = f.make("shared", "AND2", {inv, f.top->get_input_pin("b")});
  auto out = f.make("root", "OR2", {term, f.top->get_input_pin("c")});
  out.connect_sink(f.top->get_output_pin("y0"));
  term.connect_sink(f.top->get_output_pin("y1"));
  inv.connect_sink(f.top->get_output_pin("y2"));
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1, .max_fanout = 2});
  EXPECT_EQ(result.commits, 1u);
  EXPECT_GT(result.after, result.before);
  auto top = f.library.find_io("top")->get_graph();
  auto cell = top->get_output_pin("y0").get_driver_pin().get_master_node();
  ASSERT_EQ(cell.get_subnode_io()->get_name(), "AO21");
  EXPECT_NE(cell.get_sink_pin("A").get_driver_pin(), top->get_output_pin("y2").get_driver_pin());
}

TEST(Backsynth, ASlowFallingArcIsCriticalOnlyForALateRisingInput) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), tmap::test::timed_cell("INVslowFall", 1, 1, {"A"}, {5}, 0, "!A", 50, "negative_unate"));
  const auto run = [&](bool late_rise, bool paired) {
    Fixture f(1, text);
    if (paired) {
      f.inputs.sdc_text += std::format("set_input_delay -{} -clock v 0 [get_ports a]\n", late_rise ? "fall" : "rise");
    }
    f.inputs.sdc_text += std::format("set_input_delay -{} -clock v 80 [get_ports a]\n", late_rise ? "rise" : "fall");
    f.make("driver", "INVslowFall", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  };
  for (bool paired : {false, true}) {
    const auto rise = run(true, paired), fall = run(false, paired);
    EXPECT_NEAR(fall.before - rise.before, 50, 0.001);
    EXPECT_GT(rise.after, rise.before);
    EXPECT_EQ(fall.after, fall.before);
  }
}

TEST(Backsynth, CriticalLoadAtUnaryOutput) {
  Fixture f(1);
  f.inputs.io_load_ff = 12;
  f.make("driver", "INVx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  EXPECT_GT(result.after, result.before);
  EXPECT_EQ(result.commits, 1u);
}

// The loops of the checks do not need one period. Only the bound for the period does.
TEST(Backsynth, ThePathScheduleSaysWhatItCannotTell) {
  const auto report = [](const std::string& sdc) {
    Fixture f(2);
    f.inputs.sdc_text = sdc;
    f.make("first", "INVx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
    f.make("second", "INVx1", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y1"));
    Options opts;
    opts.rounds = 1;
    opts.local_sizing = true;
    const auto text = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts).report_json;
    const auto at = text.find("\"path_schedule\":");
    return at == std::string::npos ? std::string{} : text.substr(at);
  };
  const std::string one = "create_clock -name v -period 40\n",
                    checks = "set_output_delay -clock v 0 [get_ports y0]\nset_output_delay -clock w 0 [get_ports y1]\n";
  for (const auto& [sdc, common] : {
           std::pair{one + "set_output_delay -clock v 0 [all_outputs]\n",  true},
           { one + "create_clock -name w -period 40\n" + checks,  true},
           { one + "create_clock -name w -period 60\n" + checks, false}
  }) {
    const auto text = report(sdc);
    EXPECT_TRUE(text.contains(R"("endpoint":)")) << sdc << text;
    EXPECT_TRUE(text.contains(R"("period_ps":40)")) << sdc << text;
    EXPECT_EQ(text.contains("free_lower_bound_ps"), common) << sdc << text;
    EXPECT_FALSE(text.contains("skipped")) << sdc << text;
  }
  const auto none = report(one + "set_false_path -to [all_outputs]\n");
  EXPECT_TRUE(none.starts_with(R"("path_schedule":{"skipped":"no setup check"})")) << none;
}

// A miss below a thousandth of the period is noise: a loop with it does not keep the design from its clock, and a path that the
// clock can bring that close needs no other logic.
TEST(Backsynth, ThePathScheduleTakesAShareOfThePeriodForNoise) {
  for (const int miss : {5, 15}) {
    // A register adds 3 ps, and its clock can move by a twentieth of the period: two of them give a path 1000 ps.
    auto text = tmap::test::sized_library();
    text.insert(text.rfind('}'), kFlopCell);
    text.insert(text.rfind('}'),
                tmap::test::timed_cell("LOOP", 1, 1, {"A"}, {9997. + miss}, 0, "!A") + tmap::test::timed_cell("LONG", 1, 1, {"A"}, {10997. + miss}, 0, "!A"));
    Fixture f(0, text);
    f.inputs.sdc_text = "create_clock -name a -period 10000 [get_ports a]\n";
    const auto master = flop_master(f.library);
    const auto flop = [&](const char* name) {
      auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
      node.set_subnode(master);
      node.attr(hhds::attrs::name).set(name);
      f.top->get_input_pin("a").connect_sink(node.create_sink_pin("CLK"));
      auto q = node.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      return std::pair{node.create_sink_pin("D"), q};
    };
    const auto [again, state] = flop("state");
    f.make("loop", "LOOP", {state}).connect_sink(again);
    const auto [early, launch] = flop("launch");
    const auto [late, unread] = flop("capture");
    f.top->get_input_pin("b").connect_sink(early);
    f.make("other", "LONG", {launch}).connect_sink(late);
    Options opts;
    opts.rounds = 1;
    opts.local_sizing = true;
    const auto text_of = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts).report_json;
    const auto path = [&](const std::string& endpoint) {
      const auto at = text_of.find(std::format(R"({{"endpoint":"{}","setup_ps":)", endpoint));
      return at == std::string::npos ? "no " + endpoint + " in " + text_of : text_of.substr(at, text_of.find('}', at) - at);
    };
    const bool noise = miss == 5;
    EXPECT_TRUE(path("state:D").contains(std::format(R"("limiting":true,"blocks_aim":{})", !noise))) << path("state:D");
    EXPECT_TRUE(path("capture:D").contains(std::format(R"("action":"{}")", noise ? "clock_candidate" : "retime_or_logic"))) << path("capture:D");
  }
}

TEST(Backsynth, TiedEndpointDriversMustMoveTogether) {
  Fixture f(2);
  f.inputs.io_load_ff = 12;
  f.make("first", "INVx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  f.make("second", "INVx1", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y1"));
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  EXPECT_GT(result.after, result.before);
  EXPECT_EQ(result.commits, 2u);
}

TEST(Backsynth, UntiedControlDoesNotGroupUnaryDriversOrReplayThem) {
  Options opts;
  opts.rounds = 1;
  opts.cache_directory = (std::filesystem::path(testing::TempDir()) / "unary-ties").string();
  const auto run = [&] {
    Fixture f(2);
    f.inputs.io_load_ff = 12;
    auto seed = std::make_unique<Backseed>();
    seed->structure = "both";
    seed->reverse.resize(3);
    for (unsigned i = 0; i < 2; ++i) {
      const auto id = std::to_string(i);
      f.make("g" + id + "_INVx1", "INVx1", {f.top->get_input_pin(i ? "b" : "a")}).connect_sink(f.top->get_output_pin("y" + id));
      seed->inputs.push_back({2 + 2 * i});
      seed->types.push_back(f.cells.inverter());
      seed->cover.push_back(3 + 2 * i);
    }
    f.seeds.regions.emplace("top", std::move(seed));
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  };
  ASSERT_EQ(run().stored, 2u);
  opts.replay = Replay::only;
  EXPECT_EQ(run().replayed, 2u);
  opts.match_window_percent = 15;
  EXPECT_EQ(run().replayed, 0u);
  opts.match_window_percent = 0;
  opts.tie = false;
  EXPECT_EQ(run().replayed, 0u);
  opts.replay = Replay::off;
  auto control = run();
  EXPECT_EQ(control.commits, 0u);
  EXPECT_EQ(control.tie_work, 0u);
  EXPECT_EQ(control.after, control.before);
}

TEST(Backsynth, PassingLanesRequireElectricalOverload) {
  for (bool overload : {false, true}) {
    auto text = tmap::test::sized_library();
    if (overload) {
      text.insert(text.find("direction : output;"), "max_capacitance : 5; ");
    }
    Fixture f(2, text);
    f.inputs.sdc_text = "create_clock -name v -period 100\nset_output_delay -clock v 0 [all_outputs]\n";
    f.inputs.io_load_ff = 12;
    f.make("first", "INVx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
    f.make("second", "INVx1", {f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("y1"));
    auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
    EXPECT_GT(result.before, 0);
    EXPECT_EQ(result.commits, overload ? 2u : 0u);
  }
}

TEST(Backsynth, LateInputAcrossFourStages) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {5, 5}, 1, "A&B")
                                   + timed_cell("AND4", 1, 1, {"A", "B", "C", "D"}, {5, 5, 5, 5}, 1, "A&B&C&D")
                                   + timed_cell("OA21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A|B)&C")
                                   + timed_cell("AO21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A&B)|C"));
  Fixture f(1, text, 9);
  f.inputs.sdc_text += "set_input_delay -clock v 100 [get_ports a]\n";
  auto x = f.top->get_input_pin("a");
  for (unsigned i = 0; i < 4; ++i) {
    auto a = f.top->get_input_pin(std::string(1, static_cast<char>('b' + 2 * i)));
    auto b = f.top->get_input_pin(std::string(1, static_cast<char>('c' + 2 * i)));
    x = f.make("stage" + std::to_string(i), "OA21", {a, x, b});
  }
  x.connect_sink(f.top->get_output_pin("y0"));
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  EXPECT_EQ(result.commits, 1u);
  EXPECT_GT(result.after - result.before, 40);
}

// Loops through registers keep the design from its clock. The path between two other registers misses it by more, but can use the
// time of its neighbours. A loop has the first search of a round. A wide datapath has more loops than a round has paths, and the
// other path still has a turn.
TEST(Backsynth, ALoopIsSearchedFirstAndLeavesOtherPathsATurn) {
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), kFlopCell);
  text.insert(text.rfind('}'), tmap::test::timed_cell("XOR2", 2, 1, {"A", "B"}, {80, 80}, 1, "A^B"));
  const auto run = [&](unsigned loops, const Options& options) {
    Fixture f(0, text);
    f.inputs.sdc_text = "create_clock -name a -period 20 [get_ports a]\n";
    const auto b = f.top->get_input_pin("b");
    const auto master = flop_master(f.library);
    const auto flop = [&](const std::string& name) {
      auto node = gu::create_typed_node(*f.top, Ntype_op::Sub);
      node.set_subnode(master);
      node.attr(hhds::attrs::name).set(name);
      f.top->get_input_pin("a").connect_sink(node.create_sink_pin("CLK"));
      auto q = node.create_driver_pin("Q");
      gu::set_ubits(q, 1);
      return std::pair{node.create_sink_pin("D"), q};
    };
    // Nothing is faster than the XOR. An edit drops the inverters.
    const auto connect = [&](const std::string& name, Pin from, unsigned inverters, Pin to) {
      from = f.make(name, "XOR2", {from, b});
      for (unsigned i = 0; i < inverters; ++i) {
        from = f.make(std::format("{}_{}", name, i), "INVx1", {from});
      }
      from.connect_sink(to);
    };
    for (unsigned i = 0; i < loops; ++i) {
      const auto [d, q] = flop(std::format("bit{}", i));
      connect(std::format("loop{}", i), q, 2, d);
    }
    const auto [early, launch] = flop("launch");
    const auto [capture, unread] = flop("capture");
    b.connect_sink(early);
    connect("other", launch, 4, capture);
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  };
  Options options{.rounds = 1};
  options.local_sizing = true;
  Stats first;
  for (options.work = 1000; !first.commits && options.work < 4000000; options.work += options.work / 8) {
    first = run(1, options);
  }
  EXPECT_GE(first.commits, 1U);
  EXPECT_EQ(first.after, first.before) << first.report_json;
  EXPECT_GT(first.tns_after, first.tns_before);

  options = {.rounds = 4};
  options.local_sizing = true;
  const auto wide = run(16, options);
  EXPECT_GT(wide.after, wide.before) << wide.report_json;
}

// The same design in a technology with a hundred times the delays. A threshold in ps anywhere in the search would change its work. The
// chains end half a unit apart, and the first input is that much later than the others.
TEST(Backsynth, TheSearchIsTheSameInASlowerTechnology) {
  using tmap::test::timed_cell;
  const auto run = [](int unit_ps) {
    auto text = tmap::test::sized_library(unit_ps);
    text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {5, 5}, 1, "A&B")
                                     + timed_cell("AND4", 1, 1, {"A", "B", "C", "D"}, {5, 5, 5, 5}, 1, "A&B&C&D")
                                     + timed_cell("OA21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A|B)&C")
                                     + timed_cell("AO21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A&B)|C"));
    Fixture f(2, text, 9);
    f.inputs.time_unit_ps = unit_ps;
    f.inputs.sdc_text += "set_input_delay -clock v .5 [get_ports a]\nset_output_delay -clock v .5 [get_ports y1]\n";
    for (const unsigned chain : {0U, 1U}) {
      auto x = f.top->get_input_pin("a");
      for (unsigned i = 0; i < 4; ++i) {
        const auto a = f.top->get_input_pin(std::string(1, static_cast<char>('b' + 2 * i)));
        const auto b = f.top->get_input_pin(std::string(1, static_cast<char>('c' + 2 * i)));
        x = f.make(std::format("stage{}_{}", chain, i), "OA21", {a, x, b});
      }
      x.connect_sink(f.top->get_output_pin("y" + std::to_string(chain)));
    }
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 3});
  };
  const auto fast = run(1), slow = run(100);
  EXPECT_GT(fast.commits, 0u);
  EXPECT_EQ(fast.commits, slow.commits);
  EXPECT_EQ(fast.tied, slow.tied);
  EXPECT_EQ(fast.windows, slow.windows);
  EXPECT_EQ(fast.trials, slow.trials);
  EXPECT_EQ(fast.work, slow.work);
  EXPECT_EQ(fast.tie_work, slow.tie_work);
  EXPECT_NEAR(100 * fast.after, slow.after, .1);
}

TEST(Backsynth, TheTargetMovesOnceTheDesignMeetsIt) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {5, 5}, 1, "A&B")
                                   + timed_cell("AND4", 1, 1, {"A", "B", "C", "D"}, {5, 5, 5, 5}, 1, "A&B&C&D")
                                   + timed_cell("OA21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A|B)&C")
                                   + timed_cell("AO21", 2, 1, {"A", "B", "C"}, {15, 15, 15}, 1, "(A&B)|C"));
  // Two chains behind a late input. The longer one misses the first target, the shorter one only a tighter target.
  const auto run = [&](bool moves) {
    Fixture f(2, text, 15);
    f.inputs.sdc_text += "set_input_delay -clock v 100 [get_ports a]\n";
    f.inputs.setup_periods = {
        {"v", 150.F}
    };
    char next = 'b';
    for (const unsigned stages : {4u, 3u}) {
      auto x = f.top->get_input_pin("a");
      for (unsigned i = 0; i < stages; ++i) {
        auto a = f.top->get_input_pin(std::string(1, next++));
        auto b = f.top->get_input_pin(std::string(1, next++));
        x = f.make(std::format("stage{}_{}", stages, i), "OA21", {a, x, b});
      }
      x.connect_sink(f.top->get_output_pin(std::format("y{}", 4 - stages)));
    }
    Options options{.rounds = 4};
    options.measure_clocks = true;
    if (moves) {
      options.next_aim = [](const timing::fast::Clock_reaches& reached) {
        return std::optional(timing::fast::Clock_periods{
            {"v", .9F * reached.at("v").shortest_ps}
        });
      };
    }
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, options);
  };
  const auto fixed = run(false), moving = run(true);
  EXPECT_EQ(fixed.commits, 1u);
  EXPECT_EQ(fixed.aims, 0u);
  EXPECT_GE(fixed.after, 0);
  EXPECT_GT(moving.commits, fixed.commits);
  EXPECT_GE(moving.aims, 1u);
  EXPECT_LT(moving.clocks.at("v").shortest_ps, fixed.clocks.at("v").shortest_ps);
}

TEST(Backsynth, PrivateTrialsAndExhaustion) {
  Fixture f(1);
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  auto x = f.make("one", "INVx1", {a});
  auto y = f.make("two", "INVx1", {x});
  auto z = f.make("final", "NAND2x1", {b, y});
  z.connect_sink(f.top->get_output_pin("y0"));
  Options opts;
  opts.rounds = 1;
  opts.calls = 2;
  auto empty = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_TRUE(empty.exhausted);
  EXPECT_EQ(empty.after, empty.before);
  EXPECT_LE(empty.calls, 2u);
  opts.calls = 80;
  opts.max_area = 0.5;
  auto refused = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_GT(refused.journaled, 0u);
  EXPECT_EQ(refused.commits, 0u);
  EXPECT_EQ(z, f.top->get_output_pin("y0").get_driver_pin());
  opts.max_area = 2;
  auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_EQ(win.commits, 1u);
  EXPECT_GT(win.after, win.before);
  EXPECT_EQ(win.area_after, 2);
  EXPECT_EQ(win.after, 6);
  EXPECT_LT(win.area_after, win.area_before);
  EXPECT_LE(win.calls, opts.calls);
}

TEST(Backsynth, RepeatedDefinition) {
  Fixture f(1);
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  auto x = f.make("one", "INVx1", {a});
  auto y = f.make("two", "INVx1", {x});
  f.make("out", "NAND2x1", {b, y}).connect_sink(f.top->get_output_pin("y0"));
  auto io = f.library.create_io("parent");
  io->add_input("a", 1);
  io->add_input("b", 2);
  io->add_output("x", 3);
  io->add_output("y", 4);
  auto parent = io->create_graph();
  for (std::string name : {"x", "y"}) {
    auto n = gu::create_typed_node(*parent, Ntype_op::Sub);
    n.set_subnode(f.library.find_io("top"));
    n.attr(hhds::attrs::name).set("unit_" + name);
    parent->get_input_pin("a").connect_sink(n.create_sink_pin("a"));
    parent->get_input_pin("b").connect_sink(n.create_sink_pin("b"));
    auto out = n.create_driver_pin("y0");
    gu::set_ubits(out, 1);
    out.connect_sink(parent->get_output_pin(name));
  }
  Options opts;
  opts.rounds = 1;
  // The faster x2 would cost eight across the two occurrences.
  opts.max_area = 4;
  auto win = optimize(f.library, "parent", f.inputs, f.cells, f.seeds, opts);
  EXPECT_EQ(win.commits, 1u);
  EXPECT_EQ(win.area_before, 8);
  EXPECT_EQ(win.area_after, 4);
  EXPECT_GT(win.after, win.before);
}

TEST(Backsynth, PackedInputBindingFollowsTheExactBit) {
  Fixture f(3);
  f.top->get_io()->set_bits("a", 2);
  Backseed seed;
  seed.structure = "packed";
  const auto keys = [&](int bit, unsigned index) {
    auto selected = gu::create_get_mask(*f.top, f.top->get_input_pin("a"), bit).create_driver_pin(0);
    gu::set_ubits(selected, 1);
    const auto name = "bs" + std::to_string(index) + "_0";
    auto out = f.make(name, "INVx1", {selected});
    out.connect_sink(f.top->get_output_pin("y" + std::to_string(index)));
    Edit edit;
    edit.cone.push_back({name, f.cells.inverter()});
    auto cut = read_cut({out.get_master_node()}, edit.cone, f.cells);
    EXPECT_TRUE(cut);
    return cut ? support_keys(*cut, edit, seed, f.cells) : std::vector<std::string>{};
  };
  const auto first = keys(0, 0);
  ASSERT_EQ(first.size(), 1u);
  EXPECT_EQ(first, keys(0, 1));
  const auto other = keys(1, 2);
  ASSERT_EQ(other.size(), 1u);
  EXPECT_NE(first, other);
}

TEST(Backsynth, BindThroughDistributionTree) {
  Fixture f(1);
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  auto buf = f.make("g1_BUF", "BUFx1", {a});
  auto inv = f.make("g2_INV", "INVx1", {buf});
  auto nand = f.make("g0_NAND", "NAND2x1", {inv, b});
  nand.connect_sink(f.top->get_output_pin("y0"));
  Backseed seed;
  seed.structure = "before-trees";
  seed.cover = {6};
  seed.reverse.resize(4);
  seed.inputs = {
      {3, 4}
  };
  Edit edit;
  std::vector<Node> nodes;
  for (const auto& out : {buf, inv, nand}) {
    auto node = out.get_master_node();
    nodes.push_back(node);
    unsigned type = 0;
    while (type < f.cells.size() && f.cells.gate(type).name != node.get_subnode_io()->get_name()) {
      ++type;
    }
    ASSERT_LT(type, f.cells.size());
    edit.cone.push_back({std::string(node.get_name()), type});
  }
  auto cut = read_cut(nodes, edit.cone, f.cells);
  ASSERT_TRUE(cut);
  auto keys = support_keys(*cut, edit, seed, f.cells);
  ASSERT_EQ(keys.size(), 2u);
  EXPECT_TRUE(keys[0].starts_with("seed/before-trees/2/"));
  EXPECT_TRUE(keys[1].starts_with("seed/before-trees/4/"));

  // The post-cover buffer may be the whole edit, with no mapped
  // downstream gate in the cut to supply a literal.
  f.top->get_io()->set_bits("a", 1);
  edit.cone.resize(1);
  cut = read_cut({nodes.front()}, edit.cone, f.cells);
  ASSERT_TRUE(cut);
  keys = support_keys(*cut, edit, seed, f.cells);
  ASSERT_EQ(keys.size(), 1u);
  EXPECT_EQ(keys.front(), "input/before-trees/1/a");
  seed.structure = "changed";
  EXPECT_NE(keys, support_keys(*cut, edit, seed, f.cells));
  f.top->get_io()->set_bits("a", 2);
  EXPECT_TRUE(support_keys(*cut, edit, seed, f.cells).empty());
}

TEST(Backsynth, ReplayChecksStructureTimingAndLibrary) {
  const auto setup = [](Fixture& f, std::string digest) {
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    auto x = f.make("g0_INVx1", "INVx1", {a});
    auto y = f.make("g1_INVx1", "INVx1", {x});
    f.make("g2_NAND2x1", "NAND2x1", {b, y}).connect_sink(f.top->get_output_pin("y0"));
    auto seed = std::make_unique<Backseed>();
    seed->structure = digest;
    seed->reverse.resize(4);
    seed->inputs = {
        {2},
        {3},
        {4, 2}
    };
    seed->cover = {3, 2, 6};
    for (const auto name : {"INVx1", "INVx1", "NAND2x1"}) {
      for (unsigned i = 0; i < f.cells.size(); ++i) {
        if (f.cells.gate(i).name == name) {
          seed->types.push_back(i);
        }
      }
    }
    f.seeds.regions.emplace("top", std::move(seed));
  };
  Fixture cold(1);
  setup(cold, "original");
  Options opts;
  opts.rounds = 1;
  opts.cache_directory = (std::filesystem::path(testing::TempDir()) / "bsyn-replay").string();
  auto run = optimize(cold.library, "top", cold.inputs, cold.cells, cold.seeds, opts);
  ASSERT_EQ(run.stored, 1u);
  opts.replay = Replay::only;
  for (unsigned i = 0; i < 4; ++i) {
    Fixture f(1);
    setup(f, i == 1 ? "changed" : "original");
    if (i == 2) {
      f.inputs.liberty_text += "\n";
    }
    opts.max_area = i == 3 ? 1 : 0;
    auto r = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
    EXPECT_EQ(r.trials, 0u);
    EXPECT_EQ(r.replayed, unsigned(i == 0));
    EXPECT_EQ(r.skipped, unsigned(i == 1));
    EXPECT_EQ(r.reverted, i == 3);
    EXPECT_EQ(r.after, i == 0 ? run.after : run.before);
  }
}

// Two colors see the same two inputs at different pins. Changing only
// the launch delays invalidates one timing decision while both cuts still
// match. Dropping that color can keep the independent simplification.
TEST(Backsynth, IncrementalSearchScopesUnchangedColors) {
  Options options;
  options.cache_directory = (std::filesystem::path(testing::TempDir()) / "scope").string();
  options.replay = Replay::adaptive;
  options.rounds = 1;
  // `cold`: the colors mapped again this run. The others restore from the mapping cache.
  const auto run = [&](std::set<std::string> cold, bool scope = true) {
    Fixture f(2, fold_library(), 4);
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b"), c = f.top->get_input_pin("c");
    auto product = f.color("A", "AND2", a, b, false);
    f.color("B", "OR2", product, c, false).connect_sink(f.top->get_output_pin("y0"));
    f.make("neighbor", "INVx1", {f.top->get_input_pin("d")}).connect_sink(f.top->get_output_pin("y1"));
    for (auto& [name, seed] : f.seeds.regions) {
      if (!cold.contains(name)) {
        const_cast<Backseed&>(*seed).cached_nodes = seed->reverse.size();
      }
    }
    auto o = options;
    o.scope = scope;
    return optimize(f.library, "top", f.inputs, f.cells, f.seeds, o);
  };
  std::filesystem::remove_all(options.cache_directory);
  const auto first = run({"A", "B"});
  ASSERT_EQ(first.stored, 1u) << first.report_json;
  EXPECT_EQ(first.colors, 0u);  // no journal yet: the whole design is searched

  // Nothing changed: the replay is the result, and no window is searched again.
  const auto same = run({});
  EXPECT_EQ(same.replayed, 1u);
  EXPECT_EQ(same.colors, 2u);
  EXPECT_EQ(same.open_colors, 0u);
  EXPECT_EQ(same.windows, 0u);
  EXPECT_EQ(same.trials, 0u);
  EXPECT_EQ(same.after, first.after);

  // A remapped color opens. The edge to its unchanged neighbor stays searchable.
  const auto edited = run({"B"});
  EXPECT_EQ(edited.open_colors, 1u) << edited.report_json;
  EXPECT_GT(edited.windows, 0u);
  EXPECT_EQ(edited.after, first.after);

  // Without scope the unchanged design is searched again.
  const auto full = run({}, false);
  EXPECT_EQ(full.colors, 0u);
  EXPECT_GT(full.windows, 0u);
}

TEST(Backsynth, ReplayWithMovedArrival) {
  const auto setup = [](Fixture& f, bool changed) {
    f.inputs.sdc_text += changed ? "set_input_delay -clock v 50 [get_ports b]\n" : "set_input_delay -clock v 50 [get_ports a]\n";
    const auto remember = [&](std::string name, std::vector<std::vector<uint32_t>> pins, std::vector<uint32_t> cover) {
      auto seed = std::make_unique<Backseed>();
      seed->structure = name;
      seed->reverse.resize(5);
      seed->inputs = std::move(pins);
      seed->cover = std::move(cover);
      for (const auto& in : seed->inputs) {
        const auto type = in.size() == 1 ? "INVx1" : "NAND2x1";
        for (unsigned g = 0; g < f.cells.size(); ++g) {
          if (f.cells.gate(g).name == type) {
            seed->types.push_back(g);
          }
        }
      }
      f.seeds.regions.emplace(name, std::move(seed));
    };
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("g0_NAND2x1", "NAND2x1", {b, a}).connect_sink(f.top->get_output_pin("y0"));
    remember("top",
             {
                 {4, 2}
    },
             {6});
    auto io = f.library.create_io("other");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("z", 3);
    auto outer = f.top;
    f.top = io->create_graph();
    auto x = f.make("g0_INVx1", "INVx1", {f.top->get_input_pin("a")});
    auto y = f.make("g1_INVx1", "INVx1", {x});
    f.make("g2_NAND2x1", "NAND2x1", {y, f.top->get_input_pin("b")}).connect_sink(f.top->get_output_pin("z"));
    remember("other",
             {
                 {2},
                 {3},
                 {2, 4}
    },
             {3, 2, 6});
    f.top = outer;
    auto n = gu::create_typed_node(*outer, Ntype_op::Sub);
    n.set_subnode(io);
    n.attr(hhds::attrs::name).set("neighbor");
    a.connect_sink(n.create_sink_pin("a"));
    b.connect_sink(n.create_sink_pin("b"));
    auto z = n.create_driver_pin("z");
    gu::set_ubits(z, 1);
    z.connect_sink(outer->get_output_pin("y1"));
  };
  Options opts;
  opts.max_area = 6;
  opts.cache_directory = (std::filesystem::path(testing::TempDir()) / "bsyn-neighbor").string();
  Fixture cold(2);
  setup(cold, false);
  auto saved = optimize(cold.library, "top", cold.inputs, cold.cells, cold.seeds, opts);
  ASSERT_GE(saved.stored, 2u);
  for (const auto replay : {Replay::only, Replay::adaptive}) {
    Fixture changed(2);
    setup(changed, false);
    auto replacement = std::make_unique<Backseed>();
    replacement->structure = "new";
    changed.seeds.regions.at("top") = std::move(replacement);
    Options reuse = opts;
    reuse.replay = replay;
    reuse.rounds = 0;
    const auto partial = optimize(changed.library, "top", changed.inputs, changed.cells, changed.seeds, reuse);
    EXPECT_GT(partial.skipped, 0u);
    EXPECT_GT(partial.replayed, 0u);
    EXPECT_GT(partial.after, partial.before);
    EXPECT_EQ(partial.trials, 0u);
    if (replay == Replay::adaptive) {
      EXPECT_EQ(partial.call_limit, opts.calls);
      EXPECT_EQ(partial.budget_reason, "partial");
    }
  }
  for (const auto replay : {Replay::only, Replay::recover}) {
    Fixture f(2);
    setup(f, true);
    opts.replay = replay;
    auto r = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
    EXPECT_EQ(r.trials, 0u);
    EXPECT_LE(r.calls, opts.calls);
    if (replay == Replay::only) {
      EXPECT_TRUE(r.reverted);
      EXPECT_EQ(r.replayed, 0u);
      EXPECT_EQ(r.after, r.before);
    } else {
      EXPECT_GT(r.retries, 0u);
      EXPECT_GT(r.replayed, 0u);
      EXPECT_GT(r.skipped, 0u);
      // The recovered NANDx2 uses the same area as the three original
      // cells but improves the new critical path by 2 ps.
      EXPECT_EQ(r.area_after, r.area_before);
      EXPECT_NEAR(r.after - r.before, 2, 0.001);
    }
  }
}

TEST(Backsynth, PairedGatesCanShareJustOneInput) {
  using tmap::test::timed_cell;
  const std::vector<std::string> pins{"A", "B", "C"};
  auto text = tmap::test::sized_library();
  auto pair = timed_cell("DUAL", 2, 1, pins, {3, 4, 5}, 1, "A^B");
  auto other = timed_cell("OTHER", 1, 1, pins, {3, 4, 5}, 1, "B&C");
  other.replace(other.find("pin(Y)"), 6, "pin(Z)");
  pair.insert(pair.rfind('}'), other.substr(other.find("pin(Z)"), other.rfind('}') - other.find("pin(Z)")));
  text.insert(text.rfind('}'), timed_cell("XOR", 2, 1, {"A", "B"}, {60, 60}, 4, "A^B") + timed_cell("AND", 2, 1, {"A", "B"}, {60, 60}, 4, "A&B") + pair);
  Fixture f(2, text, 3);
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b"), c = f.top->get_input_pin("c");
  f.make("left", "XOR", {a, b}).connect_sink(f.top->get_output_pin("y0"));
  f.make("right", "AND", {b, c}).connect_sink(f.top->get_output_pin("y1"));
  Options opts;
  opts.rounds = 1;
  const auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  ASSERT_EQ(win.paired, 1U);
  auto body = f.library.find_io("top")->get_graph();
  auto dual = body->get_output_pin("y0").get_driver_pin().get_master_node();
  EXPECT_EQ(dual.get_driver_pin("Z"), body->get_output_pin("y1").get_driver_pin());
  EXPECT_EQ(dual.get_sink_pin("A").get_driver_pin(), body->get_input_pin("a"));
  EXPECT_EQ(dual.get_sink_pin("B").get_driver_pin(), body->get_input_pin("b"));
  EXPECT_EQ(dual.get_sink_pin("C").get_driver_pin(), body->get_input_pin("c"));
}

TEST(Backsynth, PairedGatesTimeBothOrdersOfSymmetricInputs) {
  using tmap::test::timed_cell;
  const std::vector<std::string> pins{"A", "B"};
  auto text = tmap::test::sized_library();
  auto pair = timed_cell("HA", 2, 1, pins, {65, 4}, 1, "A^B");
  auto carry = timed_cell("C", 1, 1, pins, {65, 5}, 1, "A&B");
  carry.replace(carry.find("pin(Y)"), 6, "pin(CO)");
  pair.insert(pair.rfind('}'), carry.substr(carry.find("pin(CO)"), carry.rfind('}') - carry.find("pin(CO)")));
  text.insert(text.rfind('}'), timed_cell("XOR", 2, 1, pins, {30, 30}, 4, "A^B") + timed_cell("AND", 2, 1, pins, {30, 30}, 4, "A&B") + pair);
  Fixture f(2, text);
  f.inputs.sdc_text += "set_input_delay -clock v 100 [get_ports a]\n";
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  f.make("sum", "XOR", {a, b}).connect_sink(f.top->get_output_pin("y0"));
  f.make("carry", "AND", {a, b}).connect_sink(f.top->get_output_pin("y1"));
  const auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  ASSERT_EQ(win.paired, 1U);
  EXPECT_GT(win.after, win.before);
  auto body = f.library.find_io("top")->get_graph();
  auto dual = body->get_output_pin("y0").get_driver_pin().get_master_node();
  EXPECT_EQ(dual.get_sink_pin("B").get_driver_pin(), body->get_input_pin("a"));
}

TEST(Backsynth, PhysicalHalfAdder) {
  using tmap::test::timed_cell;
  const std::vector<std::string> pins{"A", "B"};
  auto text = tmap::test::sized_library();
  auto pair = timed_cell("HA", 2, 1, pins, {3, 4}, 1, "A^B");
  auto carry = timed_cell("C", 1, 1, pins, {4, 5}, 1, "A&B");
  carry.replace(carry.find("pin(Y)"), 6, "pin(CO)");
  pair.replace(pair.find("pin(Y)"), 6, "pin(S)");
  pair.insert(pair.rfind('}'), carry.substr(carry.find("pin(CO)"), carry.rfind('}') - carry.find("pin(CO)")));
  text.insert(text.rfind('}'), timed_cell("XOR", 2, 1, pins, {24, 24}, 4, "A^B") + timed_cell("AND", 2, 1, pins, {20, 20}, 4, "A&B") + pair);
  for (bool available : {false, true}) {
    Fixture f(2, text);
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    f.make("sum", "XOR", {a, b}).connect_sink(f.top->get_output_pin("y0"));
    f.make("carry", "AND", {b, a}).connect_sink(f.top->get_output_pin("y1"));
    f.make("unread", "AND", {a, b});  // a lane that drives nothing has no load to ask for
    Options opts;
    opts.rounds = 1;
    opts.available = [&](const auto&) { return available; };
    auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
    EXPECT_EQ(win.paired, unsigned(available));
    EXPECT_EQ(win.area_after, available ? 4 : 6);
    auto body = f.library.find_io("top")->get_graph();
    auto sum = body->get_output_pin("y0").get_driver_pin(), carry_out = body->get_output_pin("y1").get_driver_pin();
    EXPECT_EQ(sum.get_master_node() == carry_out.get_master_node(), available);
    if (available) {
      EXPECT_EQ(sum, sum.get_master_node().get_driver_pin("S"));
      EXPECT_EQ(carry_out, carry_out.get_master_node().get_driver_pin("CO"));
    }
  }
}

// A master beside the logic it copies adds a reader to its nets. The trial refuses it where they have no room.
TEST(Backsynth, AHalfAdderKeepsTheFanoutLimitOfItsInputs) {
  using tmap::test::timed_cell;
  const std::vector<std::string> pins{"A", "B"};
  auto text = tmap::test::sized_library();
  auto pair = timed_cell("HA", 1, 1, pins, {3, 4}, 1, "A^B");
  auto carry = timed_cell("C", 1, 1, pins, {4, 5}, 1, "A&B");
  carry.replace(carry.find("pin(Y)"), 6, "pin(CO)");
  pair.replace(pair.find("pin(Y)"), 6, "pin(S)");
  pair.insert(pair.rfind('}'), carry.substr(carry.find("pin(CO)"), carry.rfind('}') - carry.find("pin(CO)")));
  text.insert(text.rfind('}'), timed_cell("XNOR", 4, 1, pins, {24, 24}, 4, "!(A^B)") + timed_cell("SLOWINV", 4, 1, {"A"}, {30}, 4, "!A") + pair);
  for (const auto [limit, deferred] : {
           std::pair{2U, false},
           {8U, false},
           {2U,  true}
  }) {
    SCOPED_TRACE(limit);
    SCOPED_TRACE(deferred);
    Fixture f(4, text);
    auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
    // Other outputs read the gates in front of both inverters: they stay, and keep their pins on `a` and `b`.
    auto same = f.make("same", "XNOR", {a, b}), nand = f.make("nand", "NAND2x1", {a, b});
    same.connect_sink(f.top->get_output_pin("y2"));
    nand.connect_sink(f.top->get_output_pin("y3"));
    f.make("sum", "SLOWINV", {same}).connect_sink(f.top->get_output_pin("y0"));
    f.make("carry", "SLOWINV", {nand}).connect_sink(f.top->get_output_pin("y1"));
    Options opts;
    opts.rounds = 1;
    opts.max_fanout = limit;
    opts.fanout.virtual_inputs = deferred;
    const auto run = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
    // With room a master may first go beside the gates that stay. Without it only the one that takes their place does.
    EXPECT_EQ(run.paired, limit == 8 || deferred ? 2 : 1);
    if (!deferred) {
      EXPECT_LE(f.library.find_io("top")->get_graph()->get_input_pin("a").out_edges().size(), limit);
    }
  }
}

// A refused batch finds the edit to drop by the names of the cells on the net.
TEST(Backsynth, ACellNamesTheEditThatBuiltIt) {
  EXPECT_EQ(built_by("bs196_0"), 196U);
  for (const auto* name : {"", "bs", "bs_0", "bs12", "bsx_1", "g453_XOR2", "abs3_1"}) {
    EXPECT_FALSE(built_by(name)) << name;
  }
}

// The complement of a lane comes from an inverter behind it, the one of an input from an inverter in front of it. A run that
// replays the journal builds the same cells.
TEST(Backsynth, PhysicalHalfAdderWithInvertersReplays) {
  using tmap::test::timed_cell;
  const std::vector<std::string> pins{"A", "B"};
  for (const bool negated : {false, true}) {
    auto text = tmap::test::sized_library();
    auto pair = timed_cell("HA", 2, 1, pins, {3, 4}, 1, "A^B");
    auto carry = timed_cell("C", 1, 1, pins, {4, 5}, 1, "A&B");
    carry.replace(carry.find("pin(Y)"), 6, "pin(CO)");
    pair.replace(pair.find("pin(Y)"), 6, "pin(S)");
    pair.insert(pair.rfind('}'), carry.substr(carry.find("pin(CO)"), carry.rfind('}') - carry.find("pin(CO)")));
    text.insert(text.rfind('}'),
                timed_cell("XOR", 4, 1, pins, {60, 60}, 4, "A^B") + timed_cell("SLOW", 4, 1, pins, {60, 60}, 4, negated ? "!A&B" : "!(A&B)") + pair);
    Options opts;
    opts.rounds = 1;
    opts.cache_directory = (std::filesystem::path(testing::TempDir()) / std::format("bsyn-pair-replay-{:d}", negated)).string();
    std::filesystem::remove_all(opts.cache_directory);
    Stats cold;
    for (const auto replay : {Replay::off, Replay::only}) {
      Fixture f(2, text);
      auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
      f.make("g0_XOR", "XOR", {a, b}).connect_sink(f.top->get_output_pin("y0"));
      f.make("g1_SLOW", "SLOW", {b, a}).connect_sink(f.top->get_output_pin("y1"));
      auto seed = std::make_unique<Backseed>();
      seed->structure = "half adder";
      seed->reverse.resize(5);
      seed->inputs = {
          {2, 4},
          {4, 2}
      };
      seed->cover = {6, 8};
      for (const auto name : {"XOR", "SLOW"}) {
        for (unsigned i = 0; i < f.cells.size(); ++i) {
          if (f.cells.gate(i).name == name) {
            seed->types.push_back(i);
          }
        }
      }
      f.seeds.regions.emplace("top", std::move(seed));
      opts.replay = replay;
      const auto run = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
      auto body = f.library.find_io("top")->get_graph();
      const auto front = [](const auto& node, const char* pin) { return node.get_sink_pin(pin).get_driver_pin(); };
      auto sum = body->get_output_pin("y0").get_driver_pin(), product = body->get_output_pin("y1").get_driver_pin();
      if (negated) {  // !b & a and a ^ b = !(!b ^ a)
        auto adder = product.get_master_node();
        EXPECT_EQ(product, adder.get_driver_pin("CO"));
        EXPECT_EQ(front(sum.get_master_node(), "A"), adder.get_driver_pin("S"));
        const auto inverted = front(adder, "A") == a ? "B" : "A";
        EXPECT_EQ(front(adder, inverted == std::string("A") ? "B" : "A"), a);
        EXPECT_EQ(front(front(adder, inverted).get_master_node(), "A"), b);
      } else {
        EXPECT_EQ(sum, sum.get_master_node().get_driver_pin("S"));
        EXPECT_EQ(front(product.get_master_node(), "A"), sum.get_master_node().get_driver_pin("CO"));
      }
      if (replay == Replay::off) {
        EXPECT_EQ(run.paired, 1u);
        EXPECT_EQ(run.stored, run.commits);
        cold = run;
      } else {
        EXPECT_EQ(run.trials, 0u);
        EXPECT_EQ(run.replayed, cold.stored);
        EXPECT_EQ(run.after, cold.after);
        EXPECT_EQ(run.area_after, cold.area_after);
      }
    }
  }
}

TEST(Backsynth, MeasuredAndVirtualPositions) {
  Fixture f(1);
  auto a = f.top->get_input_pin("a"), b = f.top->get_input_pin("b");
  auto x = f.make("one", "INVx1", {a});
  auto y = f.make("two", "INVx1", {x});
  f.make("out", "NAND2x1", {b, y}).connect_sink(f.top->get_output_pin("y0"));
  auto placed = std::make_shared<Placement>();
  placed->fit = Wire_fit{.pitch_x = .036, .pitch_y = .036, .r = 1.5, .c = .006, .via = 34};  // fixture: a 7 nm-like signal pair
  placed->pins = {
      {    "a",    {0, 1}},
      {    "b",    {4, 2}},
      {   "y0",   {12, 1}},
      {"one:A",    {1, 1}},
      {"one:Y",  {1.1, 1}},
      {"out:A",   {11, 1}},
      {"out:B",   {11, 2}},
      {"out:Y", {11.1, 1}}
  };
  placed->masters = {
      {"one",   "INVx1"},
      {"out", "NAND2x1"}
  };
  placed->measured_ff[{"top", "one"}] = 0.3;
  Options opts;
  opts.placement = placed;
  opts.rounds = 1;
  Stats counts;
  Timer timer(*f.top, f.inputs, f.cells, opts, counts);
  EXPECT_EQ(counts.anchors, 2u);
  EXPECT_NEAR(timer.initial.loads.at("one:Y"), 1.3, 1e-4);
  auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_GT(win.after, win.before);
  EXPECT_EQ(win.anchors, 2u);
  EXPECT_EQ(win.journaled, 0u);
}

TEST(Backsynth, SplitCountsEveryClonedInputOnTheSameDriver) {
  Fixture f(2);
  const auto a = f.top->get_input_pin("a");
  const auto root = f.make("root", "NAND2x1", {a, a});
  for (unsigned i = 0; i < 2; ++i) {
    f.make("load" + std::to_string(i), "INVx1", {root}).connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
  }
  f.inputs.virtual_input_buffer = "BUFx1";
  Options opts;
  for (const unsigned limit : {3u, 4u}) {
    f.inputs.virtual_input_fanout = limit;
    Stats stats;
    Timer timer(*f.top, f.inputs, f.cells, opts, stats);
    const auto& bound = timer.timing.bound();
    const auto& nl = *bound.netlist;
    uint32_t cell = 0;
    while (cell < nl.cells() && bound.name(cell) != "root") {
      ++cell;
    }
    ASSERT_LT(cell, nl.cells());
    const auto sinks = nl.sinks_of(nl.net_of(nl.pin(cell, "Y")));
    ASSERT_EQ(sinks.size(), 2u);
    // The clone adds two loads to a. Only a four-load limit keeps the input direct.
    const auto rank = timer.split_rank(cell, sinks.first(1), timer.initial.area);
    EXPECT_EQ(rank.has_value(), limit == 4);
    EXPECT_EQ(stats.journaled, limit == 4 ? 1u : 0u);
  }
}

TEST(Backsynth, HighFanout) {
  Fixture f(32);
  auto x = f.make("root", "NAND2x1", {f.top->get_input_pin("a"), f.top->get_input_pin("b")});
  for (unsigned i = 0; i < 32; ++i) {
    auto out = f.make("load" + std::to_string(i), "INVx1", {x});
    out.connect_sink(f.top->get_output_pin("y" + std::to_string(i)));
  }
  Options opts;
  opts.rounds = 1;
  opts.tie = false;
  opts.price_copies = false;
  auto win = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_EQ(win.area_price, 0.f);
  EXPECT_EQ(win.priced_out, 0u);
  EXPECT_GT(win.trials, 0u);
  EXPECT_GT(win.after, win.before);
  EXPECT_EQ(win.splits, 1u);
  EXPECT_GT(win.journaled, 0u);
  EXPECT_EQ(win.matched, 1u);
  EXPECT_EQ(win.fallback, 0u);
  EXPECT_LE(win.calls, opts.calls);
  // With wires a larger design is slower, and every copy pays for its area at the rate the spacing control measured.
  Fixture p(32);
  p.inputs.wire.cap_ff_um = 1;
  p.inputs.wire.fanout_um[1] = 0.1;
  auto z = p.make("root", "NAND2x1", {p.top->get_input_pin("a"), p.top->get_input_pin("b")});
  for (unsigned i = 0; i < 32; ++i) {
    p.make("load" + std::to_string(i), "INVx1", {z}).connect_sink(p.top->get_output_pin("y" + std::to_string(i)));
  }
  opts.price_copies = true;
  auto priced = optimize(p.library, "top", p.inputs, p.cells, p.seeds, opts);
  EXPECT_GT(priced.area_price, 0.f);
  EXPECT_GT(priced.commits, 0u);
  EXPECT_GT(priced.journaled, 0u);
  EXPECT_GT(priced.after, priced.before);
  EXPECT_LE(priced.calls, opts.calls);
  // Four readers behind long wires: a copy is a large share of this design, and spreading it costs more than the
  // copy gains. It is dropped without a trial.
  // The bounded pricing pool is independent of the remaining full timer calls.
  for (const auto calls : {12u, opts.calls}) {
    Fixture q(4);
    q.inputs.wire.cap_ff_um = 1;
    q.inputs.wire.fanout_um[1] = 10;
    auto w = q.make("root", "NAND2x1", {q.top->get_input_pin("a"), q.top->get_input_pin("b")});
    for (unsigned i = 0; i < 4; ++i) {
      q.make("load" + std::to_string(i), "INVx1", {w}).connect_sink(q.top->get_output_pin("y" + std::to_string(i)));
    }
    auto limits = opts;
    limits.calls = calls;
    auto dear = optimize(q.library, "top", q.inputs, q.cells, q.seeds, limits);
    EXPECT_GT(dear.area_price, 0.f);
    EXPECT_GT(dear.priced_out, 0u);
    EXPECT_LE(dear.calls, calls);
    EXPECT_EQ(dear.splits, 0u);
    EXPECT_GE(dear.after, dear.before);
  }
  // The loads are equally late, and each can ask for a root of its own. Tied, they share the copies up to the
  // fanout limit: the split and a stronger root in one transaction, for less slack left than the split alone.
  Fixture g(32);
  auto y = g.make("root", "NAND2x1", {g.top->get_input_pin("a"), g.top->get_input_pin("b")});
  for (unsigned i = 0; i < 32; ++i) {
    g.make("load" + std::to_string(i), "INVx1", {y}).connect_sink(g.top->get_output_pin("y" + std::to_string(i)));
  }
  opts.tie = true;
  auto tied = optimize(g.library, "top", g.inputs, g.cells, g.seeds, opts);
  EXPECT_EQ(tied.tied, 31u);
  EXPECT_GT(tied.after, win.after);
  EXPECT_LE(tied.area_after, tied.area_before + 6);
}
TEST(Backsynth, RejectedTiedTrialStillTriesTheCriticalRoot) {
  Fixture f(2);
  f.inputs.sdc_text += "set_input_delay -clock v 31 [get_ports a]\nset_input_delay -clock v 16 [get_ports b]\n";
  f.make("first", "INVx1", {f.top->get_input_pin("a")}).connect_sink(f.top->get_output_pin("y0"));
  auto weak = f.make("weak", "INVx1", {f.top->get_input_pin("b")});
  f.make("other", "INVx1", {weak}).connect_sink(f.top->get_output_pin("y1"));
  // The endpoints are one ps apart. Upsizing both at once overloads the second driver's input source, so the tied
  // group is refused and the members come in on their own.
  const auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, {.rounds = 1});
  EXPECT_GT(result.commits, 0u);
  EXPECT_EQ(result.tied, 0u);
  EXPECT_GT(result.tie_work, 0u);
  EXPECT_GE(result.after - result.before, 1 - 0.001);
}

TEST(Backsynth, InPlaceTrialsMatchAFullBinding) {
  // Two independent chains. Each edit is patched into the bound graph, alone and after the other, and must give the
  // timing a new binding of the edited library gives. Undone, the engine is back at the seed.
  Fixture f(2);
  const auto gate = [&](std::string_view name) {
    uint32_t type = 0;
    while (type < f.cells.size() && f.cells.gate(type).name != name) {
      ++type;
    }
    return type;
  };
  const auto inv = gate("INVx1"), nand = gate("NAND2x1");
  ASSERT_LT(std::max(inv, nand), f.cells.size());
  std::vector<Edit> edits;
  for (unsigned k = 0; k < 2; ++k) {
    const auto id = std::to_string(k);
    auto lead = f.make("lead" + id, "INVx1", {f.top->get_input_pin(k ? "b" : "a")});
    auto root = f.make("root" + id, "NAND2x1", {lead, f.top->get_input_pin("b")});
    f.make("tail" + id, "INVx1", {root}).connect_sink(f.top->get_output_pin("y" + id));
    Edit edit;
    edit.module = "top";
    edit.cone.push_back({"root" + id, nand});
    const auto cut = read_cut({root.get_master_node()}, edit.cone, f.cells);
    ASSERT_TRUE(cut);
    auto& r = edit.request;
    r.variables = static_cast<unsigned>(cut->leaves.size());
    ASSERT_EQ(r.variables, 2u);
    r.truth = cut->values.back();
    r.available = {
        {cut->values[0], 0, 0, 0},
        {cut->values[1], 0, 0, 0}
    };
    // The first input through two inverters, then the same gate.
    edit.plan.steps = {
        { inv,    {0}},
        { inv,    {2}},
        {nand, {3, 1}}
    };
    edit.plan.output = 4;
    ASSERT_TRUE(verify(r, f.cells, edit.plan));
    edits.push_back(std::move(edit));
  }
  Options options;
  Stats stats;
  Timer timer(*f.top, f.inputs, f.cells, options, stats);
  const auto full = [&](std::span<const Edit> list) {
    hhds::GraphLibrary copy;
    EXPECT_TRUE(copy_with_callees(copy, f.library, "top"));
    for (unsigned i = 0; i < list.size(); ++i) {
      EXPECT_TRUE(install(copy, list[i], f.cells, i));
    }
    Stats count;
    Timer fresh(*copy.find_io("top")->get_graph(), f.inputs, f.cells, options, count);
    return fresh.initial;
  };
  const auto same = [](const Trial_session::Result& a, const Score& d) {
    EXPECT_NEAR(a.worst, d.worst, 0.001);
    EXPECT_NEAR(a.total, d.total, 0.001);
    EXPECT_NEAR(a.area, d.area, 1e-6);
  };
  const auto& engine = timer.timing.engine();
  std::vector<float> before;
  for (uint32_t pin = 0; pin < timer.timing.bound().netlist->pins(); ++pin) {
    before.push_back(engine.slack(pin));
  }
  {
    Trial_session session(timer, timer.initial, timer.initial);
    session.mark();
    EXPECT_FALSE(session.apply(Edit{}, {}, 0));
    same(session.result(), timer.initial);
    for (unsigned k = 0; k < 2; ++k) {
      const auto at = session.mark();
      ASSERT_TRUE(session.apply(edits[k], {}, 0));
      same(session.result(), full(std::span(edits).subspan(k, 1)));
      session.undo(at);
      same(session.result(), timer.initial);
    }
    session.mark();
    ASSERT_TRUE(session.apply(edits[0], {}, 0));
    const auto at = session.mark();
    ASSERT_TRUE(session.apply(edits[1], {}, 1));
    same(session.result(), full(edits));
    // The cone is gone: the same window cannot be taken twice.
    session.mark();
    EXPECT_FALSE(session.apply(edits[1], {}, 2));
    session.undo(at);
    same(session.result(), full(std::span(edits).first(1)));
  }
  {
    // The design has lost a little at every endpoint since the seed, which accept() allowed. A trial that changes nothing
    // passes all the same, and one that makes its own endpoint slower does not.
    ASSERT_LT(timer.initial.worst, 0);
    auto seed = timer.initial;
    for (auto& [name, endpoint] : seed.endpoints) {
      endpoint.setup += .5F;
    }
    seed.worst += .5F;
    seed.total += .5F * static_cast<float>(seed.endpoints.size());
    Trial_session session(timer, seed, timer.initial);
    const auto at = session.mark();
    EXPECT_TRUE(session.protects(session.result()));
    ASSERT_TRUE(session.apply(edits[0], {}, 0));
    EXPECT_LT(session.result().total, timer.initial.total);
    EXPECT_FALSE(session.protects(session.result()));
    session.undo(at);
  }
  // Every lane of a pool answers as one session does, whatever it timed before.
  const auto run = [&](size_t threads, size_t kept) {
    Trial_pool pool(timer, timer.initial, timer.initial, threads);
    EXPECT_EQ(pool.lanes(), threads);
    std::vector<std::array<float, 2>> out(24);
    const auto time = [&](unsigned revision) {
      pool.each(out.size(), [&](Trial_session& session, size_t i) {
        const auto at = session.mark();
        out[i] = {-1, -1};
        if (session.apply(edits[i % 2], {}, revision)) {
          out[i] = {session.result().worst, session.result().total};
        }
        session.undo(at);
      });
      return out;
    };
    auto all = time(0);
    pool.narrow(kept);
    EXPECT_EQ(pool.lanes(), kept);
    std::atomic<size_t> took{0};
    pool.all([&](Trial_session& session) {
      ++took;
      session.mark();
      EXPECT_TRUE(session.apply(edits[0], {}, 0));
      same(session.result(), full(std::span(edits).first(1)));
    });
    EXPECT_EQ(took.load(), kept) << "the lanes left out miss the kept edit";
    const auto after = time(1);
    EXPECT_EQ(after[0][0], -1) << "the kept edit took this window";
    all.insert(all.end(), after.begin(), after.end());
    return all;
  };
  const auto alone = run(1, 1);
  EXPECT_EQ(alone, run(3, 3));
  EXPECT_EQ(alone, run(4, 2));
  EXPECT_EQ(alone, run(3, 1));
  ASSERT_EQ(timer.timing.bound().netlist->pins(), before.size());
  for (uint32_t pin = 0; pin < before.size(); ++pin) {
    EXPECT_EQ(engine.slack(pin), before[pin]);
  }
}

TEST(Backsynth, TheLanesOfAPoolStayWithinTheMemory) {
  constexpr uint64_t kGiB = uint64_t{1} << 30;
  EXPECT_EQ(lanes_within(9, kGiB / 2, 12 * kGiB), 9);
  EXPECT_EQ(lanes_within(16, kGiB, 4 * kGiB), 5);
  EXPECT_EQ(lanes_within(16, kGiB, kGiB - 1), 1) << "the timer itself is a lane without a copy";
  EXPECT_EQ(lanes_within(16, kGiB, 0), 1);
  EXPECT_EQ(lanes_within(16, kGiB, std::numeric_limits<uint64_t>::max()), 16) << "the memory of the machine is unknown";
}

TEST(Backsynth, TiedRootsTakeOnePlanInOneTransaction) {
  using tmap::test::timed_cell;
  auto text = tmap::test::sized_library();
  // The fold is faster and larger. On one bit alone it leaves the worst slack where the other bits hold it, so
  // the area buys nothing and the lone trial is refused.
  text.insert(text.rfind('}'), timed_cell("AND2", 1, 1, {"A", "B"}, {25, 25}, 1, "A&B") + timed_cell("OR2", 1, 1, {"A", "B"}, {25, 25}, 1, "A|B")
                                   + timed_cell("AO21", 3, 1, {"A", "B", "C"}, {5, 5, 5}, 1, "(A&B)|C"));
  const auto setup = [](Fixture& f, bool stale = false) {
    for (auto pin : {"a", "b", "c"}) {
      f.top->get_io()->set_bits(pin, 1);
    }
    for (unsigned k = 0; k < 3; ++k) {
      const auto id = std::to_string(k);
      auto term = f.make("term" + id, "AND2", {f.top->get_input_pin("a"), f.top->get_input_pin("b")});
      f.make(stale && k == 1 ? "moved" : "root" + id, "OR2", {term, f.top->get_input_pin("c")}).connect_sink(f.top->get_output_pin("y" + id));
    }
    auto seed = std::make_unique<Backseed>();
    seed->structure = "tied";
    f.seeds.regions.emplace("top", std::move(seed));
  };
  Fixture f(3, text, 3);
  setup(f);
  Options opts;
  opts.rounds = 1;
  opts.cache_directory = (std::filesystem::path(testing::TempDir()) / "tied-fold").string();
  auto result = optimize(f.library, "top", f.inputs, f.cells, f.seeds, opts);
  EXPECT_EQ(result.commits, 3u);
  EXPECT_EQ(result.tied, 2u);
  EXPECT_GT(result.after, result.before);
  auto top = f.library.find_io("top")->get_graph();
  for (unsigned k = 0; k < 3; ++k) {
    EXPECT_EQ(top->get_output_pin("y" + std::to_string(k)).get_driver_pin().get_master_node().get_subnode_io()->get_name(), "AO21");
  }
  ASSERT_EQ(result.stored, 3u);
  opts.replay = Replay::only;
  Fixture warm(3, text, 3);
  setup(warm);
  auto replay = optimize(warm.library, "top", warm.inputs, warm.cells, warm.seeds, opts);
  EXPECT_EQ(replay.replayed, 3u);
  EXPECT_EQ(replay.after, result.after);
  // A missing middle member leaves two valid edits. They no longer buy WNS, so the timer restores the seed.
  Fixture changed(3, text, 3);
  setup(changed, true);
  auto stale = optimize(changed.library, "top", changed.inputs, changed.cells, changed.seeds, opts);
  EXPECT_EQ(stale.skipped, 1u);
  EXPECT_TRUE(stale.reverted);
  EXPECT_EQ(stale.after, result.before);
}

TEST(Backsynth, TiedMembersShareAComplementUpToItsFanout) {
  Fixture f(3, tmap::test::sized_library(), 4);
  const auto gate = [&](std::string_view name) {
    uint32_t type = 0;
    while (type < f.cells.size() && f.cells.gate(type).name != name) {
      ++type;
    }
    return type;
  };
  const auto inv = gate("INVx1"), nand = gate("NAND2x1");
  ASSERT_LT(std::max(inv, nand), f.cells.size());
  auto select = f.top->get_input_pin("a");
  std::vector<Edit> edits;
  for (unsigned k = 0; k < 3; ++k) {
    const auto id = std::to_string(k);
    auto root = f.make("root" + id, "NAND2x1", {select, f.top->get_input_pin(std::string(1, static_cast<char>('b' + k)))});
    root.connect_sink(f.top->get_output_pin("y" + id));
    Edit edit;
    edit.module = "top";
    edit.cone.push_back({"root" + id, nand});
    auto cut = read_cut({root.get_master_node()}, edit.cone, f.cells);
    ASSERT_TRUE(cut);
    ASSERT_EQ(cut->leaves.size(), 2u);
    const unsigned s = cut->leaves[0] == select ? 0 : 1;
    auto& r = edit.request;
    r.variables = 2;
    r.truth = cut->values.back();
    r.available = {
        {cut->values[0], 0, 0, 0},
        {cut->values[1], 0, 0, 0}
    };
    // The select through two inverters, then the same gate: three cells, two of them a member can share.
    edit.plan.steps = {
        { inv,        {s}},
        { inv,        {2}},
        {nand, {3, 1 - s}}
    };
    edit.plan.output = 4;
    edit.group = k;
    edit.share = 2;
    ASSERT_TRUE(verify(r, f.cells, edit.plan));
    edits.push_back(std::move(edit));
  }
  for (unsigned k = 0; k < 3; ++k) {
    ASSERT_TRUE(install(f.library, edits[k], f.cells, 3 + k));
  }
  const auto driver = [](Node n, const char* pin) { return std::string(n.get_sink_pin(pin).get_driver_pin().get_master_node().get_name()); };
  const auto out = [&](const char* port) { return f.top->get_output_pin(port).get_driver_pin().get_master_node(); };
  // The second member reads the first one's pair of inverters. Its own cell keeps the name it would have had.
  EXPECT_EQ(out("y0").get_name(), "bs3_2");
  EXPECT_EQ(out("y1").get_name(), "bs4_2");
  EXPECT_EQ(driver(out("y1"), "A"), "bs3_1");
  // That fills the second inverter (share = 2), so the third member builds one on the still open first.
  EXPECT_EQ(out("y2").get_name(), "bs5_2");
  EXPECT_EQ(driver(out("y2"), "A"), "bs5_1");
  unsigned inverters = 0;
  for (auto n : f.top->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    inverters += n.get_subnode_io()->get_name() == "INVx1";
    if (n.get_name() == "bs5_1") {
      EXPECT_EQ(driver(n, "A"), "bs3_0");
    }
  }
  EXPECT_EQ(inverters, 3u);
  // A member of another transaction never reads them.
  auto late = edits[2];
  late.cone = {
      {"bs5_2", nand}
  };
  late.group = 1;
  ASSERT_TRUE(install(f.library, late, f.cells, 9));
  EXPECT_EQ(driver(out("y2"), "A"), "bs9_1");
}
}  // namespace
}  // namespace livehd::bsyn
