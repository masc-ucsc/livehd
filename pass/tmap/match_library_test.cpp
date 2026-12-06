// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "match_library.hpp"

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
  uint64_t    out  = 0;
  for (unsigned x = 0; x < 64; ++x) {
    unsigned pins = 0;
    for (unsigned i = 0; i < leaves; ++i) {
      const unsigned bit  = ((x >> i) ^ (static_cast<unsigned>(match.neg) >> i)) & 1U;
      pins               |= bit << match.leaf_pin[i];
    }
    out |= ((gate.truth >> pins) & 1U) << x;
  }
  return out;
}

TEST(MatchLibrary, EveryMatchComputesTheFunctionItIsIndexedUnder) {
  const auto lib   = test::library_of(test::rich_library());
  size_t     seen  = 0;
  size_t     funcs = 0;
  for (unsigned leaves = 2; leaves <= 4; ++leaves) {
    for (uint64_t low = 0; low < (uint64_t{1} << (1U << leaves)); ++low) {
      const auto truth    = replicate(low, leaves);
      const auto matches  = lib.matches(truth, leaves);
      funcs              += matches.empty() ? 0 : 1;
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

TEST(MatchLibrary, ClassesKeepTheSmallestCellAndTheMapperMoves) {
  const auto lib = test::library_of(test::rich_library());
  EXPECT_EQ(lib.gate(lib.inverter()).name, "INV");
  ASSERT_TRUE(lib.buffer());
  EXPECT_EQ(lib.gate(*lib.buffer()).name, "BUF");
  EXPECT_TRUE(lib.maps_xor());
  EXPECT_FALSE(lib.timed());
  const uint64_t nand2 = ~(kVar[0] & kVar[1]);
  const auto     found = lib.matches(nand2, 2);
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
  const auto  no_inverter = liberty::scan_comb_cells_text("library(x) {\n" + test::cell("NAND2", 2, {"A", "B"}, "!(A&B)") + "}\n");
  EXPECT_FALSE(Match_library::build(no_inverter, nullptr, why));
  EXPECT_NE(why.find("inverter"), std::string::npos);
  const auto no_and = liberty::scan_comb_cells_text("library(x) {\n" + test::cell("INV", 1, {"A"}, "!A")
                                                    + test::cell("XOR2", 2, {"A", "B"}, "A^B") + "}\n");
  EXPECT_FALSE(Match_library::build(no_and, nullptr, why));
  EXPECT_NE(why.find("AND"), std::string::npos);
  const auto nand = test::library_of(test::nand_library());
  EXPECT_FALSE(nand.maps_xor());
  EXPECT_FALSE(nand.buffer());
}

TEST(MatchLibrary, ReloadsAReplacedLibrary) {
  const auto* tmp  = std::getenv("TEST_TMPDIR");
  const auto  path = (tmp ? std::filesystem::path(tmp) : std::filesystem::temp_directory_path()) / "tmap-reload.lib";
  std::ofstream(path) << test::nand_library();
  std::string why;
  const auto  nand = shared_match_library(path.string(), why);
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
  const auto lib   = test::timed_library_of(text);
  const auto found = lib.matches(~(kVar[0] & kVar[1]), 2);
  EXPECT_TRUE(lib.timed());
  EXPECT_EQ(lib.gate(lib.inverter()).name, "INVx1");
  ASSERT_FALSE(found.empty());
  EXPECT_EQ(lib.gate(found.front().gate).name, "NANDfast");
}

TEST(MatchLibrary, ReadsPinDelaysFromTheTables) {
  std::string why;
  const auto  lib = shared_match_library("inou/prp/tests/abc/timing.lib", why);
  ASSERT_TRUE(lib) << why;
  EXPECT_TRUE(lib->timed());
  EXPECT_EQ(lib->gate(lib->inverter()).name, "INVx1");
  EXPECT_FLOAT_EQ(lib->reference_load_ff(), 4.0F);
  EXPECT_GT(lib->reference_slew_ps(), 0.0F);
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
