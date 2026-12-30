// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_trunk.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <random>

using namespace livehd::pcrs;
namespace {
const std::vector<Clock_driver> buffers{
    {"small", "A", "Z", 1,  40, 1, 400, 200, 0, 5, 200},
    {"large", "A", "Z", 3, 120, 3, 130, 200, 0, 6, 200}
};
Clock_driver gate(double ohm) { return {"gate", "A", "Z", 1, 0, 1, ohm, 0, 0, 5}; }

Trunk_model trunk_model() {
  return {
      .drivers = buffers, .rc = {40, .1, 40, .1},
           .fanout = 8, .source = {.master = "port"}
  };
}
Trunk_pin pin_at(double x, double y, double cap_ff, double weight = 1, double max_slew_ps = 0) { return {x, y, weight, {{cap_ff, max_slew_ps}}}; }

// Places at equal distances to the right of the source.
std::vector<Clock_place> line(size_t steps, double um = 10) {
  std::vector<Clock_place> ways;
  for (size_t i = 0; i <= steps; ++i) {
    ways.push_back({um * double(steps - i), 0, std::min(i + 1, steps), {}});
  }
  return ways;
}

// When the clock reaches each pin, the area of the stages, and whether each of them keeps its limits.
struct Result {
  std::vector<double> arrival_ps;
  double area = 0;
  bool legal = true;
};
Result follow(const Trunk& trunk, const std::vector<Clock_place>& ways, const std::vector<Trunk_pin>& pins, const Trunk_model& model) {
  Result result{std::vector<double>(pins.size(), -1)};
  std::vector<unsigned> driven(trunk.stages.size());
  const auto ohm = [&](double dx, double dy) { return std::abs(dx) * model.rc[0] + std::abs(dy) * model.rc[2]; };
  const auto ff = [&](double dx, double dy) { return std::abs(dx) * model.rc[1] + std::abs(dy) * model.rc[3]; };
  // Every place that a net passes gets the load behind it, along the ways.
  const auto net = [&](const Clock_driver& driver, size_t place, const std::vector<size_t>& to_pins, const std::vector<size_t>& to_stages, double more_ff,
                       double start, const std::function<void(size_t, double)>& stage_at) {
    std::vector<double> cap(ways.size());
    const auto home = [&](size_t pin) {
      return size_t(std::ranges::find_if(ways, [&](const Clock_place& p) { return std::ranges::contains(p.leaves, pin); }) - ways.begin());
    };
    const auto dx = [&](size_t pin) { return pins[pin].x_um - ways[home(pin)].x; };
    const auto dy = [&](size_t pin) { return pins[pin].y_um - ways[home(pin)].y; };
    std::vector<char> on(ways.size());
    const auto mark = [&](size_t at) {
      for (; at != place; at = ways[at].up) {
        on[at] = 1;
      }
    };
    for (const auto pin : to_pins) {
      cap[home(pin)] += pins[pin].sizes.at(trunk.sizes[pin]).cap_ff + ff(dx(pin), dy(pin));
      mark(home(pin));
    }
    for (const auto stage : to_stages) {
      cap[trunk.stages[stage].place] += model.drivers[trunk.stages[stage].driver].input_ff;
      mark(trunk.stages[stage].place);
    }
    std::vector<double> wire(ways.size());
    for (size_t i = 0; i < ways.size(); ++i) {
      if (on[i]) {
        cap[ways[i].up] += cap[i] + ff(ways[ways[i].up].x - ways[i].x, ways[ways[i].up].y - ways[i].y);
      }
    }
    for (size_t i = ways.size(); i-- > 0;) {
      if (on[i]) {
        const double x = ways[ways[i].up].x - ways[i].x, y = ways[ways[i].up].y - ways[i].y;
        wire[i] = wire[ways[i].up] + 1e-3 * ohm(x, y) * (cap[i] + ff(x, y) / 2);
      }
    }
    double most = 0, limit = std::numeric_limits<double>::infinity();
    const auto least = [&](double slew_ps) { limit = slew_ps > 0 ? std::min(limit, slew_ps) : limit; };
    std::vector<double> pin_ps;
    for (const auto pin : to_pins) {
      const auto& size = pins[pin].sizes.at(trunk.sizes[pin]);
      pin_ps.push_back(wire[home(pin)] + 1e-3 * ohm(dx(pin), dy(pin)) * (size.cap_ff + ff(dx(pin), dy(pin)) / 2));
      most = std::max(most, pin_ps.back());
      least(size.max_slew_ps);
    }
    for (const auto stage : to_stages) {
      most = std::max(most, wire[trunk.stages[stage].place]);
      least(model.drivers[trunk.stages[stage].driver].input_max_slew_ps);
    }
    const bool source = &driver == &model.source, beside = source && to_pins.empty() && trunk.stages[to_stages.at(0)].place == place;
    const size_t inputs = to_pins.size() + to_stages.size();
    least(driver.max_slew_ps);
    least(source ? 0 : model.max_slew_ps);
    const double load = cap[place] + more_ff;
    const auto [delay, slew] = clock_drive(driver, load, most);
    result.legal &= inputs <= (source ? std::max<size_t>(model.source_inputs, beside) : model.fanout) && (!driver.max_fanout || inputs <= driver.max_fanout)
                    && (driver.max_load_ff <= 0 || load <= driver.max_load_ff + 1e-9) && slew <= limit + 1e-9
                    && (source || !model.room || driver.side_um <= model.room(ways[place].x, ways[place].y));
    const double out = start + delay + model.slew_gain * (slew - model.reference_slew_ps);
    for (size_t i = 0; i < to_pins.size(); ++i) {
      const size_t pin = to_pins[i];
      const auto& size = pins[pin].sizes.at(trunk.sizes[pin]);
      EXPECT_EQ(result.arrival_ps[pin], -1);
      result.arrival_ps[pin] = out + pin_ps[i] + size.delay_ps;
      result.area += size.area_um2;
    }
    for (const auto stage : to_stages) {
      ++driven[stage];
      stage_at(stage, out + wire[trunk.stages[stage].place]);
    }
  };
  const std::function<void(size_t, double)> stage_at = [&](size_t id, double start) {
    const auto& stage = trunk.stages[id];
    for (const auto below : stage.stages) {
      EXPECT_LT(below, id);
    }
    result.area += model.drivers[stage.driver].area_um2;
    net(model.drivers[stage.driver], stage.place, stage.pins, stage.stages, 0, start, stage_at);
  };
  net(model.source, ways.size() - 1, trunk.pins, trunk.roots, model.source_ff, 0, stage_at);
  EXPECT_TRUE(std::ranges::all_of(driven, [](unsigned n) { return n == 1; }));
  EXPECT_FALSE(std::ranges::contains(result.arrival_ps, -1));
  return result;
}
double cost(const Result& result, const std::vector<Trunk_pin>& pins, const Trunk_model& model) {
  double sum = result.legal ? model.area_price * result.area : std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < pins.size(); ++i) {
    sum += pins[i].weight * result.arrival_ps[i];
  }
  return sum;
}

