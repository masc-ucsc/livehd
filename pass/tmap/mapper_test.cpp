// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapper.hpp"

#include <algorithm>
#include <random>
#include <string>

#include "gtest/gtest.h"
#include "pass/timing/virtual_tree.hpp"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {

std::vector<uint64_t> patterns(size_t sources, std::mt19937_64& rng) {
  std::vector<uint64_t> values(sources);
  for (size_t i = 0; i < sources; ++i) {
    values[i] = sources <= 6 ? kVar[i] : rng();  // exhaustive up to six sources
  }
  return values;
}

void expect_equivalent(const Subject& g, const Map_result& mapped, const Match_library& lib, uint64_t seed) {
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  ASSERT_EQ(mapped.netlist.sources.size() + mapped.netlist.latches.size(), g.sources.size());
  ASSERT_EQ(mapped.netlist.outputs.size() + mapped.netlist.latches.size(), g.outputs.size());
  std::mt19937_64 rng(seed);
  for (int round = 0; round < (g.sources.size() <= 6 ? 1 : 8); ++round) {
    const auto in = patterns(g.sources.size(), rng);
    ASSERT_EQ(test::simulate(mapped.netlist, lib.cells(), in), test::simulate(g, in)) << "seed " << seed;
  }
}

Subject random_subject(uint64_t seed, unsigned inputs, unsigned gates, unsigned outputs, bool xor_nodes) {
  std::mt19937_64 rng(seed);
  Subject g;
  g.xor_nodes = xor_nodes;
  std::vector<uint32_t> lits;
  for (unsigned i = 0; i < inputs; ++i) {
    lits.push_back(g.add_source());
  }
  const auto pick = [&] {
    // Mostly recent signals, so the graph has depth, with any polarity.
    const auto span = std::min<size_t>(lits.size(), 12);
    const auto at = rng() % 4 == 0 ? rng() % lits.size() : lits.size() - 1 - rng() % span;
    return lits[at] ^ static_cast<uint32_t>(rng() & 1U);
  };
  for (unsigned i = 0; i < gates; ++i) {
    const auto a = pick(), b = pick();
    const auto kind = rng() % 5;
    lits.push_back(kind == 0 ? g.add_xor(a, b) : kind == 1 ? g.add_mux(pick(), a, b) : g.add_and(a, b));
  }
  for (unsigned i = 0; i < outputs; ++i) {
    g.outputs.push_back(i == 0 ? lits.back() : pick());
  }
  return g;
}

uint32_t count_cells(const Map_result& mapped, const Match_library& lib, const std::string& name) {
  uint32_t n = 0;
  for (const auto& cell : mapped.netlist.cells) {
    n += lib.cells().type(cell.type).name == name ? 1 : 0;
  }
  return n;
}

struct Compound {
  std::string name, groups;
  bool products = true;
  bool inverted = false;

  std::string cell(bool timed = false, double delay = 1) const {
    std::vector<std::string> pins;
    std::string expr;
    for (char n : groups) {
      if (!expr.empty()) {
        expr += products ? "|" : "&";
      }
      expr += "(";
      for (int i = 0; i < n - '0'; ++i) {
        if (i) {
          expr += products ? "&" : "|";
        }
        pins.emplace_back(1, static_cast<char>('A' + pins.size()));
        expr += pins.back();
      }
      expr += ")";
    }
    if (inverted) {
      expr = "!(" + expr + ")";
    }
    std::reverse(pins.begin(), pins.end());  // the declaration order differs from the expression
    return timed ? test::timed_cell(name, 1, 1, pins, std::vector<double>(pins.size(), delay), 0, expr) : test::cell(name, 1, pins, expr);
  }

  Subject subject(bool ninth = false, bool side = false) const {
    Subject g;
    uint32_t result = products ? 0 : 1;
    for (char n : groups) {
      uint32_t term = products ? 1 : 0;
      for (int i = 0; i < n - '0'; ++i) {
        const auto input = g.add_source();
        const auto value = input ^ (ninth && g.sources.size() == 9 ? 1U : 0U);
        term = products ? g.add_and(term, value) : g.add_or(term, value);
      }
      if (side && g.outputs.empty()) {
        g.outputs.push_back(term);
      }
      result = products ? g.add_or(result, term) : g.add_and(result, term);
    }
    g.outputs.push_back(result ^ static_cast<unsigned>(inverted));
    return g;
  }
};

void exhaustive(const Subject& g, const Map_result& mapped, const Match_library& lib) {
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  const auto count = g.sources.size();
  ASSERT_LE(count, 12);
  for (unsigned base = 0; base < (1U << count); base += 64) {
    std::vector<uint64_t> inputs(count);
    for (unsigned i = 0; i < count; ++i) {
      inputs[i] = i < kMaxLeaves ? kVar[i] : ((base >> i) & 1U) ? ~uint64_t{0} : 0;
    }
    EXPECT_EQ(test::simulate(mapped.netlist, lib.cells(), inputs), test::simulate(g, inputs)) << base;
  }
}

TEST(Mapper, GroupedCellsUseAllNinePinsAndKeepSideReaders) {
  const std::vector<Compound> cases{
      {"AO21", "21"},
      {"AO22", "22"},
      {"AO221", "221"},
      {"AO222", "222"},
      {"AO322", "322"},
      {"AO332", "332"},
      {"AO2222", "2222"},
      {"AO333", "333"},
      {"AOI333", "333", true, true},
      {"OA333", "333", false},
      {"OAI333", "333", false, true}
  };
  std::string cells = test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B");
  for (const auto& c : cases) {
    cells += c.cell();
  }
  const auto lib = test::library_of("library(wide) {" + cells + "}");
  ASSERT_TRUE(lib.has_grouped());
  for (const auto& c : cases) {
    SCOPED_TRACE(c.name);
    const auto g = c.subject();
    const auto mapped = map(g, lib, {.peephole = true});
    exhaustive(g, mapped, lib);
    ASSERT_EQ(mapped.netlist.cells.size(), 1U);
    EXPECT_EQ(lib.gate(mapped.netlist.cells.front().type).name, c.name);
  }
  const auto side = Compound{"AO2222", "2222"}.subject(false, true);
  const auto shared = map(side, lib, {.peephole = true});
  exhaustive(side, shared, lib);
  EXPECT_EQ(shared.netlist.cells.size(), 2U);
  const auto ninth = Compound{"AOI333", "333", true, true}.subject(true);
  const auto mapped = map(ninth, lib, {.peephole = true});
  exhaustive(ninth, mapped, lib);
  EXPECT_EQ(mapped.netlist.cells.size(), 2U);
}

TEST(Mapper, GroupedCellsTakeAPartOfALongerProductAndASingleInput) {
  const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B")
                                    + test::cell("OR2", 1, {"A", "B"}, "A|B") + Compound{"AO2222", "2222"}.cell() + "}");
  // Ten inputs: the product of four comes from two AND2 in front of the wide cell.
  const auto longer = Compound{"", "4222"}.subject();
  const auto part = map(longer, lib, {});
  exhaustive(longer, part, lib);
  EXPECT_EQ(count_cells(part, lib, "AO2222"), 1U);
  EXPECT_EQ(part.netlist.cells.size(), 3U);
  // Seven inputs: two pins read the input that is a product of its own.
  const auto single = Compound{"", "1222"}.subject();
  const auto repeated = map(single, lib, {});
  exhaustive(single, repeated, lib);
  EXPECT_EQ(count_cells(repeated, lib, "AO2222"), 1U);
  EXPECT_EQ(repeated.netlist.cells.size(), 1U);
}

TEST(Mapper, RepeatedPinCompetesAcrossAllGroupShapes) {
  // Both cells can take a+b+c+d*e*f with a repeated input. The first
  // shape needs an output inverter, the second implements it directly.
  const auto lib
      = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B")
                         + Compound{"AOI1114", "1114", true, true}.cell() + Compound{"AO1123", "1123"}.cell() + "}");
  const auto g = Compound{"", "1113"}.subject();
  const auto mapped = map(g, lib, {});
  exhaustive(g, mapped, lib);
  EXPECT_EQ(count_cells(mapped, lib, "AO1123"), 1U);
  EXPECT_EQ(mapped.netlist.cells.size(), 1U);
}

