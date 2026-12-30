// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "post_route_size.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace livehd::placement {
namespace {
// A master: the resistance of its output and the capacitance of its input.
struct Strength {
  double ohm, ff;
};
const std::map<std::string, Strength> kStrengths{
    { "WEAK", {4, 1}},
    {  "MID", {2, 2}},
    {"STRONG", {1, 8}}
};
// A few chains of cells between an input port and an endpoint, where a cell takes its resistance times what hangs on it. A side cell
// hangs on the output of a cell and drives nothing that is timed.
class Chains final : public livehd::timing::Whatif {
public:
  struct Chain {
    std::vector<std::string> cells;
    double load;  // of the last cell
  };
  std::vector<Chain> chains;
  std::map<std::string, std::string> master;  // of each cell
  std::map<std::string, std::string> side;    // cell -> the side cell on its output
  std::map<std::string, double> more_load;    // of a cell, besides the next cell
  std::map<std::string, double> slowest;      // the most resistance times load that a cell may have
  double period = 100;
  size_t trials = 0;

  [[nodiscard]] size_t mark() const override { return edits_.size(); }
  void rollback(size_t mark) override {
    for (; edits_.size() > mark; edits_.pop_back()) {
      master[edits_.back().first] = edits_.back().second;
    }
  }
  void resize(const std::string& instance, const std::string& to) override {
    ++trials;
    if (!kStrengths.contains(to)) {
      throw std::invalid_argument(to);
    }
    edits_.emplace_back(instance, std::exchange(master.at(instance), to));
  }
  void add_cell(const std::string&, const std::string&) override { FAIL(); }
  void set_net(const physical::Rc_net&) override { FAIL(); }
  double load_of(const std::string& cell) const {
    double load = more_load.contains(cell) ? more_load.at(cell) : 0;
    for (const auto& chain : chains) {
      if (const auto at = std::ranges::find(chain.cells, cell); at != chain.cells.end()) {
        load += at + 1 == chain.cells.end() ? chain.load : kStrengths.at(master.at(*(at + 1))).ff;
      }
    }
    return load + (side.contains(cell) ? kStrengths.at(master.at(side.at(cell))).ff : 0);
  }
  double delay_of(const std::string& cell) const { return kStrengths.at(master.at(cell)).ohm * load_of(cell); }
  double slack(const Chain& chain) const {
    double left = period;
    for (const auto& cell : chain.cells) {
      left -= delay_of(cell);
    }
    return left;
  }
  static std::string end_of(size_t chain) { return "out" + std::to_string(chain); }
  double wns() override { return std::ranges::min(chains | std::views::transform([&](const Chain& c) { return slack(c); })); }
  double tns() override { return tns_below(0); }
  Pin_timing pin(const std::string& label) override {
    for (size_t i = 0; i < chains.size(); ++i) {
      if (label == end_of(i)) {
        return {.slack = slack(chains[i]), .arrival = {}, .required = {}, .slew = {}};
      }
    }
    return {};
  }
  std::optional<double> load(const std::string& driver) override { return load_of(Pin_label(driver).instance().str()); }
  std::vector<std::pair<std::string, double>> failing_endpoints(double below_ps) override {
    std::vector<std::pair<std::string, double>> ends;
    for (size_t i = 0; i < chains.size(); ++i) {
      if (slack(chains[i]) < below_ps) {
        ends.emplace_back(end_of(i), slack(chains[i]));
      }
    }
    std::ranges::sort(ends, {}, &std::pair<std::string, double>::second);
    return ends;
  }
  std::vector<std::string> setup_path(const std::string& endpoint) override {
    std::vector<std::string> path;
    for (size_t i = 0; i < chains.size(); ++i) {
      if (endpoint == end_of(i)) {
        path.push_back("in" + std::to_string(i));
        for (const auto& cell : chains[i].cells) {
          path.insert(path.end(), {cell + ":A", cell + ":Y"});
        }
        path.push_back(endpoint);
      }
    }
    return path;
  }
  std::pair<unsigned, double> electrical(const std::vector<std::string>& labels) override {
    unsigned violations = 0;
    for (const auto& label : labels) {
      const auto cell = Pin_label(label).instance().str();
      violations += slowest.contains(cell) && delay_of(cell) > slowest.at(cell);
    }
    return {violations, 0};
  }
  std::optional<std::pair<double, double>> arc(const std::string&, const std::string&, const std::string&, double, double) override { return {}; }
  std::optional<double> pin_capacitance(const std::string&, const std::string&) override { return {}; }
  double clock_period() override { return period; }

private:
  std::vector<std::pair<std::string, std::string>> edits_;  // cell, its master before
};

const std::vector<std::string> kAll{"WEAK", "MID", "STRONG"}, kNone;
// Every cell but the drivers d0, d1, ... may change. A change concerns the output of its cell and of the one in front of it.
Swap_search search_of(const Chains& timer, size_t max_swaps) {
  return {.masters = [](const std::string& cell) -> const std::vector<std::string>& { return cell.starts_with('d') ? kNone : kAll; },
          .around =
              [&timer](const std::string& cell) {
                std::vector<std::string> pins{cell + ":Y"};
                for (const auto& chain : timer.chains) {
                  for (size_t i = 1; i < chain.cells.size(); ++i) {
                    if (chain.cells[i] == cell) {
                      pins.push_back(chain.cells[i - 1] + ":Y");
                    }
                  }
                }
                for (const auto& [driver, load] : timer.side) {
                  if (load == cell) {
                    pins.push_back(driver + ":Y");
                  }
                }
                return pins;
              },
          .electrical = {},
          .max_swaps = max_swaps,
          .max_trials = 1000};
}
using Swaps = std::vector<Strength_swap>;

TEST(PostRouteSize, TheTimerSeesWhatAStrongerCellCostsItsDriver) {
  // Behind a weak driver the strongest gate is the fastest itself, 5 against 10 and 20, and the slowest with its driver: 37, 18, 24.
  Chains timer;
  timer.chains = {
      {{"d0", "g0"}, 5}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"g0", "WEAK"}
  };
  timer.period = 20;
  EXPECT_EQ(swaps_on_worst_paths(timer, search_of(timer, 8)), (Swaps{
                                                                  {"g0", "MID"}
  }));
  EXPECT_EQ(timer.mark(), 0u);
  EXPECT_EQ(timer.master.at("g0"), "WEAK");
}
TEST(PostRouteSize, TheNextChangeGoesToThePathThatIsTheWorstThen) {
  // The first path takes 22.4 and has two gates to gain with, h0 more than g0. The second path takes 21.9. With one change the first is
  // at 21.6, so that the second is the worst.
  Chains timer;
  timer.chains = {
      {{"d0", "g0", "h0"},   2.4},
      {      {"d1", "g1"}, 4.475}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"g0", "WEAK"},
      {"h0", "WEAK"},
      {"d1", "WEAK"},
      {"g1", "WEAK"}
  };
  timer.more_load = {
      {"g0", 1.2}
  };
  timer.period = 20;
  ASSERT_DOUBLE_EQ(timer.wns(), -2.4);
  EXPECT_EQ(swaps_on_worst_paths(timer, search_of(timer, 2)), (Swaps{
                                                                  {"h0", "MID"},
                                                                  {"g1", "MID"}
  }));
}
TEST(PostRouteSize, NoChangeAddsAnElectricalViolation) {
  Chains timer;
  timer.chains = {
      {{"d0", "g0"}, 5}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"g0", "WEAK"}
  };
  timer.period = 20;
  timer.slowest = {
      {"d0", 6}
  };
  EXPECT_TRUE(swaps_on_worst_paths(timer, search_of(timer, 8)).empty());
}
TEST(PostRouteSize, AnElectricalRepairMustNotCostThePaths) {
  // Two side cells are too weak for their loads. More strength cures both, but the one on the path slows its driver.
  Chains timer;
  timer.chains = {
      {{"d0", "e0"}, 5},
      {      {"d1"}, 0}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"e0",  "MID"},
      {"s0", "WEAK"},
      {"d1", "WEAK"},
      {"s1", "WEAK"}
  };
  timer.side = {
      {"d0", "s0"},
      {"d1", "s1"}
  };
  timer.more_load = {
      {"s0", 2},
      {"s1", 2}
  };
  timer.slowest = {
      {"s0", 6},
      {"s1", 6}
  };
  timer.period = 20;
  auto search = search_of(timer, 8);
  search.masters = [](const std::string&) -> const std::vector<std::string>& { return kNone; };
  search.electrical = {
      {"s0", "MID"},
      {"s1", "MID"}
  };
  EXPECT_EQ(swaps_on_worst_paths(timer, search), (Swaps{
                                                     {"s1", "MID"}
  }));
  EXPECT_EQ(timer.mark(), 0u);
}
TEST(PostRouteSize, ThePathsLeaveTheRepairsHalfOfTheChanges) {
  // Two paths can gain, as above, and a cell beside a third one is too weak for its load.
  Chains timer;
  timer.chains = {
      {{"d0", "g0", "h0"},   2.4},
      {      {"d1", "g1"}, 4.475},
      {            {"d2"},     0}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"g0", "WEAK"},
      {"h0", "WEAK"},
      {"d1", "WEAK"},
      {"g1", "WEAK"},
      {"d2", "WEAK"},
      {"s2", "WEAK"}
  };
  timer.side = {
      {"d2", "s2"}
  };
  timer.more_load = {
      {"g0", 1.2},
      {"s2",   2}
  };
  timer.slowest = {
      {"s2", 6}
  };
  timer.period = 20;
  auto search = search_of(timer, 2);
  search.electrical = {
      {"s2", "MID"}
  };
  EXPECT_EQ(swaps_on_worst_paths(timer, search), (Swaps{
                                                     {"h0", "MID"},
                                                     {"s2", "MID"}
  }));
  search.max_swaps = 1;
  EXPECT_EQ(swaps_on_worst_paths(timer, search), (Swaps{
                                                     {"h0", "MID"}
  }));
}
TEST(PostRouteSize, TheSearchKeepsToItsLimits) {
  Chains timer;
  timer.chains = {
      {{"d0", "g0"}, 5},
      {{"d1", "g1"}, 5}
  };
  timer.master = {
      {"d0", "WEAK"},
      {"g0", "WEAK"},
      {"d1", "WEAK"},
      {"g1", "WEAK"}
  };
  timer.period = 20;
  auto search = search_of(timer, 1);
  EXPECT_EQ(swaps_on_worst_paths(timer, search).size(), 1u);
  timer.trials = 0;
  search.max_swaps = 8;
  search.max_trials = 5;
  EXPECT_EQ(swaps_on_worst_paths(timer, search).size(), 1u);
  EXPECT_EQ(timer.trials, 5u);
}
TEST(PostRouteSize, DisplacedSignalIsInTheDeltaEvenWithoutACellEdit) {
  physical::Floorplan baseline;
  for (const auto name : {"driver", "neighbor", "stationary"}) {
    baseline.nets.push_back({.name = name, .wires = {{.type = "ROUTED"}}});
  }
  auto trial = baseline;
  std::swap(trial.nets.front(), trial.nets.back());
  EXPECT_TRUE(route_wire_delta(baseline, trial)->empty());
  trial.nets[1].wires.edit().emplace_back();
  const auto delta = route_wire_delta(baseline, trial);
  ASSERT_TRUE(delta);
  EXPECT_EQ(*delta, std::set<std::string>{"neighbor"});
  trial.nets[0].wires.clear();
  EXPECT_FALSE(route_wire_delta(baseline, trial));
  trial.nets = baseline.nets;
  trial.nets.pop_back();
  EXPECT_FALSE(route_wire_delta(baseline, trial));
}
}  // namespace
}  // namespace livehd::placement