// The best of all trunks with one stage or none at each of the places, which then drives everything behind it, and with every size of the
// pins. The planner may also leave some of it on the way: it can only be better.
double least_cost(const std::vector<Clock_place>& ways, const std::vector<Trunk_pin>& pins, const Trunk_model& model) {
  double least = std::numeric_limits<double>::infinity();
  size_t sizes = 1, choices = 1;
  for (const auto& pin : pins) {
    sizes *= pin.sizes.size();
  }
  for (size_t i = 0; i < ways.size(); ++i) {
    choices *= model.drivers.size() + 1;
  }
  for (size_t choice = 0; choice < choices * sizes; ++choice) {
    size_t left = choice;
    Trunk other;
    for (const auto& pin : pins) {
      other.sizes.push_back(left % pin.sizes.size());
      left /= pin.sizes.size();
    }
    std::vector<std::vector<size_t>> open_pins(ways.size()), open_stages(ways.size());
    for (size_t i = 0; i < ways.size(); ++i, left /= model.drivers.size() + 1) {
      open_pins[i].insert(open_pins[i].end(), ways[i].leaves.begin(), ways[i].leaves.end());
      if (const size_t driver = left % (model.drivers.size() + 1)) {
        other.stages.push_back({driver - 1, i, open_pins[i], open_stages[i]});
        open_pins[i].clear();
        open_stages[i] = {other.stages.size() - 1};
      }
      if (i + 1 < ways.size()) {
        auto& up_pins = open_pins[ways[i].up];
        auto& up_stages = open_stages[ways[i].up];
        up_pins.insert(up_pins.end(), open_pins[i].begin(), open_pins[i].end());
        up_stages.insert(up_stages.end(), open_stages[i].begin(), open_stages[i].end());
      }
    }
    other.pins = open_pins.back();
    other.roots = open_stages.back();
    least = std::min(least, cost(follow(other, ways, pins, model), pins, model));
  }
  return least;
}
}  // namespace