TEST(Mapper, DelayRoundRequiresTheWholeOuterSum) {
  const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B")
                                    + test::cell("OR2", 1, {"A", "B"}, "A|B") + Compound{"AO133", "133"}.cell() + "}");
  const auto g = Compound{"", "1133"}.subject();
  // A separate OR2 can feed the singleton pin during area recovery.
  // That partial sum must not set the initial delay target.
  Map_options delay;
  delay.flow_rounds = delay.exact_rounds = 0;
  const auto initial = map(g, lib, delay);
  exhaustive(g, initial, lib);
  EXPECT_EQ(count_cells(initial, lib, "AO133"), 0U);
  const auto recovered = map(g, lib, {});
  exhaustive(g, recovered, lib);
  EXPECT_EQ(count_cells(recovered, lib, "AO133"), 1U);
}

TEST(Mapper, XorRepresentativeCanUseAGroupedAlternative) {
  const auto lib
      = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B")
                         + test::cell("XOR2", 1, {"A", "B"}, "A^B") + Compound{"AO2222", "2222"}.cell() + "}");
  auto g = Compound{"", "2222"}.subject();
  const auto plain = g.outputs.front();
  const auto extra = g.add_source();
  const auto representative = g.add_xor(g.add_xor(plain, extra), extra);
  g.outputs = {representative};
  g.choices[representative >> 1U] = {plain ^ (representative & 1U)};
  const auto mapped = map(g, lib, {});
  exhaustive(g, mapped, lib);
  EXPECT_EQ(count_cells(mapped, lib, "AO2222"), 1U);
  EXPECT_EQ(mapped.netlist.cells.size(), 1U);
}

TEST(Mapper, GroupedCellsSeeTheGroupsOfAnEquivalentStructure) {
  const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B")
                                    + test::cell("OR2", 1, {"A", "B"}, "A|B") + Compound{"AO2222", "2222"}.cell() + "}");
  for (const bool inverted : {false, true}) {
    // One sum of four products as is, and the same function as a selection on the first input.
    Subject g;
    std::array<uint32_t, 8> in{};
    for (auto& lit : in) {
      lit = g.add_source();
    }
    const auto rest = g.add_or(g.add_or(g.add_and(in[2], in[3]), g.add_and(in[4], in[5])), g.add_and(in[6], in[7]));
    const auto plain = g.add_or(g.add_and(in[0], in[1]), rest);
    const auto select = g.add_or(g.add_and(in[0], g.add_or(in[1], rest)), g.add_and(in[0] ^ 1U, rest));
    ASSERT_LT(plain >> 1U, select >> 1U);
    g.outputs = {select ^ static_cast<unsigned>(inverted)};
    const auto hidden = map(g, lib, {});
    exhaustive(g, hidden, lib);
    EXPECT_GT(hidden.netlist.cells.size(), 2U);
    g.choices[select >> 1U] = {plain ^ (select & 1U)};
    const auto found = map(g, lib, {});
    exhaustive(g, found, lib);
    EXPECT_EQ(count_cells(found, lib, "AO2222"), 1U);
    EXPECT_EQ(found.netlist.cells.size(), 1U + static_cast<unsigned>(inverted));
  }
}

// a & (bc | de) is abc | ade: a wide cell reads `a` in two groups, in both polarities of the function.
TEST(Mapper, ALiteralAboveASumIsReadByEveryGroupOfAWideCell) {
  for (const bool inverted : {false, true}) {
    SCOPED_TRACE(inverted);
    const Compound wide{"WIDE", "333", true, inverted};
    const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B")
                                      + test::cell("OR2", 1, {"A", "B"}, "A|B") + wide.cell() + "}");
    Subject g;
    std::vector<uint32_t> in;
    for (unsigned i = 0; i < 8; ++i) {
      in.push_back(g.add_source());
    }
    const auto sum = g.add_or(g.add_and(in[1], in[2]), g.add_and(in[3], in[4]));
    const auto other = g.add_and(g.add_and(in[5], in[6]), in[7]);
    g.outputs = {g.add_or(g.add_and(in[0], sum), other) ^ static_cast<unsigned>(inverted)};
    const auto mapped = map(g, lib, {});
    exhaustive(g, mapped, lib);
    EXPECT_EQ(mapped.netlist.cells.size(), 1U);
    EXPECT_EQ(count_cells(mapped, lib, "WIDE"), 1U);
    // Its second load on `a` is not in the reference loads: it does not set the delay target.
    Map_options delay;
    delay.flow_rounds = delay.exact_rounds = 0;
    const auto initial = map(g, lib, delay);
    exhaustive(g, initial, lib);
    EXPECT_EQ(count_cells(initial, lib, "WIDE"), 0U);
  }
}

TEST(Mapper, DistributedCutsBoundReconvergentProducts) {
  const Compound wide{"WIDE", "333", true, false};
  const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B")
                                    + test::cell("OR2", 1, {"A", "B"}, "A|B") + wide.cell() + "}");
  // Only two distinct factors, but an exponential number of paths to them.
  Subject g;
  auto a = g.add_source(), b = g.add_source();
  for (unsigned i = 0; i < 36; ++i) {
    const auto next = g.add_and(a, b);
    a = b;
    b = next;
  }
  g.outputs = {b};
  expect_equivalent(g, map(g, lib, {}), lib, 1);
}

TEST(Mapper, GroupedCellsKeepTheFunctionOfRandomTrees) {
  std::string cells = test::cell("INV", 1, {"A"}, "!A") + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B");
  for (const auto& c : std::vector<Compound>{
           {"AO2222", "2222"},
           {"AOI332", "332", true, true},
           {"OA333", "333", false},
           {"OAI2222", "2222", false, true}
  }) {
    cells += c.cell();
  }
  const auto lib = test::library_of("library(w) {" + cells + "}");
  std::mt19937 rng(7);
  size_t wide = 0;
  for (unsigned trial = 0; trial < 2000; ++trial) {
    Subject g;
    std::vector<uint32_t> open;
    for (unsigned i = 0; i < 10; ++i) {
      open.push_back(g.add_source() ^ (rng() & 1U));
    }
    // Uneven trees: join two literals until one is left. Some of them stay available and get a second reader.
    while (open.size() > 1) {
      const auto a = open[rng() % open.size()];
      std::erase(open, a);
      const auto b = open[rng() % open.size()];
      if (rng() % 8 != 0) {
        std::erase(open, b);
      }
      open.push_back(rng() & 1U ? g.add_and(a, b) : g.add_or(a, b));
    }
    g.outputs = {open.front()};
    const auto mapped = map(g, lib, {});
    SCOPED_TRACE(trial);
    exhaustive(g, mapped, lib);
    wide += std::ranges::count_if(mapped.netlist.cells, [](const auto& cell) { return cell.fanins.size() > kMaxLeaves; });
    if (HasFailure()) {
      break;
    }
  }
  EXPECT_GT(wide, 100U);
}

TEST(Mapper, PriceOnlyLiveNetsAndIncludeTheExtraBranchOfARepeatedProduct) {
  const Compound c{"AO2222", "2222"};
  auto wide = c.cell();
  wide.replace(wide.find("1.000000"), 8, "6.400000");
  const auto lib = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("BUF", 2, {"A"}, "A")
                                    + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B") + wide + "}");
  auto g = c.subject(false, true);
  Map_options options;
  options.target = 10;
  options.post_fanout = 2;
  const auto baseline = map(g, lib, options);
  exhaustive(g, baseline, lib);
  EXPECT_EQ(baseline.stats.gates, 7U);
  options.wire_cost = 20;
  const auto fewer = map(g, lib, options);
  exhaustive(g, fewer, lib);
  EXPECT_EQ(fewer.stats.gates, 2U);
  EXPECT_GT(fewer.stats.area, baseline.stats.area);
  // Another reader of A takes the last free slot. Computing A&B inside the wide cell now needs a buffer.
  g.outputs.push_back(2 * g.sources.front());
  const auto full = map(g, lib, options);
  exhaustive(g, full, lib);
  EXPECT_EQ(full.stats.gates, 7U);
}

