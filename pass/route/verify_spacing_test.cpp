// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The routed-DEF check of a track wire against off-track metal (a jog of another net) asks for the spacing the LEF
// states. The synthetic technology gets a spacing smaller than the wire width, so the width is not a stand-in for it.
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "gtest/gtest.h"
#include "pass/route/route.hpp"

namespace {
std::string write(const std::string& name, const std::string& body) {
  const char* dir = std::getenv("TEST_TMPDIR");
  const auto path = std::filesystem::path(dir ? dir : ".") / name;
  std::ofstream(path) << body;
  return path.string();
}

// Findings between the end of a wire of `a` and a jog of `b` on the same track, `gap` below it. M3 wires are 140 wide.
int64_t findings(const std::string& m3_rules, int gap) {
  std::ifstream in("inou/lefdef/tests/data/cut_rules_toy.lef");
  std::string lef{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  const std::string plain = "  SPACING 0.14 ;\nEND M3";
  const auto at = lef.find(plain);
  EXPECT_NE(at, std::string::npos);
  lef.replace(at, plain.size(), m3_rules + "END M3");
  const auto jog = std::to_string(3000 - gap - 70);
  std::string def
      = "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN toy ;\nUNITS DISTANCE MICRONS 1000 ;\n"
        "DIEAREA ( 0 0 ) ( 16000 12800 ) ;\nROW ROW_0 toy 0 0 N DO 40 BY 1 STEP 400 0 ;\n";
  for (const std::string layer : {"M1", "M2", "M3", "M4"}) {
    const std::string step = layer == "M4" ? "800" : "400", many = layer == "M4" ? "15" : "30";
    def += "TRACKS X 200 DO " + many + " STEP " + step + " LAYER " + layer + " ;\nTRACKS Y 400 DO " + many + " STEP " + step + " LAYER " + layer + " ;\n";
  }
  def += "PINS 2 ;\n- a + NET a + DIRECTION INPUT + USE SIGNAL + LAYER M3 ( -70 0 ) ( 70 400 ) + PLACED ( 1000 8000 ) N ;\n"
         "- b + NET b + DIRECTION INPUT + USE SIGNAL + LAYER M3 ( -70 0 ) ( 70 400 ) + PLACED ( 1400 0 ) N ;\nEND PINS\n"
         "NETS 2 ;\n- a ( PIN a ) + USE SIGNAL + ROUTED M3 ( 1000 3000 0 ) ( * 8400 0 ) ;\n"
         "- b ( PIN b ) + USE SIGNAL + ROUTED M3 ( 1400 0 0 ) ( * "
         + jog + " 70 )\n  NEW M3 ( 1000 " + jog + " 70 ) ( 1400 * 70 ) ;\nEND NETS\nEND DESIGN\n";
  livehd::routing::Frame request;
  request.lefs = {write("spacing.lef", lef)};
  request.input_def = write("spacing.def", def);
  const auto found = livehd::routing::verify_frame(request, {}).verify_findings;
  return std::ranges::count_if(found, [](const auto& f) { return f.kind == "wide-spacing" && f.layer == "M3" && f.nets == "a b"; });
}

TEST(VerifySpacing, AWireEndKeepsTheLayerSpacingFromAJogNotTheWireWidth) {
  const std::string narrow = "  SPACING 0.10 ;\n";
  EXPECT_EQ(findings(narrow, 110), 0);
  EXPECT_EQ(findings(narrow, 100), 0);
  EXPECT_EQ(findings(narrow, 95), 1);
  EXPECT_EQ(findings(narrow, 0), 1);
}

TEST(VerifySpacing, AnEndOfLineSpacingOrAWiderSpacingStillBinds) {
  const std::string eol = "  SPACING 0.10 ;\n  SPACING 0.13 ENDOFLINE 0.16 WITHIN 0.05 ;\n";
  EXPECT_EQ(findings(eol, 110), 1);
  EXPECT_EQ(findings(eol, 130), 0);
  // Larger than the wire width: the width would have accepted 150.
  EXPECT_EQ(findings("  SPACING 0.20 ;\n", 150), 1);
  EXPECT_EQ(findings("  SPACING 0.20 ;\n", 200), 0);
}
}  // namespace
