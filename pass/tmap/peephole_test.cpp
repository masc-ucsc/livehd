// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "peephole.hpp"

#include <random>
#include <string>

#include "gtest/gtest.h"
#include "mapper.hpp"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {

using Cells = synth::Cell_netlist;

// A netlist by hand: sources, cells by library name, outputs. Roots number the cells 100, 101, ...
struct Net {
  const Match_library& lib;
  Cells net;
  std::vector<uint32_t> roots;

  uint32_t source() {
    const auto s = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Cells::Kind::source, static_cast<uint32_t>(net.sources.size())});
    net.sources.push_back(s);
    return s;
  }
  uint32_t cell(const std::string& name, std::vector<uint32_t> fanins) {
    uint32_t type = 0;
    while (lib.cells().type(type).name != name) {
      ++type;
    }
    Cells::Cell c;
    c.type = type;
    c.fanins = std::move(fanins);
    c.output = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Cells::Kind::cell, static_cast<uint32_t>(net.cells.size())});
    roots.push_back(100 + static_cast<uint32_t>(net.cells.size()));
    net.cells.push_back(std::move(c));
    return net.cells.back().output;
  }
  void output(uint32_t s) { net.outputs.push_back(s); }

  [[nodiscard]] std::vector<uint64_t> eval() const {
    std::vector<uint64_t> in(net.sources.size());
    for (size_t i = 0; i < in.size(); ++i) {
      in[i] = kVar[i];
    }
    return test::simulate(net, lib.cells(), in);
  }
  [[nodiscard]] uint32_t count(const std::string& name) const {
    uint32_t n = 0;
    for (const auto& c : net.cells) {
      n += lib.cells().type(c.type).name == name ? 1 : 0;
    }
    return n;
  }
  Peephole_stats run(const Peephole_options& options = {}) {
    const auto before = eval();
    const auto stats = peephole(net, roots, lib, options);
    EXPECT_EQ(eval(), before);
    EXPECT_EQ(roots.size(), net.cells.size());
    return stats;
  }
};

// Three inverters and NAND2, AND2, MUX2: the complement of a NAND2 (with its inverter) costs more than an AND2.
std::string twin_library() {
  return "library(twin) {\n" + test::cell("INV", 1, {"A"}, "!A") + test::cell("NAND2", 2, {"A", "B"}, "!(A&B)") + test::cell("AND2", 2.5, {"A", "B"}, "A&B")
         + test::cell("MUX2", 5, {"A", "B", "S"}, "(S&B)|(!S&A)") + "}\n";
}

// AND2 and NOR2 are fast, AOI21 is slow, all with the same pin load.
std::string slow_aoi_library() {
  std::string text
      = "library(slow) {\n  delay_model : table_lookup;\n  time_unit : \"1ps\";\n  capacitive_load_unit (1,ff);\n"
        "  lu_table_template(t) {\n    variable_1 : input_net_transition;\n"
        "    variable_2 : total_output_net_capacitance;\n    index_1 (\"1, 100\");\n    index_2 (\"0, 100\");\n  }\n";
  text += test::timed_cell("INV", 1, 1, {"A"}, {10}, 1, "!A") + test::timed_cell("NAND2", 2, 1, {"A", "B"}, {10, 10}, 1, "!(A&B)")
          + test::timed_cell("AND2", 3, 1, {"A", "B"}, {20, 20}, 1, "A&B") + test::timed_cell("NOR2", 2, 1, {"A", "B"}, {20, 20}, 1, "!(A|B)")
          + test::timed_cell("AOI21", 3, 1, {"A1", "A2", "B"}, {200, 200, 200}, 1, "!((A1&A2)|B)");
  return text + "}\n";
}

TEST(Peephole, CollapsesTwoCellsIntoOne) {
  const auto lib = test::library_of(test::rich_library());
  Net n{lib};
  const auto a = n.source(), b = n.source(), c = n.source();
  n.output(n.cell("NOR2", {n.cell("AND2", {a, b}), c}));
  const auto stats = n.run();
  EXPECT_EQ(stats.collapsed, 1U);
  ASSERT_EQ(n.net.cells.size(), 1U);
  EXPECT_EQ(n.count("AOI21"), 1U);
  EXPECT_DOUBLE_EQ(stats.area_before, 5);
  EXPECT_DOUBLE_EQ(stats.area_after, 3);
  EXPECT_EQ(n.roots[0], 101U);  // the root keeps its net and its literal
}

TEST(Peephole, DecomposesAConeIntoTwoCells) {
  const auto lib = test::library_of(test::rich_library());
  Net n{lib};
  const auto a = n.source(), b = n.source(), c = n.source();
  // !((a ^ b) & c) with the exclusive or as four NAND2: no single cell computes it, an XOR2 and a NAND2 do.
  const auto n1 = n.cell("NAND2", {a, b});
  const auto x = n.cell("NAND2", {n.cell("NAND2", {a, n1}), n.cell("NAND2", {b, n1})});
  n.output(n.cell("NAND2", {x, c}));
  const auto stats = n.run();
  EXPECT_EQ(stats.decomposed, 1U);
  EXPECT_EQ(n.net.cells.size(), 2U);
  EXPECT_DOUBLE_EQ(stats.area_after, 6);
  EXPECT_EQ(n.count("XOR2"), 1U);
}