TEST(Mapper, VirtualTreeCountsPartialStagesAndReservesRootIsolation) {
  using timing::fast::Virtual_tree;
  const auto tree = Virtual_tree::plan(32, 24, true, 0, 6);
  EXPECT_EQ(tree.buffers(), 6U);
  EXPECT_EQ(Virtual_tree::buffer_budget(32, 24), 7U);
  EXPECT_EQ(Virtual_tree::plan(65, 4, true, 0, 6).buffers(), 33U);  // 22 + 8 + 3
}

TEST(Mapper, VirtualFanoutPricesAUsefulTreeBelowTheLimit) {
  const auto lib = test::timed_library_of(test::sized_library());
  Subject g;
  const auto a = g.add_source(), b = g.add_source();
  g.outputs.assign(25, g.add_and(a, b) ^ 1U);
  const auto measure = [&](unsigned limit, double load, bool virtual_data = true, bool crossing = false) {
    Map_options options;
    options.post_fanout = limit;
    options.virtual_data = virtual_data;
    options.crossing_inputs = crossing;
    options.depth_protect = true;
    options.output_load_ff.assign(g.outputs.size(), load);
    const auto mapped = map(g, lib, options);
    expect_equivalent(g, mapped, lib, 0);
    EXPECT_EQ(mapped.stats.buffers, 0U);
    // The delay cover sets its bounds with the same tree before area recovery.
    EXPECT_DOUBLE_EQ(mapped.stats.fastest.arrival.at(0), mapped.stats.delay);
    EXPECT_FALSE(mapped.stats.recovered.rejected);
    return mapped.stats.delay;
  };
  // A single gate driving 25 unit loads takes 30 + 4*25 ps. With five
  // branches of five the gate takes 50 ps and the buffers take 40 ps.
  EXPECT_DOUBLE_EQ(measure(0, 1), 130);
  EXPECT_DOUBLE_EQ(measure(32, 1, false), 130);
  EXPECT_DOUBLE_EQ(measure(8, 1), 90);
  EXPECT_DOUBLE_EQ(measure(32, 1), 90);
  // The same number of lighter loads is faster directly. A hard limit
  // still requires a tree even when it costs time.
  EXPECT_DOUBLE_EQ(measure(32, .25), 55);
  EXPECT_DOUBLE_EQ(measure(8, .25), 75);

  // Two levels of buffers win over one level or a direct connection.
  // The driver sees six branches and the fullest buffers each see seven loads.
  g.outputs.resize(256, g.outputs.front());
  for (const auto cap : {8U, 32U, 512U}) {
    EXPECT_DOUBLE_EQ(measure(cap, 1), 150);
  }

  // A register or an incoming crossing needs design timing to see the
  // launch arc. The local cover still prices mandatory trees.
  g.outputs.resize(25);
  EXPECT_DOUBLE_EQ(measure(32, 1, true, true), 130);
  EXPECT_DOUBLE_EQ(measure(8, 1, true, true), 90);
  g.latches = 1;
  EXPECT_DOUBLE_EQ(measure(32, 1), 130);
  EXPECT_DOUBLE_EQ(measure(8, 1), 90);
}

TEST(Mapper, VirtualFanoutCanChooseOneStrongBufferAndSkipsConstantDrivers) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("DRIVE", 6, 2, {"A"}, {20}, .25, "A"));
  const auto lib = test::timed_library_of(text);
  Subject g;
  const auto a = g.add_source(), b = g.add_source();
  g.outputs.assign(25, g.add_and(a, b) ^ 1U);
  g.outputs.resize(50, 1U);  // a second broadcast with no Liberty drive arc
  Map_options options;
  options.post_fanout = 32;
  options.virtual_data = true;
  options.output_load_ff.assign(g.outputs.size(), 1);
  const auto mapped = map(g, lib, options);
  expect_equivalent(g, mapped, lib, 0);
  ASSERT_EQ(mapped.stats.arrival.size(), g.outputs.size());
  EXPECT_DOUBLE_EQ(mapped.stats.arrival.front(), 38 + 20 + .25 * 25);
  EXPECT_DOUBLE_EQ(mapped.stats.arrival.back(), 0);
  EXPECT_EQ(mapped.stats.buffers, 0U);

  // If that buffer cannot legally drive a group, the five-way tree
  // with the smaller cell is again the fastest legal distribution.
  for (const auto* limit : {"max_capacitance : 0.5;", "max_fanout : 1;"}) {
    auto limited = text;
    limited.insert(limited.find("function", limited.find("cell(DRIVE)")), limit);
    const auto constrained = test::timed_library_of(limited);
    EXPECT_DOUBLE_EQ(map(g, constrained, options).stats.delay, 90);
  }
}

TEST(Mapper, VirtualTreesCostAreaWithoutAWirePenalty) {
  const Compound c{"AO2222", "2222"};
  auto wide = c.cell();
  wide.replace(wide.find("1.000000"), 8, "4.500000");
  const auto lib
      = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("BUF", 0.25, {"A"}, "A") + test::cell("BUF_STRONG", 1, {"A"}, "A")
                         + test::cell("AND2", 1, {"A", "B"}, "A&B") + test::cell("OR2", 1, {"A", "B"}, "A|B") + wide + "}");
  ASSERT_TRUE(lib.buffer());
  EXPECT_DOUBLE_EQ(lib.gate(*lib.buffer()).area, 0.25);
  EXPECT_DOUBLE_EQ(lib.buffer_area_bound(), 1);
  auto g = c.subject(false, true);
  Map_options options;
  options.target = 10;
  const auto check = [&](unsigned gates) {
    const auto mapped = map(g, lib, options);
    exhaustive(g, mapped, lib);
    EXPECT_EQ(mapped.stats.gates, gates);
    EXPECT_EQ(mapped.stats.buffers, 0U);
  };
  // Repeating the shared product inside the wide gate saves 1.5 area. At the cap it is still free.
  options.post_fanout = 2;
  check(2);
  // The third load on A needs two branches. Charging one branch or budgeting minimum strengths would still pick the wide gate.
  g.outputs.push_back(2 * g.sources.front());
  check(7);
  options.post_fanout = 0;
  check(2);
  // The assembled design may isolate multi-reader inputs below the cap, once per source.
  g.outputs.pop_back();
  options.post_fanout = 24;
  options.virtual_data = true;
  check(7);
}

TEST(Mapper, SharedInverterPaysForDistributionStrengthOnce) {
  const auto lib
      = test::library_of("library(w) {" + test::cell("INV", 1, {"A"}, "!A") + test::cell("INV_STRONG", 3, {"A"}, "!A") + test::cell("BUF", 2, {"A"}, "A")
                         + test::cell("AND2", 2.5, {"A", "B"}, "A&B") + test::cell("NAND2", 1, {"A", "B"}, "!(A&B)") + "}");
  Subject g;
  const auto a = g.add_source(), b = g.add_source();
  g.outputs.push_back(g.add_and(a, b));
  Map_options options;
  options.target = 10;
  options.post_fanout = 24;
  options.virtual_data = true;
  const auto single = map(g, lib, options);
  exhaustive(g, single, lib);
  EXPECT_EQ(count_cells(single, lib, "INV"), 1U);
  g.outputs.push_back(g.outputs.front());
  const auto shared = map(g, lib, options);
  exhaustive(g, shared, lib);
  EXPECT_EQ(count_cells(shared, lib, "AND2"), 1U);
  EXPECT_EQ(shared.stats.inverters, 0U);
}

