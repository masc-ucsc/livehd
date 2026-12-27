// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "match_library.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "gtest/gtest.h"
#include "pass/liberty/liberty_text.hpp"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {

// The function a match computes over the cut leaves, as a replicated table.
uint64_t match_function(const Match_library& lib, const Match& match, unsigned leaves) {
  const auto& gate = lib.gate(match.gate);
  uint64_t out = 0;
  for (unsigned x = 0; x < 64; ++x) {
    unsigned pins = 0;
    for (unsigned i = 0; i < leaves + (match.tied() ? 1U : 0U); ++i) {
      const unsigned bit = ((x >> (i < leaves ? i : match.tie)) ^ (static_cast<unsigned>(match.neg) >> i)) & 1U;
      pins |= bit << match.leaf_pin[i];
    }
    out |= ((gate.truth >> pins) & 1U) << x;
  }
  return out;
}

TEST(MatchLibrary, EveryMatchComputesTheFunctionItIsIndexedUnder) {
  const auto lib = test::library_of(test::rich_library());
  size_t seen = 0;
  size_t funcs = 0;
  for (unsigned leaves = 2; leaves <= 4; ++leaves) {
    for (uint64_t low = 0; low < (uint64_t{1} << (1U << leaves)); ++low) {
      const auto truth = replicate(low, leaves);
      const auto matches = lib.matches(truth, leaves);
      funcs += matches.empty() ? 0 : 1;
      for (const auto& match : matches) {
        ASSERT_EQ(lib.gate(match.gate).pins, leaves);
        ASSERT_EQ(match_function(lib, match, leaves), truth) << lib.gate(match.gate).name << " leaves=" << leaves;
        ++seen;
      }
    }
  }
  EXPECT_EQ(seen, lib.match_count());
  EXPECT_GT(funcs, 40U);
}

TEST(MatchLibrary, ClockBufferFamiliesHaveSeparateStrengths) {
  auto text = test::sized_library();
  auto pin = test::timed_cell("pulse", 1, 1, {"A"}, {10}, 2, "A");
  pin.insert(pin.find("direction : input"), "clock : true; ");
  auto footprint = test::timed_cell("edge", 3, 1, {"A"}, {10}, 2, "A");
  footprint.insert(footprint.find("area"), "cell_footprint : clock_buf; ");
  text.insert(text.rfind('}'),
              pin + footprint + test::timed_cell("net_CLKBUF_4", 4, 1, {"A"}, {10}, 2, "A") + test::timed_cell("CLKBUF_inverted", 1, 1, {"A"}, {10}, 2, "!A"));
  const auto lib = test::timed_library_of(text);
  ASSERT_TRUE(lib.buffer());
  EXPECT_EQ(lib.gate(*lib.buffer()).name, "BUFx1");
  EXPECT_EQ(lib.sizes(*lib.buffer()).size(), 1u);
  const auto clock = lib.cells().smallest_buffer(true);
  ASSERT_TRUE(clock);
  EXPECT_EQ(lib.gate(*clock).name, "pulse");
  ASSERT_EQ(lib.sizes(*clock).size(), 3u);
  for (auto id : lib.sizes(*clock)) {
    EXPECT_TRUE(lib.cells().tree_buffer(id, true));
    EXPECT_FALSE(lib.cells().tree_buffer(id, false));
  }
}

TEST(MatchLibrary, LefClockPinsDoNotLeakAcrossLibraryReuse) {
  const auto* tmp = std::getenv("TEST_TMPDIR");
  const auto file = (tmp ? std::filesystem::path(tmp) : std::filesystem::temp_directory_path()) / "drivers.lib";
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("pulse", 4, 1, {"A"}, {10}, 2, "A"));
  std::ofstream(file) << text;
  std::string why;
  const auto original = shared_match_library(file.string(), why);
  ASSERT_TRUE(original) << why;
  const auto marked = shared_match_library(file.string(), why, false, {"pulse"});
  ASSERT_TRUE(marked) << why;
  EXPECT_EQ(original->gate(*original->cells().smallest_buffer(true)).name, "BUFx1");
  EXPECT_EQ(marked->gate(*marked->cells().smallest_buffer(true)).name, "pulse");
  EXPECT_EQ(marked->gate(*marked->buffer()).name, "BUFx1");
  EXPECT_EQ(shared_match_library(file.string(), why), original);
}