TEST(ClockTrunk, ALongWayGetsItsStagesAtTheBestDistance) {
  auto ways = line(120);
  ways.front().leaves = {0};
  const std::vector<Trunk_pin> pins{pin_at(1200, 0, 1)};
  const auto model = trunk_model();
  const auto trunk = plan_trunk(ways, pins, model);
  ASSERT_TRUE(trunk);
  const auto result = follow(*trunk, ways, pins, model);
  EXPECT_TRUE(result.legal);
  const double ps = result.arrival_ps[0];
  // The pace of a chain of equal stages, for the best buffer and distance.
  double pace = std::numeric_limits<double>::infinity();
  for (const auto& buffer : buffers) {
    for (double um = 10; um < 400; um += 10) {
      pace = std::min(pace, (clock_drive(buffer, .1 * um + buffer.input_ff, 0).delay_ps + 1e-3 * 40 * um * (.05 * um + buffer.input_ff)) / um);
    }
  }
  EXPECT_LT(ps, 1.03 * pace * 1200 + 10);
  EXPECT_GT(ps, .95 * pace * 1200);
  EXPECT_TRUE(trunk->pins.empty());
  ASSERT_EQ(trunk->roots.size(), 1u);
  EXPECT_EQ(trunk->stages[trunk->roots[0]].place, ways.size() - 1);  // beside a port
  // Ten times as many places are no worse.
  auto fine = line(1200, 1);
  fine.front().leaves = {0};
  const auto finer = plan_trunk(fine, pins, model);
  ASSERT_TRUE(finer);
  EXPECT_LT(follow(*finer, fine, pins, model).arrival_ps[0], ps + .5);
}

TEST(ClockTrunk, TheLeavesThatCountMostGetTheClockFirst) {
  // One way to a far leaf, and pins beside it. A stage in front of them takes their load off the way, and costs them more than that.
  auto ways = line(60);
  std::vector<Trunk_pin> pins{pin_at(600, 0, 1, 100)};
  ways.front().leaves = {0};
  for (const size_t at : {12, 24, 36, 48}) {
    ways[at].leaves = {pins.size()};
    pins.push_back(pin_at(ways[at].x, 5, 8));
  }
  const auto model = trunk_model();
  const auto arrivals = [&](const std::vector<Clock_place>& on, const std::vector<Trunk_pin>& to) {
    const auto trunk = plan_trunk(on, to, model);
    EXPECT_TRUE(trunk);
    const auto result = follow(*trunk, on, to, model);
    EXPECT_TRUE(result.legal);
    return result.arrival_ps;
  };
  auto alone = line(60);
  alone.front().leaves = {0};
  const double least = arrivals(alone, {pins[0]})[0];
  const auto far_first = arrivals(ways, pins);
  EXPECT_LT(far_first[0], 1.15 * least);
  pins[0].weight = .01;
  const auto near_first = arrivals(ways, pins);
  EXPECT_GT(near_first[0], far_first[0] + 5);
  const auto near = [](const std::vector<double>& ps) { return std::accumulate(ps.begin() + 1, ps.end(), 0.); };
  EXPECT_LT(near(near_first), near(far_first) - 5);
}