TEST(Mapper, GroupedCellsRespectTimingAndLibraryEligibility) {
  const Compound c{"AO333", "333"};
  const auto g = c.subject();
  for (const auto trial : {"win", "late", "absent", "disabled", "different"}) {
    SCOPED_TRACE(trial);
    std::string text = test::sized_library();
    std::string extra = c.cell(true, std::string_view(trial) == "late" ? 10000 : 1);
    if (std::string_view(trial) == "disabled") {
      extra.insert(extra.find('{') + 1, " dont_use : true;");
    } else if (std::string_view(trial) == "absent") {
      extra.clear();
    } else if (std::string_view(trial) == "different") {
      extra = Compound{"AO333", "432"}.cell(true);
    }
    text.insert(text.rfind('}'), extra);
    const auto lib = test::timed_library_of(text);
    const auto mapped = map(g, lib, {.target = 500, .peephole = true, .size = true});
    exhaustive(g, mapped, lib);
    EXPECT_EQ(mapped.netlist.cells.size() == 1, std::string_view(trial) == "win");
  }
}

TEST(Mapper, MapsEveryTwoInputFunctionOfALutNetwork) {
  const auto lib = test::library_of(test::rich_library());
  for (uint64_t fn = 0; fn < 16; ++fn) {
    synth::Lnet net;
    const auto a = net.add_input("a"), b = net.add_input("b");
    net.add_output(net.add_lut({a, b}, replicate(fn, 2)), "y");
    const auto g = subject_from_lnet(net, true);
    EXPECT_LE(g.nodes.size(), 4U) << fn;  // at most one gate
    const auto mapped = map(g, lib, {});
    expect_equivalent(g, mapped, lib, fn);
    EXPECT_LE(mapped.stats.gates, 2U) << fn;
  }
}

TEST(Mapper, ExpandsWideLutsExactly) {
  const auto lib = test::library_of(test::rich_library());
  std::mt19937_64 rng(7);
  for (unsigned k = 3; k <= 8; ++k) {
    synth::Lnet net;
    std::vector<synth::Lid> in;
    for (unsigned i = 0; i < k; ++i) {
      in.push_back(net.add_input("i" + std::to_string(i)));
    }
    std::vector<uint64_t> table(k <= 6 ? 1 : size_t{1} << (k - 6));
    for (auto& word : table) {
      word = k < 6 ? replicate(rng(), k) : rng();
    }
    const auto lut
        = k <= 6 ? net.add_lut(std::span<const synth::Lid>(in), table[0]) : net.add_lut(std::span<const synth::Lid>(in), std::span<const uint64_t>(table));
    net.add_output(lut, "y");
    const auto g = subject_from_lnet(net, true);
    // The subject graph is the LUT: check it against the table on every assignment.
    for (uint32_t x = 0; x < (1U << k); ++x) {
      std::vector<uint64_t> values(k);
      for (unsigned i = 0; i < k; ++i) {
        values[i] = (x >> i) & 1U ? ~uint64_t{0} : 0;
      }
      ASSERT_EQ(test::simulate(g, values)[0] & 1U, net.eval(lut, x) ? 1U : 0U) << "k=" << k << " x=" << x;
    }
    expect_equivalent(g, map(g, lib, {}), lib, k);
  }
}

TEST(Mapper, RandomGraphsStayEquivalentInEveryLibrary) {
  const auto rich = test::library_of(test::rich_library());
  const auto nand = test::library_of(test::nand_library());
  for (uint64_t seed = 1; seed <= 60; ++seed) {
    const unsigned inputs = 3 + seed % 9, gates = 10 + (seed * 37) % 240, outputs = 1 + seed % 5;
    const auto g = random_subject(seed, inputs, gates, outputs, true);
    expect_equivalent(g, map(g, rich, {}), rich, seed);
    const auto lowered = random_subject(seed, inputs, gates, outputs, false);
    expect_equivalent(lowered, map(lowered, nand, {}), nand, seed);
    Map_options delay_only;
    delay_only.flow_rounds = delay_only.exact_rounds = 0;
    delay_only.cut_limit = 3;
    expect_equivalent(g, map(g, rich, delay_only), rich, seed);
  }
}

TEST(Mapper, TimesAnInverterAtTheBoundarySlew) {
  std::string why;
  const auto lib = shared_match_library("inou/prp/tests/abc/timing.lib", why);
  ASSERT_TRUE(lib) << why;
  Subject g;
  g.outputs.push_back(g.add_source() ^ 1U);
  Map_options options;
  options.output_load_ff = {1};
  for (const auto& [slew, delay] : {
           std::pair{ 5.0, 10.0},
           std::pair{20.0, 12.0}
  }) {
    options.input_slew_ps = {slew};
    const auto mapped = map(g, *lib, options);
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_DOUBLE_EQ(mapped.stats.delay, delay);
  }
}

TEST(Mapper, PricesAGateAtTheLoadOfFewReaders) {
  // Behind four inverters the slow cell with the strong output is ahead of two weak ones either way: 52 ps against 40
  // or 34. Behind two it is ahead only with the smaller delay of its own: 36 ps against 38 or 32.
  for (const auto& [own, cells] : {
           std::pair{36.0, 2U},
           std::pair{30.0, 1U}
  }) {
    auto text = test::sized_library();
    text.insert(text.rfind('}'),
                test::timed_cell("XOR2", 4, 1, {"A", "B"}, {10, 10}, 4, "A^B") + test::timed_cell("XOR3", 9, 1, {"A", "B", "C"}, {own, own, own}, 1, "A^B^C"));
    const auto lib = test::timed_library_of(text);
    Subject g;
    const auto a = g.add_source(), b = g.add_source(), c = g.add_source();
    g.outputs.push_back(g.add_xor(g.add_xor(a, b), c));
    Map_options options;
    options.output_load_ff = {1};
    const auto mapped = map(g, lib, options);
    expect_equivalent(g, mapped, lib, 0);
    EXPECT_EQ(mapped.stats.gates, cells) << own;
    EXPECT_EQ(count_cells(mapped, lib, "XOR3"), cells == 1 ? 1U : 0U) << own;
  }
}

TEST(Mapper, TheWireOfANetFollowsTheSizeOfItsCells) {
  // The slow cell with the strong output pays from three units of load on. The wire that brings it there is as long as the
  // cells of the region are wide: unrelated logic does not change the cells of an output.
  auto text = test::sized_library();
  text.insert(text.rfind('}'),
              test::timed_cell("XOR2", 4, 1, {"A", "B"}, {10, 10}, 4, "A^B") + test::timed_cell("XOR3", 9, 1, {"A", "B", "C"}, {36, 36, 36}, 1, "A^B^C"));
  const auto lib = test::timed_library_of(text);
  for (const unsigned copies : {1U, 200U}) {
    Subject g;
    for (unsigned i = 0; i < copies; ++i) {
      const auto a = g.add_source(), b = g.add_source(), c = g.add_source();
      g.outputs.push_back(g.add_xor(g.add_xor(a, b), c));
    }
    Map_options options;
    options.output_load_ff.assign(g.outputs.size(), 1);
    for (const float um : {0.F, .1F, 1.5F}) {
      options.color_wire = um;
      const auto mapped = map(g, lib, options);
      expect_equivalent(g, mapped, lib, 0);
      EXPECT_EQ(count_cells(mapped, lib, "XOR3"), um > 1 ? copies : 0U) << um << " with " << copies;
    }
  }
}