TEST(MatchLibrary, TiedPinsCoverOnlyFunctionsWithoutACell) {
  const auto lib = test::library_of(test::compound_library());
  const uint64_t mux = (kVar[0] & kVar[1]) | (~kVar[0] & kVar[2]);
  EXPECT_TRUE(lib.matches(mux, 3).empty());
  EXPECT_TRUE(lib.matches(~mux, 3).empty());
  ASSERT_FALSE(lib.tied(mux, 3).empty());
  ASSERT_FALSE(lib.tied(~mux, 3).empty());
  // Cheapest first: an inverting cell on complemented arms before the AO22 on the arms as they are.
  EXPECT_EQ(lib.gate(lib.tied(mux, 3).front().gate).area, 3);
  EXPECT_TRUE(std::ranges::any_of(lib.tied(mux, 3), [&](const Match& m) { return lib.gate(m.gate).name == "AO22" && m.neg == (1U << 3); }));
  EXPECT_TRUE(std::ranges::any_of(lib.tied(~mux, 3), [&](const Match& m) { return lib.gate(m.gate).name == "AOI22" && m.neg == (1U << 3); }));
  // The select on any leaf, the arms in either order and phase.
  EXPECT_FALSE(lib.tied((kVar[2] & ~kVar[0]) | (~kVar[2] & kVar[1]), 3).empty());
  // a & (b | c) has no cell here either, but nothing reads a leaf in both phases to make it.
  EXPECT_TRUE(lib.tied(kVar[0] & (kVar[1] | kVar[2]), 3).empty());
  size_t seen = 0;
  for (unsigned leaves = 2; leaves <= 4; ++leaves) {
    for (uint64_t low = 0; low < (uint64_t{1} << (1U << leaves)); ++low) {
      const auto truth = replicate(low, leaves);
      const auto tied = lib.tied(truth, leaves);
      EXPECT_TRUE(tied.empty() || lib.matches(truth, leaves).empty()) << low;
      for (const auto& match : tied) {
        ASSERT_TRUE(match.tied());
        ASSERT_EQ(lib.gate(match.gate).pins, leaves + 1);
        ASSERT_LT(match.tie, leaves);
        ASSERT_NE((match.neg >> match.tie) & 1U, (match.neg >> leaves) & 1U);  // the two pins read opposite phases
        ASSERT_EQ(match_function(lib, match, leaves), truth) << lib.gate(match.gate).name << " leaves=" << leaves;
        ++seen;
      }
    }
  }
  EXPECT_EQ(seen, lib.tied_count());
  EXPECT_GT(seen, 0U);
  // A library with a mux cell needs no tie for it.
  const auto rich = test::library_of(test::rich_library());
  EXPECT_FALSE(rich.matches(mux, 3).empty());
  EXPECT_TRUE(rich.tied(mux, 3).empty());
}

TEST(MatchLibrary, ClassesKeepTheSmallestCellAndTheMapperMoves) {
  const auto lib = test::library_of(test::rich_library());
  EXPECT_EQ(lib.gate(lib.inverter()).name, "INV");
  ASSERT_TRUE(lib.buffer());
  EXPECT_EQ(lib.gate(*lib.buffer()).name, "BUF");
  EXPECT_TRUE(lib.maps_xor());
  EXPECT_FALSE(lib.timed());
  const uint64_t nand2 = ~(kVar[0] & kVar[1]);
  const auto found = lib.matches(nand2, 2);
  ASSERT_FALSE(found.empty());
  EXPECT_EQ(lib.gate(found.front().gate).name, "NAND2");  // the cheapest first, never the larger drive
  for (const auto& match : found) {
    EXPECT_NE(lib.gate(match.gate).name, "NAND2_BIG");
  }
  // AND of a complemented input: a NOR with the other one complemented, or the AND/NAND cells with a negation.
  const uint64_t and_n = kVar[0] & ~kVar[1];
  EXPECT_FALSE(lib.matches(and_n, 2).empty());
  // The constants follow the cells as zero-input types.
  EXPECT_EQ(lib.cells().size(), lib.size() + 2);
  EXPECT_TRUE(lib.cells().type(lib.constant(false)).inputs.empty());
  EXPECT_EQ(lib.cells().type(lib.constant(true)).truth, ~uint64_t{0});
  ASSERT_TRUE(lib.cells().inverter());
  EXPECT_EQ(*lib.cells().inverter(), lib.inverter());
}

TEST(MatchLibrary, RefusesALibraryThatCannotMap) {
  std::string why;
  const auto no_inverter = liberty::scan_comb_cells_text("library(x) {\n" + test::cell("NAND2", 2, {"A", "B"}, "!(A&B)") + "}\n");
  EXPECT_FALSE(Match_library::build(no_inverter, nullptr, why));
  EXPECT_NE(why.find("inverter"), std::string::npos);
  const auto no_and = liberty::scan_comb_cells_text("library(x) {\n" + test::cell("INV", 1, {"A"}, "!A") + test::cell("XOR2", 2, {"A", "B"}, "A^B") + "}\n");
  EXPECT_FALSE(Match_library::build(no_and, nullptr, why));
  EXPECT_NE(why.find("AND"), std::string::npos);
  const auto nand = test::library_of(test::nand_library());
  EXPECT_FALSE(nand.maps_xor());
  EXPECT_FALSE(nand.buffer());
}