TEST(ClockTrunk, NoOtherChoiceOnASmallTreeIsBetter) {
  // Every stage or none, with either buffer, at each of the places. The best of all is the one that the planner finds.
  std::vector<Clock_place> ways{
      {200,  60, 2,    {0}},
      {200, -80, 2, {1, 2}},
      {200,   0, 3,     {}},
      {100,   0, 4,    {3}},
      {  0,   0, 4,     {}}
  };
  const std::vector<Trunk_pin> pins{pin_at(210, 60, 6), pin_at(200, -90, 9, 2), pin_at(190, -80, 2), pin_at(100, 10, 4, 5)};
  for (const auto& [price, gain] : {
           std::pair{ 0., 0.},
           { 3., .3},
           {40., 0.},
           { 0., .3}
  }) {
    for (const double ohm : {0., 900.}) {
      auto model = trunk_model();
      model.area_price = price;
      model.slew_gain = gain;
      model.reference_slew_ps = 20;
      if (ohm > 0) {
        model.source = gate(ohm);
        model.source_ff = 3;
        model.source_inputs = model.fanout;
      }
      const auto trunk = plan_trunk(ways, pins, model);
      ASSERT_TRUE(trunk);
      const double found = cost(follow(*trunk, ways, pins, model), pins, model);
      const double least = least_cost(ways, pins, model);
      EXPECT_LE(found, least + .2) << price << ' ' << ohm;
    }
  }
}

TEST(ClockTrunk, DearAreaLeavesStagesOut) {
  auto ways = line(80);
  std::vector<Trunk_pin> pins;
  for (size_t at = 0; at < 80; at += 8) {
    ways[at].leaves = {pins.size()};
    pins.push_back(pin_at(ways[at].x, 0, 2, 24));
  }
  auto model = trunk_model();
  const auto fast = plan_trunk(ways, pins, model);
  model.area_price = 300;
  const auto small = plan_trunk(ways, pins, model);
  ASSERT_TRUE(fast);
  ASSERT_TRUE(small);
  const auto a = follow(*fast, ways, pins, model), b = follow(*small, ways, pins, model);
  EXPECT_LT(b.area, .8 * a.area);
  EXPECT_LT(cost(b, pins, model), cost(a, pins, model));
  EXPECT_LT(a.arrival_ps[0], b.arrival_ps[0]);
}

TEST(ClockTrunk, StagesStandWhereTheyHaveRoomAndKeepTheLimits) {
  // Nothing stands between 200 and 300 um, and only small buffers between 300 and 400.
  auto ways = line(60);
  std::erase_if(ways, [](const Clock_place& p) { return p.x > 205 && p.x < 295; });
  for (size_t i = 0; i < ways.size(); ++i) {
    ways[i].up = std::min(i + 1, ways.size() - 1);
  }
  ways.front().leaves = {0};
  std::vector<Trunk_pin> pins{pin_at(600, 0, 4, 1, 40)};
  auto drivers = buffers;
  drivers[1].side_um = 1;
  auto model = trunk_model();
  model.drivers = drivers;
  model.max_slew_ps = 60;
  model.room = [](double x, double) { return x > 295 && x < 405 ? .5 : 5.; };
  const auto trunk = plan_trunk(ways, pins, model);
  ASSERT_TRUE(trunk);
  size_t between = 0;
  for (const auto& stage : trunk->stages) {
    const double x = ways[stage.place].x;
    between += x > 295 && x < 405;
    EXPECT_TRUE(x < 295 || x > 405 || stage.driver == 0) << x;
  }
  EXPECT_GT(between, 0u);
  EXPECT_TRUE(follow(*trunk, ways, pins, model).legal);
  // A load that no buffer may drive, and one that is too far from the last place.
  pins[0] = pin_at(600, 0, 500, 1, 40);
  EXPECT_FALSE(plan_trunk(ways, pins, model));
  pins[0] = pin_at(600, 3000, 4, 1, 40);
  EXPECT_FALSE(plan_trunk(ways, pins, model));
  EXPECT_FALSE(plan_trunk({}, {}, model));
}