TEST(Mapper, ProtectedCoversIncludeTheColorLoadEvenWithoutRecordedWires) {
  const auto lib = test::timed_library_of(test::sized_library());
  Subject g;
  g.outputs.push_back(g.add_source() ^ 1U);
  Map_options options;
  options.depth_protect = true;
  options.color_wire = 3;
  options.output_load_ff = {1};
  options.peephole = true;
  const auto mapped = map(g, lib, options);
  expect_equivalent(g, mapped, lib, 0);
  // One unit-area inverter with 1 fF of pin load and 3 fF of wire.
  EXPECT_DOUBLE_EQ(mapped.stats.delay, 26);
  for (const auto* stage : {&mapped.stats.fastest, &mapped.stats.recovered, &mapped.stats.rewritten}) {
    ASSERT_EQ(stage->arrival.size(), 1U);
    EXPECT_DOUBLE_EQ(stage->arrival.front(), mapped.stats.delay);
  }
  options.size = true;
  options.target = 1;
  options.output_load_ff = {40};
  const auto sized = map(g, lib, options);
  expect_equivalent(g, sized, lib, 0);
  ASSERT_EQ(sized.stats.area, 4);
  // Four times the area doubles the wire load. A recorded load still takes precedence.
  EXPECT_DOUBLE_EQ(sized.stats.delay, 10 + 40 + 6);
  options.wire_default_ff = 2;
  EXPECT_DOUBLE_EQ(map(g, lib, options).stats.delay, 10 + 40 + 2);
}

TEST(Mapper, FinalTimingKeepsTheWireModelOfTheProtectedCover) {
  const auto lib = test::timed_library_of(test::sized_library());
  Subject g;
  const auto root = g.add_source() ^ 1U;
  g.outputs = {root};
  Map_options options;
  options.depth_protect = options.cover_wires = true;
  options.output_load_ff = {5};
  options.wire_delay_ps.resize(root + 1);
  options.wire_delay_ps[root] = 7;
  const auto recorded = map(g, lib, options);
  expect_equivalent(g, recorded, lib, 0);
  EXPECT_DOUBLE_EQ(recorded.stats.recovered.arrival.at(0), 10 + 4 * 5 + 7);
  EXPECT_DOUBLE_EQ(recorded.stats.delay, recorded.stats.recovered.arrival.at(0));

  // The fanout profile covers internal nets only. An external output already includes its wire load.
  options.wire_delay_ps.clear();
  options.wire_by_fanout[1] = {2, 1000};
  const auto external = map(g, lib, options);
  expect_equivalent(g, external, lib, 0);
  EXPECT_EQ(external.stats.wired, 0U);
  EXPECT_DOUBLE_EQ(external.stats.delay, 10 + 4 * 5);

  // A latch input is internal. Its 5 fF load and half the 2 fF wire give 6 ps of wire delay.
  g.latches = 1;
  const auto internal = map(g, lib, options);
  expect_equivalent(g, internal, lib, 0);
  EXPECT_EQ(internal.stats.wired, 1U);
  EXPECT_DOUBLE_EQ(internal.stats.recovered.arrival.at(0), 10 + 4 * (5 + 2) + 6);
  EXPECT_DOUBLE_EQ(internal.stats.delay, internal.stats.recovered.arrival.at(0));
}

TEST(Mapper, TimedLibraryMapsAndReportsPicoseconds) {
  std::string why;
  const auto lib = shared_match_library("inou/prp/tests/abc/timing.lib", why);
  ASSERT_TRUE(lib) << why;
  for (uint64_t seed = 100; seed < 120; ++seed) {
    const auto g = random_subject(seed, 8, 150, 4, lib->maps_xor());
    const auto fast = map(g, *lib, {});
    expect_equivalent(g, fast, *lib, seed);
    EXPECT_GT(fast.stats.delay, 10.0) << seed;  // at least one inverter delay
    EXPECT_GE(fast.stats.worst_output, 0);
    // A loose target may only shrink the netlist.
    Map_options loose;
    loose.target = 1e6;
    const auto small = map(g, *lib, loose);
    expect_equivalent(g, small, *lib, seed);
    EXPECT_LE(small.stats.area, fast.stats.area + 1e-6) << seed;
  }
}

TEST(Mapper, TheFirstAreaRoundIsKeptWhenItMeetsTheTargetWithLessArea) {
  const auto owned = test::timed_library_of(test::sized_library());
  const auto* lib = &owned;
  unsigned kept = 0;
  for (uint64_t seed = 300; seed < 340; ++seed) {
    const auto g = random_subject(seed, 8, 200, 4, lib->maps_xor());
    Map_options last;
    last.early_cover = false;
    last.peephole = true;
    last.size = true;
    last.target = 1e6;  // every cover meets it: the smaller one is the result
    auto both = last;
    both.early_cover = true;
    const auto one = map(g, *lib, last), two = map(g, *lib, both);
    expect_equivalent(g, two, *lib, seed);
    EXPECT_FALSE(one.stats.early_cover);
    if (two.stats.early_cover) {
      ++kept;
      EXPECT_LT(two.stats.area, one.stats.area) << seed;
      EXPECT_LE(two.stats.delay, both.target) << seed;
    } else {
      EXPECT_EQ(two.stats.area, one.stats.area) << seed;
      EXPECT_EQ(two.stats.delay, one.stats.delay) << seed;
    }
    // A target no cover reaches leaves the cover of the last round: nothing is measured twice.
    last.target = both.target = 1;
    const auto missed = map(g, *lib, both);
    EXPECT_FALSE(missed.stats.early_cover) << seed;
    EXPECT_EQ(missed.stats.area, map(g, *lib, last).stats.area) << seed;
  }
  EXPECT_GT(kept, 0U);  // some first rounds do end smaller once the cells are rewritten and sized
}

TEST(Mapper, ProtectSiblingThroughRecoveryAndPeephole) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'),
              test::timed_cell("AND3", 50, 1, {"A", "B", "C"}, {20, 20, 20}, 0, "A&B&C") + test::timed_cell("AND2", 1, 1, {"A", "B"}, {30, 30}, 0, "A&B"));
  const auto lib = test::timed_library_of(text);
  Subject g;
  const auto slow = g.add_source(), a = g.add_source(), b = g.add_source(), c = g.add_source();
  g.outputs = {slow, g.add_and(g.add_and(a, b), c)};
  g.latches = 1;  // the second output is a next-state input
  Map_options o;
  o.required = {500, 500};
  o.arrival = {650, 500, 500, 500};
  o.peephole = true;
  const auto shared = map(g, lib, o);
  expect_equivalent(g, shared, lib, 7);
  EXPECT_GT(time_netlist(shared.netlist, lib, o.arrival, {}).arrival.at(1), 520);
  o.depth_protect = true;
  const auto protected_map = map(g, lib, o);
  expect_equivalent(g, protected_map, lib, 7);
  EXPECT_EQ(protected_map.stats.fastest.arrival, (std::vector<double>{650, 520}));
  ASSERT_EQ(protected_map.stats.fastest.parts.size(), 2U);
  EXPECT_DOUBLE_EQ(protected_map.stats.fastest.parts[1].launch, 500);
  EXPECT_DOUBLE_EQ(protected_map.stats.fastest.parts[1].logic, 20);
  std::vector<Delay_parts> parts;
  std::vector<double> wire_delays(protected_map.netlist.cells.size(), 7.);
  const auto wired = time_netlist(protected_map.netlist, lib, o.arrival, {}, {}, {}, wire_delays, 0, {}, &parts);
  EXPECT_DOUBLE_EQ(parts.at(1).wire, 7.);
  EXPECT_DOUBLE_EQ(parts.at(0).wire, 0.);
  EXPECT_DOUBLE_EQ(wired.arrival[1], parts[1].launch + parts[1].logic + parts[1].wire + parts[1].buffer);
  EXPECT_DOUBLE_EQ(time_netlist(protected_map.netlist, lib, o.arrival, {}).arrival.at(1), 520);
  EXPECT_EQ(protected_map.stats.recovered.depth.at(1), 1U);
  ASSERT_EQ(protected_map.stats.rewritten.arrival.size(), 2U);
  EXPECT_TRUE(protected_map.stats.rewritten.rejected || protected_map.stats.rewritten.arrival[1] <= 520);
  // With time to spare a depth bound is the only reason to keep the large gate.
  o.required = {1000, 1000};
  const auto loose = map(g, lib, o);
  EXPECT_GE(loose.stats.depth, 2U);
  o.depth_max = 1;
  const auto shallow = map(g, lib, o);
  expect_equivalent(g, shallow, lib, 8);
  EXPECT_EQ(shallow.stats.depth, 1U);
  EXPECT_GT(shallow.stats.area, loose.stats.area);
}