TEST(MatchLibrary, ReloadsAReplacedLibrary) {
  const auto* tmp = std::getenv("TEST_TMPDIR");
  const auto path = (tmp ? std::filesystem::path(tmp) : std::filesystem::temp_directory_path()) / "tmap-reload.lib";
  std::ofstream(path) << test::nand_library();
  std::string why;
  const auto nand = shared_match_library(path.string(), why);
  ASSERT_TRUE(nand) << why;
  EXPECT_FALSE(nand->maps_xor());
  std::ofstream(path) << test::rich_library();
  const auto rich = shared_match_library(path.string(), why);
  ASSERT_TRUE(rich) << why;
  EXPECT_TRUE(rich->maps_xor());
  std::filesystem::remove(path);
  EXPECT_FALSE(shared_match_library(path.string(), why));
}

TEST(MatchLibrary, UsesCharacterizedDelayToBreakMinimumAreaTies) {
  auto text = test::sized_library();
  // An uncharacterized minimum-area inverter appearing first must not disable timing.
  text.insert(text.find("  cell(INVx1)"), test::cell("INV_no_tables", 1, {"A"}, "!A"));
  text.insert(text.rfind('}'), test::timed_cell("NANDfast", 2, 1, {"A", "B"}, {5, 6}, 2, "!(A&B)"));
  const auto lib = test::timed_library_of(text);
  const auto found = lib.matches(~(kVar[0] & kVar[1]), 2);
  EXPECT_TRUE(lib.timed());
  EXPECT_EQ(lib.gate(lib.inverter()).name, "INVx1");
  ASSERT_FALSE(found.empty());
  EXPECT_EQ(lib.gate(found.front().gate).name, "NANDfast");
}

TEST(MatchLibrary, TablesKnowTheEdgesTheyTime) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("NOR2", 2, 1, {"A", "B"}, {10, 10}, 1, "!(A|B)", 20, "negative_unate")
                                   + test::timed_cell("OR2", 2, 1, {"A", "B"}, {10, 10}, 1, "A|B", 20, "positive_unate")
                                   + test::timed_cell("XOR2", 2, 1, {"A", "B"}, {10, 10}, 1, "A^B", 20, "non_unate"));
  const auto lib = test::timed_library_of(text);
  unsigned seen = 0;
  for (uint32_t id = 0; id < lib.size(); ++id) {
    const auto& gate = lib.gate(id);
    if (gate.name != "NOR2" && gate.name != "OR2" && gate.name != "XOR2") {
      continue;
    }
    ++seen;
    for (unsigned pin = 0; pin < 2; ++pin) {
      const auto& arc = gate.arcs[pin];
      ASSERT_EQ(arc.delay.size(), 2U);
      ASSERT_EQ(arc.delay_kind.size(), 2U);
      ASSERT_EQ(arc.slew_kind.size(), arc.slew.size());
      for (size_t i = 0; i < 2; ++i) {
        const auto& kind = arc.delay_kind[i];
        EXPECT_NEAR(arc.delay[i].lookup({.input_slew_ps = 5, .output_load_ff = 0}), kind.edge ? 30 : 10, 1e-6) << gate.name;
        EXPECT_EQ(kind.same, gate.name != "NOR2");
        EXPECT_EQ(kind.opposite, gate.name != "OR2");
      }
    }
  }
  EXPECT_EQ(seen, 3U);
}

TEST(MatchLibrary, ReadsPinDelaysFromTheTables) {
  std::string why;
  const auto lib = shared_match_library("inou/prp/tests/abc/timing.lib", why);
  ASSERT_TRUE(lib) << why;
  EXPECT_TRUE(lib->timed());
  EXPECT_EQ(lib->gate(lib->inverter()).name, "INVx1");
  EXPECT_FLOAT_EQ(lib->reference_load_ff(), 4.0F);
  EXPECT_GT(lib->reference_slew_ps(), 0.0F);
  EXPECT_FLOAT_EQ(lib->price_load_ff(), 2.0F);  // a gate is priced behind two inputs, the unit of time behind four
  EXPECT_LE(lib->gate(lib->inverter()).delay[0], lib->reference_delay_ps());
  const auto nand = lib->matches(~(kVar[0] & kVar[1]), 2);
  ASSERT_FALSE(nand.empty());
  const auto& gate = lib->gate(nand.front().gate);
  EXPECT_EQ(gate.name, "NAND2x1");
  EXPECT_GT(gate.delay[0], lib->gate(lib->inverter()).delay[0]);               // 20 ps tables against 10 ps
  EXPECT_NEAR(gate.delay[1] - gate.delay[0], 1.0F, 1e-3F);                     // pin B is 1 ps slower at every point
  EXPECT_EQ(shared_match_library("inou/prp/tests/abc/timing.lib", why), lib);  // parsed once
  EXPECT_FALSE(shared_match_library("no/such/file.lib", why));
}

}  // namespace
}  // namespace livehd::tmap