TEST(ClockTrunk, MoreWaysMeetAtAPlaceThanAStageMayDrive) {
  // Eight leaves on ways of their own to one place, where a stage may drive two to four.
  std::vector<Clock_place> ways;
  std::vector<Trunk_pin> pins;
  for (size_t i = 0; i < 8; ++i) {
    pins.push_back(pin_at(210 + 10. * double(i), 0, 2));
    ways.push_back({pins.back().x_um, 0, 8, {i}});
  }
  ways.push_back({200, 0, 9, {}});
  ways.push_back({0, 0, 9, {}});
  auto model = trunk_model();
  for (model.fanout = 2; model.fanout <= 4; ++model.fanout) {
    const auto trunk = plan_trunk(ways, pins, model);
    EXPECT_TRUE(trunk);
    if (trunk) {
      EXPECT_TRUE(follow(*trunk, ways, pins, model).legal);  // and every leaf has the clock
    }
  }
  // No buffer stands there: no trunk, not one without some of the leaves.
  model.fanout = 2;
  model.room = [](double x, double) { return x > 100 ? 0. : 5.; };
  auto drivers = buffers;
  drivers[0].side_um = drivers[1].side_um = 1;
  model.drivers = drivers;
  EXPECT_FALSE(plan_trunk(ways, pins, model));
}

TEST(ClockTrunk, ASourceDrivesWhatItCan) {
  auto ways = line(4);
  ways[0].leaves = {0};
  ways[2].leaves = {1};
  const std::vector<Trunk_pin> pins{pin_at(40, 0, 1), pin_at(20, 0, 1)};
  auto model = trunk_model();
  model.source = gate(300);
  const auto beside = plan_trunk(ways, pins, model);
  ASSERT_TRUE(beside);
  ASSERT_EQ(beside->roots.size(), 1u);
  EXPECT_EQ(beside->stages[beside->roots[0]].place, ways.size() - 1);
  model.source_inputs = 1;
  const auto one = plan_trunk(ways, pins, model);
  ASSERT_TRUE(one);
  EXPECT_EQ(one->pins.size() + one->roots.size(), 1u);
  model.source_inputs = model.fanout;
  const auto both = plan_trunk(ways, pins, model);
  ASSERT_TRUE(both);
  EXPECT_TRUE(both->stages.empty());
  EXPECT_EQ(both->pins, (std::vector<size_t>{0, 1}));
  model.source = gate(4000);
  const auto weak = plan_trunk(ways, pins, model);
  ASSERT_TRUE(weak);
  EXPECT_EQ(weak->roots.size() + weak->pins.size(), 1u);
  EXPECT_FALSE(weak->stages.empty());
}

TEST(ClockTrunk, ASlowEdgeCountsBehindIt) {
  // One stage at the source can drive all the pins, with a slow edge. Many clock pins wait for each of them.
  auto ways = line(30);
  std::vector<Trunk_pin> pins;
  for (size_t at = 0; at < 30; at += 5) {
    ways[at].leaves = {pins.size()};
    pins.push_back(pin_at(ways[at].x, 0, 2, 20));
  }
  auto model = trunk_model();
  model.area_price = 60;
  const auto blind = plan_trunk(ways, pins, model);
  model.reference_slew_ps = 20;
  model.slew_gain = .3;
  const auto aware = plan_trunk(ways, pins, model);
  ASSERT_TRUE(blind);
  ASSERT_TRUE(aware);
  const auto a = follow(*blind, ways, pins, model), b = follow(*aware, ways, pins, model);
  EXPECT_LT(cost(b, pins, model), .97 * cost(a, pins, model));
  EXPECT_GT(b.area, a.area);
}

TEST(ClockTrunk, NoPinIsLeftOutWhereWaysMeet) {
  // A stage drives one input only: nothing can drive three of them.
  std::vector<Clock_place> ways{
      {0, 0, 0, {0, 1, 2}}
  };
  const std::vector<Trunk_pin> pins{pin_at(0, 10, 1), pin_at(10, 0, 1), pin_at(10, 10, 1)};
  auto model = trunk_model();
  model.fanout = 1;
  EXPECT_FALSE(plan_trunk(ways, pins, model));
  model.fanout = 3;
  const auto trunk = plan_trunk(ways, pins, model);
  ASSERT_TRUE(trunk);
  EXPECT_TRUE(follow(*trunk, ways, pins, model).legal);
}