TEST(Mapper, TheCoverCanHaveItsOwnRequiredTimes) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'),
              test::timed_cell("AND3", 50, 1, {"A", "B", "C"}, {20, 20, 20}, 0, "A&B&C") + test::timed_cell("AND2", 1, 1, {"A", "B"}, {30, 30}, 0, "A&B"));
  const auto lib = test::timed_library_of(text);
  Subject g;
  const auto a = g.add_source(), b = g.add_source(), c = g.add_source();
  g.outputs = {g.add_and(g.add_and(a, b), c)};
  Map_options o;
  o.required = {40};
  const auto fast = map(g, lib, o);
  EXPECT_EQ(fast.netlist.cells.size(), 1U);
  EXPECT_EQ(fast.stats.planned, (std::vector<double>{20}));
  EXPECT_DOUBLE_EQ(fast.stats.miss, 0);
  // The cells follow the times of the cover. What the netlist misses still counts against the required one.
  o.planned = {60};
  const auto small = map(g, lib, o);
  expect_equivalent(g, small, lib, 7);
  EXPECT_EQ(small.netlist.cells.size(), 2U);
  EXPECT_EQ(small.stats.planned, (std::vector<double>{60}));
  EXPECT_DOUBLE_EQ(small.stats.arrival.at(0), 60);
  EXPECT_DOUBLE_EQ(small.stats.miss, 20);
}

TEST(Mapper, ALateOutputKeepsItsOwnMiss) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'),
              test::timed_cell("AND3", 50, 1, {"A", "B", "C"}, {20, 20, 20}, 0, "A&B&C") + test::timed_cell("AND2", 1, 1, {"A", "B"}, {30, 30}, 0, "A&B"));
  const auto lib = test::timed_library_of(text);
  Subject g;
  // A chain no cover brings under the target, next to a product that is one large fast cell or two small slow ones.
  auto chain = g.add_source();
  for (int i = 0; i < 8; ++i) {
    chain = g.add_and(chain, g.add_source());
  }
  const auto a = g.add_source(), b = g.add_source(), c = g.add_source();
  g.outputs = {chain, g.add_and(g.add_and(a, b), c)};
  Map_options o;
  o.target = 25;
  const auto shared = map(g, lib, o);
  expect_equivalent(g, shared, lib, 3);
  // Every output may be as late as the chain: the small cells are enough for the product.
  EXPECT_GT(time_netlist(shared.netlist, lib, {}, {}).arrival.at(1), 25);
  o.own_miss = true;
  const auto own = map(g, lib, o);
  expect_equivalent(g, own, lib, 3);
  EXPECT_LE(time_netlist(own.netlist, lib, {}, {}).arrival.at(1), 25);
  // One output misses the target. Against its own required time none does.
  EXPECT_GT(own.stats.miss, 0);
  EXPECT_DOUBLE_EQ(own.stats.miss, own.stats.mean_miss);
  const auto reached = time_netlist(own.netlist, lib, {}, {}).arrival;
  o.required.assign(reached.begin(), reached.end());
  EXPECT_NEAR(map(g, lib, o).stats.miss, 0, 1e-6);
  // The chain is as fast as before: its own miss is the worst one.
  EXPECT_LE(time_netlist(own.netlist, lib, {}, {}).arrival.at(0), time_netlist(shared.netlist, lib, {}, {}).arrival.at(0) + 1e-6);
}

// Random logic without constants. The products of three operands have another order of them as their alternative.
Subject subject_with_choices(uint64_t seed, unsigned gates) {
  constexpr unsigned ports = 8;
  std::mt19937_64 rng(seed);
  Subject g;
  std::vector<uint32_t> lits;
  for (unsigned i = 0; i < ports; ++i) {
    lits.push_back(g.add_source());
  }
  const auto pick = [&] {
    const auto back = rng() % std::min<size_t>(lits.size(), 12);
    return lits[lits.size() - 1 - back] ^ static_cast<uint32_t>(rng() & 1U);
  };
  const auto product = [&](uint32_t lit) { return g.nodes[lit >> 1U].kind == Subject::Kind::and2; };
  for (unsigned i = 0; i < gates; ++i) {
    const auto a = pick(), b = pick(), c = pick();
    uint32_t lit = 0;
    if (rng() % 4 == 0) {
      lit = g.add_xor(a, b);
    } else {
      const auto other = g.add_and(g.add_and(a, b), c);
      lit = g.add_and(a, g.add_and(b, c));
      if ((lit >> 1U) > (other >> 1U) && product(other) && product(lit)) {
        g.choices[lit >> 1U] = {other ^ (lit & 1U)};
      }
    }
    if (lit > 1) {
      lits.push_back(lit);
    }
  }
  g.outputs.assign(lits.rbegin(), lits.rbegin() + ports);
  return g;
}

// An output that misses its time keeps what the delay round reached, the others meet theirs. An alternative outside the cover
// is judged by the time it would have now, not by the one of an earlier round, and no late node takes a cheap cell that makes
// it later. Without that, each of these graphs has an output that is up to 2.3 times as late.
TEST(Mapper, NoAreaRoundMakesAnOutputLaterThanAllowed) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'),
              test::timed_cell("AND2", 3, 1, {"A", "B"}, {18, 18}, 2, "A&B") + test::timed_cell("NOR2", 2, 1, {"A", "B"}, {14, 14}, 5, "!(A|B)")
                  + test::timed_cell("OR2", 3, 1, {"A", "B"}, {20, 20}, 2, "A|B")
                  + test::timed_cell("AOI21", 3, 1, {"A", "B", "C"}, {16, 16, 12}, 5, "!((A&B)|C)")
                  + test::timed_cell("AND3", 4, 1, {"A", "B", "C"}, {26, 26, 26}, 2, "A&B&C") + test::timed_cell("XOR2", 5, 1, {"A", "B"}, {30, 30}, 3, "A^B"));
  const auto lib = test::timed_library_of(text);
  // The time of each output at the delays the rounds decide by.
  const auto times = [&](const Map_result& mapped) {
    const auto& net = mapped.netlist;
    std::vector<double> at(net.signals.size(), 0);
    for (const auto& cell : net.cells) {
      for (size_t pin = 0; pin < cell.fanins.size(); ++pin) {
        at[cell.output] = std::max<double>(at[cell.output], at[cell.fanins[pin]] + lib.gate(cell.type).delay[pin]);
      }
    }
    std::vector<double> out;
    for (const auto signal : net.outputs) {
      out.push_back(at[signal]);
    }
    return out;
  };
  constexpr std::array<std::pair<uint64_t, unsigned>, 14> graphs{
      {
       {15, 30},
       {113, 30},
       {118, 30},
       {176, 30},
       {536, 30},
       {698, 30},
       {233, 60},
       {299, 60},
       {309, 60},
       {528, 60},
       {535, 60},
       {815, 60},
       {1011, 60},
       {1063, 60},
       }
  };
  for (const auto& [seed, gates] : graphs) {
    SCOPED_TRACE(seed);
    const auto g = subject_with_choices(seed, gates);
    Map_options delay;
    delay.own_miss = true;
    delay.flow_rounds = delay.exact_rounds = 0;
    const auto first = map(g, lib, delay);
    ASSERT_TRUE(first.ok) << first.reason;
    const auto reached = times(first);
    for (const auto& [odd, even] : {
             std::pair{ .7, 1.02},
             std::pair{1.2,  1.2}
    }) {
      auto o = delay;
      for (size_t i = 0; i < reached.size(); ++i) {
        o.required.push_back(reached[i] * (i % 2 ? odd : even));
      }
      // Wires that follow the size of the cells change the times between the rounds, not what is allowed.
      o.color_wire = 1;
      const auto wired = map(g, lib, o).stats.planned;
      o.flow_rounds = o.exact_rounds = 2;
      const auto after = map(g, lib, o);
      expect_equivalent(g, after, lib, seed);
      o.color_wire = 0;
      const auto mapped = map(g, lib, o);
      expect_equivalent(g, mapped, lib, seed);
      const auto now = times(mapped);
      for (size_t i = 0; i < now.size(); ++i) {
        EXPECT_LE(now[i], std::max(reached[i], o.required[i]) + .01) << "output " << i;
        EXPECT_LE(after.stats.planned[i], 1.02 * std::max<double>(wired[i], o.required[i])) << "output " << i << " with wires";
      }
    }
  }
}