TEST(Peephole, AbsorbsASharedInputInverter) {
  const auto lib = test::library_of(twin_library());
  Net n{lib};
  const auto s = n.source(), x = n.source(), y = n.source(), z = n.source(), w = n.source();
  const auto ns = n.cell("INV", {s});
  n.output(n.cell("MUX2", {x, y, ns}));
  n.output(n.cell("MUX2", {z, w, ns}));
  const auto stats = n.run();
  EXPECT_EQ(stats.inputs, 1U);
  EXPECT_EQ(n.count("INV"), 0U);
  EXPECT_EQ(n.count("MUX2"), 2U);
}

TEST(Peephole, AbsorbsAnOutputInverterIntoItsDriver) {
  const auto lib = test::library_of(twin_library());
  Net n{lib};
  const auto a = n.source(), b = n.source(), p = n.source(), q = n.source();
  const auto g = n.cell("NAND2", {a, b});
  n.output(n.cell("INV", {g}));
  n.output(n.cell("MUX2", {p, q, g}));
  const auto stats = n.run();
  EXPECT_EQ(stats.outputs, 1U);
  EXPECT_EQ(n.count("INV"), 0U);
  EXPECT_EQ(n.count("NAND2"), 0U);
  ASSERT_EQ(n.count("AND2"), 1U);
  EXPECT_DOUBLE_EQ(stats.area_after, 7.5);
  for (size_t i = 0; i < n.net.cells.size(); ++i) {
    // The AND2 takes over the inverter's net and literal; the multiplexer keeps its own.
    EXPECT_EQ(n.roots[i], lib.cells().type(n.net.cells[i].type).name == "AND2" ? 101U : 102U);
  }
}

TEST(Peephole, KeepsTheCriticalPathFast) {
  const auto lib = test::timed_library_of(slow_aoi_library());
  for (const double target : {0.0, 10000.0}) {
    Net n{lib};
    const auto a = n.source(), b = n.source(), c = n.source();
    n.output(n.cell("NOR2", {n.cell("AND2", {a, b}), c}));
    Peephole_options options;
    options.target = target;  // 0: the netlist's own arrival, so the only path has no slack
    const auto stats = n.run(options);
    EXPECT_EQ(stats.collapsed, target > 0 ? 1U : 0U) << target;
    EXPECT_EQ(n.count("AOI21"), target > 0 ? 1U : 0U) << target;
  }
}

TEST(Peephole, LeavesANetlistWithFanoutBuffersAlone) {
  const auto lib = test::library_of(test::rich_library());
  Net n{lib};
  const auto a = n.source(), b = n.source(), c = n.source();
  n.output(n.cell("NOR2", {n.cell("AND2", {a, b}), c}));
  n.net.first_fanout_buffer = 0;
  EXPECT_EQ(n.run().rewrites(), 0U);
  EXPECT_EQ(n.net.cells.size(), 2U);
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

// Through the mapper: every cover stays equivalent, never grows, and keeps one root per cell.
TEST(Peephole, MappedCoversStayEquivalentAndShrink) {
  const auto rich = test::library_of(test::rich_library());
  const auto timed = test::timed_library_of(slow_aoi_library());
  uint32_t rewrites = 0;
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    for (const auto* lib : {&rich, &timed}) {
      const auto g = random_subject(seed, 3 + seed % 9, 20 + (seed * 37) % 200, 1 + seed % 4, lib->maps_xor());
      Map_options off;
      off.flow_rounds = seed % 2 == 0 ? 0 : 2;  // a delay cover leaves more to rewrite
      Map_options on = off;
      on.peephole = true;
      const auto plain = map(g, *lib, off);
      const auto rewritten = map(g, *lib, on);
      ASSERT_TRUE(plain.ok && rewritten.ok) << rewritten.reason;
      EXPECT_LE(rewritten.stats.area, plain.stats.area + 1e-9) << seed;
      EXPECT_EQ(rewritten.roots.size(), rewritten.netlist.cells.size());
      rewrites += rewritten.stats.peephole.rewrites();
      std::mt19937_64 rng(seed);
      for (int round = 0; round < 4; ++round) {
        std::vector<uint64_t> in(g.sources.size());
        for (size_t i = 0; i < in.size(); ++i) {
          in[i] = in.size() <= 6 ? kVar[i] : rng();
        }
        ASSERT_EQ(test::simulate(rewritten.netlist, lib->cells(), in), test::simulate(g, in)) << "seed " << seed;
      }
    }
  }
  EXPECT_GT(rewrites, 0U);
}

}  // namespace
}  // namespace livehd::tmap