TEST(ClockTrunk, ALeafGetsTheSizeThatPaysOnItsPlace) {
  // The larger size is faster, takes area, and loads the stage in front of it.
  auto ways = line(30);
  ways[0].leaves = {0};
  ways[15].leaves = {1};
  const std::vector<Trunk_pin::Size> sizes{
      {1, 0,   40, 1},
      {4, 0,   25, 4},
      {9, 0, 24.5, 9}
  };
  std::vector<Trunk_pin> pins{
      {300, 0, 1, sizes},
      {150, 0, 1, sizes}
  };
  auto model = trunk_model();
  const auto chosen = [&] {
    const auto trunk = plan_trunk(ways, pins, model);
    EXPECT_TRUE(trunk);
    const double found = cost(follow(*trunk, ways, pins, model), pins, model);
    // No pair of fixed sizes is better.
    for (size_t a = 0; a < sizes.size(); ++a) {
      for (size_t b = 0; b < sizes.size(); ++b) {
        auto fixed = pins;
        fixed[0].sizes = {sizes[a]};
        fixed[1].sizes = {sizes[b]};
        const auto other = plan_trunk(ways, fixed, model);
        EXPECT_TRUE(other);
        EXPECT_LE(found, cost(follow(*other, ways, fixed, model), fixed, model) + .1);
      }
    }
    return trunk->sizes;
  };
  EXPECT_EQ(chosen(), (std::vector<size_t>{1, 1}));
  model.area_price = 20;
  EXPECT_EQ(chosen(), (std::vector<size_t>{0, 0}));
  pins[1].weight = 24;
  EXPECT_EQ(chosen(), (std::vector<size_t>{0, 1}));
}

TEST(ClockTrunk, NoOtherChoiceWithinTheLimitsIsBetter) {
  // Small random trees, with limits that many of the choices break.
  std::mt19937 random(1);
  const auto one_of = [&](std::initializer_list<double> values) { return values.begin()[random() % values.size()]; };
  size_t legal = 0;
  for (size_t trial = 0; trial < 400; ++trial) {
    std::vector<Clock_place> ways(2 + random() % 3);
    std::vector<Trunk_pin> pins;
    std::vector<char> passed(ways.size());
    std::vector<double> rooms(ways.size());
    for (size_t i = ways.size() - 1; i-- > 0;) {
      auto& way = ways[i];
      way.up = i + 1 + random() % (ways.size() - i - 1);
      passed[way.up] = 1;
      (random() % 2 ? way.x : way.y) = one_of({40, 90, 150});
      way.x += ways[way.up].x;
      way.y += ways[way.up].y;
    }
    for (size_t i = 0; i < ways.size(); ++i) {
      rooms[i] = one_of({0, 2, 2});
      if (!passed[i] || random() % 3 == 0) {
        ways[i].leaves = {pins.size()};
        pins.push_back(pin_at(ways[i].x, ways[i].y + 5, one_of({1, 4, 9}), one_of({0, 1, 6}), one_of({0, 30, 70})));
        if (random() % 2) {
          pins.back().sizes.push_back({1.5 * pins.back().sizes[0].cap_ff, 0, one_of({0, 9}), one_of({0, 2})});
          pins.back().sizes[0].delay_ps = 8;
        }
      }
    }
    auto drivers = buffers;
    for (auto& driver : drivers) {
      driver.max_load_ff = one_of({0, 15, 30});
      driver.max_slew_ps = one_of({0, 40, 80});
      driver.input_max_slew_ps = one_of({0, 25, 60});
      driver.max_fanout = size_t(one_of({0, 0, 1, 2}));
    }
    drivers[1].side_um = 1;
    Trunk_model model{
        .drivers = drivers, .rc = {20, .1, 45, .2},
             .fanout = 2 + random() % 2, .area_price = one_of({0, 10}
             )
    };
    model.max_slew_ps = one_of({0, 35, 70});
    model.slew_gain = one_of({0, .3});
    model.reference_slew_ps = 20;
    model.source_inputs = size_t(one_of({0, 1, 8}));
    model.source = gate(one_of({300, 1500}));
    model.source.max_load_ff = one_of({0, 5, 20});
    model.source.max_slew_ps = one_of({0, 30});
    model.source.max_fanout = size_t(one_of({0, 1, 2}));
    model.source_ff = one_of({0, 3});
    model.room = [&](double x, double y) {
      return rooms[size_t(std::ranges::find_if(ways, [&](const Clock_place& way) { return way.x == x && way.y == y; }) - ways.begin())];
    };
    const auto trunk = plan_trunk(ways, pins, model);
    const double least = least_cost(ways, pins, model);
    if (std::isfinite(least)) {
      ++legal;
      ASSERT_TRUE(trunk) << trial;
      EXPECT_LE(cost(follow(*trunk, ways, pins, model), pins, model), 1.001 * least + .1) << trial;
    }
  }
  EXPECT_GT(legal, 100u);
}