TEST(Mapper, RelievedTimingTellsAWideNetFromALongChain) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("BUFx8", 6, 2, {"A"}, {20}, 0.25, "A"));
  const auto lib = test::timed_library_of(text);
  Subject g;
  auto chain = g.add_source();
  for (int i = 0; i < 6; ++i) {
    chain = g.add_and(chain, g.add_source());
  }
  g.outputs = {chain};
  const auto wide = g.add_and(g.add_source(), g.add_source());
  for (int i = 0; i < 24; ++i) {
    g.outputs.push_back(g.add_and(wide, g.add_source()));
  }
  const auto result = map(g, lib, {});
  expect_equivalent(g, result, lib, 5);
  const auto timed = [&](bool relieved) { return time_netlist(result.netlist, lib, {}, {}, {}, {}, {}, 0, {}, nullptr, relieved).arrival; };
  const auto mapped = timed(false), relieved = timed(true);
  EXPECT_DOUBLE_EQ(relieved.at(0), mapped.at(0));  // no buffer helps a cell with one reader
  EXPECT_GT(mapped.at(1), 100);                    // one weak cell drives them all
  EXPECT_LT(relieved.at(1), mapped.at(1) - 40);
  for (size_t i = 0; i < mapped.size(); ++i) {
    EXPECT_LE(relieved[i], mapped[i]) << i;
  }
  // The mapper reports what a region misses that way.
  Map_options o;
  o.required.assign(g.outputs.size(), relieved.at(1));
  EXPECT_NEAR(map(g, lib, o).stats.miss, std::max(0., mapped.at(0) - relieved.at(1)), 1e-6);
}

TEST(Mapper, BoundedCoversPreserveEveryOutputAndPhase) {
  const auto lib = test::library_of(test::rich_library());
  for (uint64_t seed = 1; seed <= 30; ++seed) {
    auto g = random_subject(seed, 6, 80, 5, true);
    g.outputs.insert(g.outputs.end(), {g.outputs.front() ^ 1U, g.outputs.front(), 0, Subject::kUndriven});
    Map_options o;
    o.target = 3;
    o.depth_max = 4;
    o.peephole = true;
    const auto result = map(g, lib, o);
    expect_equivalent(g, result, lib, seed);
    const auto actual = time_netlist(result.netlist, lib, {}, {});
    ASSERT_EQ(actual.output_depth.size(), g.outputs.size());
    for (size_t i = 0; i < g.outputs.size(); ++i) {
      EXPECT_LE(actual.output_depth[i], std::max(4u, result.stats.fastest.depth[i])) << seed;
      EXPECT_LE(actual.arrival[i], std::max(o.target, result.stats.fastest.arrival[i])) << seed;
    }
  }
}

TEST(Mapper, AreaRecoveryNeverCostsDepthAndRarelyCostsArea) {
  const auto lib = test::library_of(test::rich_library());
  double first = 0, last = 0;
  for (uint64_t seed = 200; seed < 240; ++seed) {
    const auto g = random_subject(seed, 10, 300, 6, true);
    Map_options delay_only;
    delay_only.flow_rounds = delay_only.exact_rounds = 0;
    const auto fast = map(g, lib, delay_only);
    const auto both = map(g, lib, {});
    ASSERT_TRUE(fast.ok && both.ok);
    // Unit delays: the mapper's model is the netlist's depth, so the required times are exact.
    EXPECT_LE(both.stats.depth, fast.stats.depth) << seed;
    EXPECT_EQ(both.stats.delay, both.stats.depth) << seed;
    first += fast.stats.area;
    last += both.stats.area;
  }
  EXPECT_LT(last, 0.9 * first);  // the rounds recover a real share of the delay cover's area
}

TEST(Mapper, TheExactRoundWalksOnlyWhatACandidateChanges) {
  const auto lib = test::library_of(test::rich_library());
  // Every node of the chain has all the logic below it to itself, so pricing a candidate with that logic would be quadratic.
  const auto steps_per_gate = [&](unsigned gates) {
    std::mt19937_64 rng(5);
    Subject g;
    auto chain = g.add_source();
    for (unsigned i = 0; i < gates; ++i) {
      const auto side = g.add_source() ^ static_cast<uint32_t>(rng() & 1U);
      chain = rng() % 4 == 0 ? g.add_mux(side, chain, g.add_source()) : g.add_and(chain ^ static_cast<uint32_t>(rng() & 1U), side);
    }
    g.outputs.push_back(chain);
    const auto mapped = map(g, lib, {});
    EXPECT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_GT(mapped.stats.exact_steps, 0U);
    return static_cast<double>(mapped.stats.exact_steps) / gates;
  };
  EXPECT_LT(steps_per_gate(4000), 1.5 * steps_per_gate(500));
}

TEST(Mapper, FindsComplexCellsAndXors) {
  const auto lib = test::library_of(test::rich_library());
  {
    Subject g;
    const auto a = g.add_source(), b = g.add_source(), c = g.add_source();
    g.outputs.push_back(g.add_or(g.add_and(a, b), c) ^ 1U);  // !((a&b)|c)
    const auto mapped = map(g, lib, {});
    expect_equivalent(g, mapped, lib, 1);
    EXPECT_EQ(mapped.stats.gates, 1U);
    EXPECT_EQ(count_cells(mapped, lib, "AOI21"), 1U);
  }
  {
    Subject g;
    const auto s = g.add_source(), a = g.add_source(), b = g.add_source();
    g.outputs.push_back(g.add_mux(s, b, a));
    const auto mapped = map(g, lib, {});
    expect_equivalent(g, mapped, lib, 2);
    EXPECT_LE(mapped.stats.area, 5.0);  // one MUX2, or cheaper
  }
  {
    Subject g;
    uint32_t parity = g.add_source();
    for (int i = 0; i < 7; ++i) {
      parity = g.add_xor(parity, g.add_source());
    }
    g.outputs.push_back(parity);
    const auto mapped = map(g, lib, {});
    expect_equivalent(g, mapped, lib, 3);
    EXPECT_EQ(count_cells(mapped, lib, "XOR2"), 7U);
    EXPECT_EQ(mapped.stats.gates, 7U);
  }
  {
    Subject g;
    uint32_t all = g.add_source();
    for (int i = 0; i < 3; ++i) {
      all = g.add_and(all, g.add_source());
    }
    g.outputs.push_back(all ^ 1U);
    const auto mapped = map(g, lib, {});
    expect_equivalent(g, mapped, lib, 4);
    EXPECT_EQ(count_cells(mapped, lib, "NAND4"), 1U);
    EXPECT_EQ(mapped.stats.gates, 1U);
  }
}

TEST(Mapper, ASelectReadsOneCellOnBothPhasesAndSharesTheComplement) {
  const auto lib = test::library_of(test::compound_library());
  Subject g;
  g.xor_nodes = lib.maps_xor();
  const auto s = g.add_source();
  std::vector<uint32_t> a, b;
  for (unsigned i = 0; i < 4; ++i) {
    a.push_back(g.add_source());
    b.push_back(g.add_source());
  }
  for (unsigned i = 0; i < 4; ++i) {
    g.outputs.push_back(g.add_mux(s, a[i], b[i]) ^ (i & 1U));  // both output phases
  }
  const auto mapped = map(g, lib, {});
  expect_equivalent(g, mapped, lib, 11);
  // One cell per bit and one inverter for the select: four NAND2-based muxes would take twelve cells and more.
  EXPECT_EQ(count_cells(mapped, lib, "AO22") + count_cells(mapped, lib, "AOI22") + count_cells(mapped, lib, "OAI22"), 4U);
  EXPECT_EQ(count_cells(mapped, lib, "INV"), 1U);
  EXPECT_EQ(mapped.netlist.cells.size(), 5U);
  // A two-level select tree: random arms, every phase.
  for (uint64_t seed = 0; seed < 20; ++seed) {
    const auto tree = random_subject(seed, 7, 24, 3, lib.maps_xor());
    expect_equivalent(tree, map(tree, lib, {}), lib, seed);
    expect_equivalent(tree, map(tree, lib, {.peephole = true}), lib, seed);
  }
}