TEST(ClockTrunk, AnyNumberOfPinsMayMeetAtAPlace) {
  // Their load is so small that no stage would pay for itself: only the fanout asks for one.
  auto ways = line(10);
  auto drivers = buffers;
  auto model = trunk_model();
  model.drivers = drivers;
  for (const size_t fanout : {0, 4}) {
    drivers[0].max_fanout = drivers[1].max_fanout = fanout;
    for (const size_t count : {8, 9, 10, 40}) {
      const std::vector<Trunk_pin> pins(count, pin_at(100, 0, .01));
      ways[0].leaves.resize(count);
      std::iota(ways[0].leaves.begin(), ways[0].leaves.end(), 0);
      const auto trunk = plan_trunk(ways, pins, model);
      ASSERT_TRUE(trunk) << count;
      EXPECT_TRUE(follow(*trunk, ways, pins, model).legal) << count;
    }
  }
}

TEST(ClockTrunk, LeavesThatCountLittleShareAStage) {
  // Four of them stand beside the way to a leaf that counts more. One stage takes the load of all of them off the way.
  auto ways = line(60);
  ways[0].leaves = {0};
  ways[30].leaves = {1, 2, 3, 4};
  std::vector<Trunk_pin> pins(5, pin_at(300, 5, 2));
  pins[0] = pin_at(600, 0, 1, 100);
  const auto trunk = plan_trunk(ways, pins, trunk_model());
  ASSERT_TRUE(trunk);
  EXPECT_TRUE(std::ranges::any_of(trunk->stages, [](const Trunk_stage& stage) { return stage.pins == std::vector<size_t>{1, 2, 3, 4}; }));
}

TEST(ClockTrunk, ASizeThatAcceptsASlowerClockIsNotForgotten) {
  // The other one is better in everything else, and no buffer drives it through the last hundred microns.
  auto ways = line(20);
  ways[0].leaves = {0};
  const std::vector<Trunk_pin> pins{
      {300, 0, 1, {{1, 30, 20, 1}, {2, 0, 21, 2}}}
  };
  const auto trunk = plan_trunk(ways, pins, trunk_model());
  ASSERT_TRUE(trunk);
  EXPECT_EQ(trunk->sizes, std::vector<size_t>{1});
}

TEST(ClockTrunk, AWeakSourceGetsAStageThatItCanDrive) {
  auto ways = line(10);
  ways[0].leaves = {0};
  const std::vector<Trunk_pin> pins{pin_at(100, 0, 60)};
  auto model = trunk_model();
  model.source = gate(300);
  const auto first = [&] {
    const auto trunk = plan_trunk(ways, pins, model);
    EXPECT_TRUE(trunk && trunk->roots.size() == 1);
    return trunk ? trunk->stages[trunk->roots[0]].driver : 9;
  };
  EXPECT_EQ(first(), 1u);
  model.source.max_load_ff = 2;  // the small buffer
  EXPECT_EQ(first(), 0u);
  model.source.max_load_ff = .5;  // none of them: the planner adds what is missing
  EXPECT_EQ(first(), 1u);
}