TEST(Mapper, BothPhasesShareOneCellAndAnInverter) {
  const auto lib = test::library_of(test::nand_library());
  Subject g;
  const auto a = g.add_source(), b = g.add_source();
  const auto y = g.add_and(a, b);
  g.outputs = {y, y ^ 1U};
  const auto mapped = map(g, lib, {});
  expect_equivalent(g, mapped, lib, 1);
  EXPECT_EQ(mapped.stats.gates, 2U);  // NAND2 and one inverter, never two covers of the cone
  EXPECT_EQ(mapped.stats.inverters, 1U);
}

TEST(Mapper, ConstantsSourcesAndUndrivenOutputs) {
  const auto lib = test::library_of(test::rich_library());
  Subject g;
  const auto a = g.add_source(), b = g.add_source();
  g.outputs = {0, 1, a, a ^ 1U, Subject::kUndriven, g.add_and(a, b), 1};
  const auto mapped = map(g, lib, {});
  expect_equivalent(g, mapped, lib, 1);
  const auto& net = mapped.netlist;
  EXPECT_EQ(net.outputs[4], synth::Cell_netlist::kNone);
  EXPECT_EQ(net.outputs[2], net.sources[0]);
  EXPECT_EQ(net.outputs[1], net.outputs[6]);  // one tie per constant
  EXPECT_TRUE(net.cells[net.signals[net.outputs[0]].index].fanins.empty());
  EXPECT_EQ(mapped.stats.gates, 2U);  // the inverter and the AND: a tie is no gate
}

TEST(Mapper, LatchesKeepTheBoundaryLayout) {
  const auto lib = test::library_of(test::rich_library());
  synth::Lnet net;
  const auto a = net.add_input("a");
  const auto k0 = net.add_latch("s0", '0');
  const auto k1 = net.add_latch("s1", '1');
  const auto q0 = net.latch(k0).q, q1 = net.latch(k1).q;
  net.set_latch_input(k0, net.add_lut({a, q1}, synth::Lnet::kXor2));
  net.set_latch_input(k1, net.add_lut({q0}, synth::Lnet::kNot));
  net.add_output(net.add_lut({q0, q1}, synth::Lnet::kAnd2), "y");
  const auto g = subject_from_lnet(net, true);
  EXPECT_EQ(g.latches, 2U);
  const auto mapped = map(g, lib, {});
  expect_equivalent(g, mapped, lib, 1);
  const auto& out = mapped.netlist;
  ASSERT_EQ(out.sources.size(), 1U);
  ASSERT_EQ(out.latches.size(), 2U);
  ASSERT_EQ(out.outputs.size(), 1U);
  EXPECT_EQ(out.signals[out.sources[0]].kind, synth::Cell_netlist::Kind::source);
  for (uint32_t k = 0; k < 2; ++k) {
    EXPECT_EQ(out.signals[out.latches[k].q].kind, synth::Cell_netlist::Kind::latch);
    EXPECT_EQ(out.signals[out.latches[k].q].index, k);
    EXPECT_NE(out.latches[k].d, synth::Cell_netlist::kNone);
  }
}

TEST(Mapper, BufferTreesCapTheFanout) {
  const auto lib = test::library_of(test::rich_library());
  Subject g;
  const auto hub = g.add_and(g.add_source(), g.add_source());
  for (int i = 0; i < 40; ++i) {
    g.outputs.push_back(g.add_and(hub, g.add_source()));
  }
  Map_options options;
  options.max_fanout = 4;
  const auto mapped = map(g, lib, options);
  expect_equivalent(g, mapped, lib, 1);
  EXPECT_GT(mapped.stats.buffers, 0U);
  for (const auto readers : mapped.netlist.cell_readers()) {
    EXPECT_LE(readers, 4U);
  }
  const auto flat = map(g, lib, {});
  EXPECT_EQ(flat.stats.buffers, 0U);
  EXPECT_LT(flat.stats.depth, mapped.stats.depth);
}

TEST(Mapper, RefusalAndBadBoundariesAreReported) {
  const auto lib = test::library_of(test::rich_library());
  const auto g = random_subject(5, 8, 3000, 3, true);
  Map_options options;
  int polls = 0;
  options.admit = [&] { return ++polls < 2; };
  const auto refused = map(g, lib, options);
  EXPECT_FALSE(refused.ok);
  EXPECT_TRUE(refused.refused);
  Map_options bad;
  bad.arrival = {1.0};
  const auto invalid = map(g, lib, bad);
  EXPECT_FALSE(invalid.ok);
  EXPECT_FALSE(invalid.refused);
}

TEST(Mapper, ARefusalAtAnyPollAbandonsTheMapping) {
  // The admission is polled across the rounds and the sizing of a cover: one "no" at any of them ends the run.
  const auto lib = test::timed_library_of(test::sized_library());
  const auto g = random_subject(301, 8, 1500, 4, lib.maps_xor());
  Map_options o;
  o.peephole = o.size = true;
  o.target = 1e6;
  int polls = 0;
  o.admit = [&] {
    ++polls;
    return true;
  };
  ASSERT_TRUE(map(g, lib, o).ok);
  const int total = polls;
  ASSERT_GT(total, 0);
  for (int stop = 1; stop <= total; ++stop) {
    polls = 0;
    o.admit = [&] { return ++polls != stop; };
    const auto result = map(g, lib, o);
    EXPECT_TRUE(result.refused) << stop << " of " << total;
    EXPECT_FALSE(result.ok) << stop;
  }
}

TEST(Mapper, TheCoverNamesTheSubjectLiteralOfEveryCell) {
  const auto lib = test::library_of(test::rich_library());
  for (uint64_t seed = 1; seed <= 6; ++seed) {
    const auto g = random_subject(seed, 6, 40, 3, true);
    Map_options options;
    options.max_fanout = seed % 2 == 0 ? 2 : 0;  // with and without buffer trees
    const auto mapped = map(g, lib, options);
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    ASSERT_EQ(mapped.roots.size(), mapped.netlist.cells.size());
    std::mt19937_64 rng(seed);
    const auto in = patterns(g.sources.size(), rng);
    uint32_t rooted = 0, bare = 0;
    for (uint32_t c = 0; c < mapped.netlist.cells.size(); ++c) {
      if (mapped.roots[c] == Map_result::kNoRoot) {
        ++bare;
        continue;
      }
      ++rooted;
      // The cell's output is the subject literal, on every input.
      auto cells = mapped.netlist;
      cells.outputs = {cells.cells[c].output};
      auto subject = g;
      subject.outputs = {mapped.roots[c]};
      ASSERT_EQ(test::simulate(cells, lib.cells(), in), test::simulate(subject, in)) << "seed " << seed << " cell " << c;
    }
    EXPECT_GT(rooted, 0u);
    EXPECT_GE(bare, mapped.stats.buffers);
  }
}

TEST(Mapper, TheDigestFollowsTheStructure) {
  const auto a = random_subject(3, 6, 40, 3, true), same = random_subject(3, 6, 40, 3, true);
  EXPECT_EQ(digest(a), digest(same));
  EXPECT_NE(digest(a), digest(random_subject(4, 6, 40, 3, true)));
  auto other = a;
  other.outputs.back() ^= 1U;  // one output complemented
  EXPECT_NE(digest(a), digest(other));
}

}  // namespace
}  // namespace livehd::tmap