TEST(ClockTrunk, TheNumberOfPlansOfANetHasALimit) {
  // Every size of these pins pays: it takes as much less area as it adds load. The eight pins of a branch have 6^8 plans then, and both
  // branches together the square of that.
  const std::vector<Clock_place> ways{
      {40,  0, 2,       {0, 1, 2, 3, 4, 5, 6, 7}},
      { 0, 40, 2, {8, 9, 10, 11, 12, 13, 14, 15}},
      { 0,  0, 2,                             {}}
  };
  std::vector<Trunk_pin> pins;
  double least = 1;  // the small buffer beside the source
  for (size_t i = 0; i < 16; ++i) {
    pins.push_back({ways[i / 8].x, ways[i / 8].y, 0, {}});
    for (size_t k = 0; k < 6; ++k) {
      const double more = 1e-6 * double(k) * std::pow(6, i % 8);
      pins[i].sizes.push_back({1 + more, 0, 0, 3 - more});
    }
    least += pins[i].sizes.back().area_um2;
  }
  auto model = trunk_model();
  model.fanout = pins.size();
  model.area_price = 1;
  const auto trunk = plan_trunk(ways, pins, model);
  ASSERT_TRUE(trunk);
  const auto result = follow(*trunk, ways, pins, model);
  EXPECT_TRUE(result.legal);
  EXPECT_LT(result.area, 1.001 * least);
}

TEST(ClockTrunk, TheSourceGetsTheSizeThatPaysForWhatIsBehindIt) {
  // Three sizes of a gate in front of two arms. A larger one is faster and dearer, for its area and for its input.
  auto ways = line(12);
  ways[0].leaves = {0};
  ways[6].leaves = {1};
  std::vector<Trunk_pin> pins{pin_at(120, 0, 2), pin_at(60, 0, 2)};
  const auto size = [](const char* name, double ohm, double um2, double price_ps) {
    auto driver = gate(ohm);
    driver.master = name;
    driver.area_um2 = um2;
    return Clock_source::Size{driver, price_ps};
  };
  const std::vector sizes{size("medium", 900, 2, 20), size("strong", 300, 4, 60)};
  auto model = trunk_model();
  model.source = gate(3000);
  model.area_price = 5;
  model.source_inputs = model.fanout;
  const auto chosen = [&]() -> std::string {
    model.source_sizes = sizes;
    const auto trunk = plan_trunk(ways, pins, model);
    EXPECT_TRUE(trunk);
    // The best trunk behind each size alone.
    model.source_sizes = {};
    std::string best = model.source.master;
    double least = plan_trunk(ways, pins, model)->cost;
    for (const auto& other : sizes) {
      auto alone = model;
      alone.source = other.driver;
      const auto behind = plan_trunk(ways, pins, alone);
      EXPECT_NEAR(behind->cost, cost(follow(*behind, ways, pins, alone), pins, alone), 1e-6);
      if (const double sum = behind->cost + other.price_ps + model.area_price * (other.driver.area_um2 - model.source.area_um2); sum < least) {
        least = sum;
        best = other.driver.master;
      }
    }
    EXPECT_NEAR(trunk->cost, least, 1e-6);
    EXPECT_EQ(trunk->source_size ? sizes[*trunk->source_size].driver.master : model.source.master, best);
    return best;
  };
  EXPECT_EQ(chosen(), "gate");
  pins[0].weight = pins[1].weight = 4;
  EXPECT_EQ(chosen(), "medium");
  pins[0].weight = pins[1].weight = 60;
  EXPECT_EQ(chosen(), "strong");
}

TEST(ClockTrunk, ASourceThatIsTooWeakGetsAStrongerCell) {
  auto ways = line(4);
  ways[0].leaves = {0};
  const std::vector<Trunk_pin> pins{pin_at(40, 0, 1)};
  auto weak = gate(3000), strong = gate(1000);
  weak.max_load_ff = .5;  // less than any input
  const std::vector sizes{
      Clock_source::Size{strong, 1e6}
  };
  auto model = trunk_model();
  model.source = weak;
  const auto alone = plan_trunk(ways, pins, model);
  ASSERT_TRUE(alone);  // the planner has to help it
  model.source_sizes = sizes;
  const auto trunk = plan_trunk(ways, pins, model);
  ASSERT_TRUE(trunk);
  EXPECT_EQ(trunk->source_size, 0u);
}
