// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_merge.hpp"

#include <format>
#include <stdexcept>
#include <string>

#include "gtest/gtest.h"
#include "timing_model.hpp"

namespace lib = livehd::liberty;
namespace {

// One standard-cell view: `cells` single-input cells whose delay is `delay` ps, at one operating condition.
std::string view(const std::string& name, double voltage, double temperature, const std::string& cells, double delay,
                 const std::string& axis = "1, 2") {
  std::string text = std::format(R"(/* a license header */
library ({}) {{
  delay_model : table_lookup;
  time_unit : "1ps";
  capacitive_load_unit (1,ff);
  voltage_unit : "1V";
  nom_process : 1;
  nom_voltage : {};
  nom_temperature : {};
  lu_table_template (delay_template) {{
    variable_1 : total_output_net_capacitance;
    index_1 ("{}");
  }}
)",
                                 name,
                                 voltage,
                                 temperature,
                                 axis);
  for (size_t at = 0; at < cells.size(); ++at) {
    text += std::format(R"(  cell ("{}") {{
    area : 1;
    pin (A) {{ direction : input; capacitance : 1; }}
    pin (Y) {{ direction : output; function : "!A";
      timing () {{ related_pin : "A"; timing_sense : negative_unate;
        cell_rise (delay_template) {{ values ("{}, {}"); }}
        cell_fall ( "delay_template" ) {{ values ("{}, {}"); }}
      }}
    }}
  }}
)",
                        std::string(1, cells[at]),
                        delay,
                        delay * 2,
                        delay,
                        delay * 2);
  }
  return text + "}\n";
}

double rise(const lib::timing::Library& library, const std::string& cell, double load) {
  const auto& arc = library.cells.at(cell).pins.at("Y").arcs.at(0);
  return arc.delay[0]->lookup({.output_load_ff = load});
}

TEST(LibertyMerge, OneOperatingConditionIsOneLibraryGroup) {
  const auto plan = lib::merge_liberty({
      { "ao.lib",  view("ao", 0.77, 0, "AB", 10)},
      {"inv.lib", view("inv", 0.77, 0,  "C", 20)}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  EXPECT_TRUE(plan.separate.empty());
  EXPECT_TRUE(plan.notes.empty());
  EXPECT_TRUE(plan.warnings.empty());
  const auto& corner = plan.corners.front();
  EXPECT_EQ(corner.name, "P1_V0.77_T0");
  EXPECT_FALSE(corner.verbatim);
  EXPECT_EQ(corner.files, (std::vector<std::string>{"ao.lib", "inv.lib"}));
  EXPECT_EQ(corner.cells, 3);
  EXPECT_NE(corner.text.find("library (ao_merged)"), std::string::npos);
  EXPECT_EQ(corner.text.find("__lib"), std::string::npos);  // the same template twice is kept once
  const auto library = lib::timing::parse(corner.text);     // ONE well-formed group
  EXPECT_EQ(library.cells.size(), 3);
  EXPECT_DOUBLE_EQ(library.time_unit_ps, 1);
  EXPECT_DOUBLE_EQ(rise(library, "C", 1), 20);
}

TEST(LibertyMerge, ATemplateRedefinedWithOtherAxesKeepsItsOwnAxes) {
  // asap7: SEQ and SIMPLE give delay_template_7x7 other index values than the first library read.
  auto              view_b = view("b", 0.77, 0, "B", 30, "4, 8");
  const std::string pin    = "pin (A)";
  view_b.replace(view_b.find(pin), pin.size(), "pin (delay_template)");
  const auto plan = lib::merge_liberty({
      {"a.lib", view("a", 0.77, 0, "A", 10)},
      {"b.lib", view_b},
      {"c.lib", view("c", 0.77, 0, "C", 50)}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  const auto& text = plan.corners.front().text;
  EXPECT_NE(text.find("lu_table_template (delay_template__lib1)"), std::string::npos);
  EXPECT_NE(text.find("cell_rise (delay_template__lib1)"), std::string::npos);
  EXPECT_NE(text.find("cell_fall (delay_template__lib1)"), std::string::npos);  // the quoted reference too
  EXPECT_EQ(text.find("delay_template__lib2"), std::string::npos);              // c.lib matches the first definition
  const auto library = lib::timing::parse(text);
  EXPECT_TRUE(library.cells.at("B").pins.contains("delay_template"));
  EXPECT_DOUBLE_EQ(rise(library, "A", 2), 20);  // axis 1, 2
  EXPECT_DOUBLE_EQ(rise(library, "B", 8), 60);  // axis 4, 8
  EXPECT_DOUBLE_EQ(rise(library, "C", 2), 100);
}

TEST(LibertyMerge, TheSameCellAtAnotherOperatingConditionIsAnotherCorner) {
  // Two corners, each split into two views, in any order; the macro (no cell of either) joins both.
  const std::string macro = R"(library (ram) { time_unit : "1ps"; capacitive_load_unit (1,ff); nom_process : 1;
      nom_voltage : 0.7; nom_temperature : 25; cell (RAM) { area : 100; pin (CLK) { direction : input; capacitance : 2; } } })";
  const auto        plan  = lib::merge_liberty({
      {"ao_ff.lib", view("ao_ff", 0.77, 0, "AB", 10)},
      {"inv_ss.lib", view("inv_ss", 0.63, 100, "C", 60)},
      {"ram.lib", macro},
      {"ao_ss.lib", view("ao_ss", 0.63, 100, "AB", 30)},
      {"inv_ff.lib", view("inv_ff", 0.77, 0, "C", 20)}
  });
  ASSERT_EQ(plan.corners.size(), 2);
  EXPECT_TRUE(plan.warnings.empty());
  EXPECT_EQ(plan.corners[0].name, "P1_V0.77_T0");
  EXPECT_EQ(plan.corners[0].files, (std::vector<std::string>{"ao_ff.lib", "ram.lib", "inv_ff.lib"}));
  EXPECT_EQ(plan.corners[1].name, "P1_V0.63_T100");
  EXPECT_EQ(plan.corners[1].files, (std::vector<std::string>{"inv_ss.lib", "ram.lib", "ao_ss.lib"}));
  const auto fast = lib::timing::parse(plan.corners[0].text), slow = lib::timing::parse(plan.corners[1].text);
  EXPECT_EQ(fast.cells.size(), 4);
  EXPECT_EQ(slow.cells.size(), 4);
  EXPECT_DOUBLE_EQ(rise(fast, "A", 1), 10);
  EXPECT_DOUBLE_EQ(rise(slow, "A", 1), 30);
  EXPECT_DOUBLE_EQ(rise(fast, "C", 1), 20);
  EXPECT_DOUBLE_EQ(rise(slow, "C", 1), 60);
  const auto shared_first = lib::merge_liberty({
      {"ram.lib", macro},
      {"ff.lib", view("ff", 0.77, 0, "A", 10)},
      {"ss.lib", view("ss", 0.63, 100, "A", 30)}
  });
  ASSERT_EQ(shared_first.corners.size(), 2);
  EXPECT_NE(shared_first.corners[0].text.find("nom_voltage : 0.77"), std::string::npos);
  EXPECT_NE(shared_first.corners[1].text.find("nom_voltage : 0.63"), std::string::npos);
}

TEST(LibertyMerge, ACornerMissingAViewIsReported) {
  const auto plan = lib::merge_liberty({
      { "ao_ff.lib",  view("ao_ff", 0.77,   0, "AB", 10)},
      {"inv_ff.lib", view("inv_ff", 0.77,   0,  "C", 20)},
      { "ao_ss.lib",  view("ao_ss", 0.63, 100, "AB", 30)}
  });
  ASSERT_EQ(plan.corners.size(), 2);
  // inv_ff conflicts with nothing, so it is shared: both corners hold C and nothing is missing.
  EXPECT_EQ(plan.corners[1].files, (std::vector<std::string>{"inv_ff.lib", "ao_ss.lib"}));
  EXPECT_TRUE(plan.warnings.empty());
  const auto partial = lib::merge_liberty({
      {"ff.lib", view("ff", 0.77,   0, "ABC", 10)},
      {"ss.lib", view("ss", 0.63, 100,  "AB", 30)}
  });
  ASSERT_EQ(partial.warnings.size(), 1);
  EXPECT_NE(partial.warnings[0].find("corner P1_V0.63_T100 lacks 1 cell that corner P1_V0.77_T0 defines (C)"), std::string::npos)
      << partial.warnings[0];
}

TEST(LibertyMerge, OneOperatingConditionHasOneModelPerCell) {
  const auto plan = lib::merge_liberty({
      {"new.lib", view("fresh", 0.77, 0, "AB", 10)},
      {"old.lib", view("stale", 0.77, 0, "BC", 99)}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  EXPECT_EQ(plan.corners[0].cells, 3);
  ASSERT_EQ(plan.warnings.size(), 1);
  EXPECT_NE(plan.warnings[0].find("old.lib: 1 cell is defined earlier"), std::string::npos) << plan.warnings[0];
  EXPECT_NE(plan.warnings[0].find("(B)"), std::string::npos) << plan.warnings[0];
  const auto library = lib::timing::parse(plan.corners[0].text);
  EXPECT_DOUBLE_EQ(rise(library, "B", 1), 10);  // the first read
  EXPECT_DOUBLE_EQ(rise(library, "C", 1), 99);
  // The same file twice is not a difference.
  const auto twice = lib::merge_liberty({
      {   "a.lib", view("a", 0.77, 0, "AB", 10)},
      {"copy.lib", view("a", 0.77, 0, "AB", 10)}
  });
  EXPECT_TRUE(twice.warnings.empty());
  EXPECT_EQ(twice.corners.at(0).cells, 2);
}

TEST(LibertyMerge, ALibraryOfOtherUnitsStaysItsOwnFile) {
  const std::string macro = R"(library (ram) { time_unit : "1ns"; capacitive_load_unit (1,pf); nom_process : 1;
      nom_voltage : 0.77; nom_temperature : 25; cell (RAM) { area : 100; pin (CLK) { direction : input; capacitance : 0.002; } } })";
  const auto        plan  = lib::merge_liberty({
      {"ram.lib", macro},
      {"ao.lib", view("ao", 0.77, 0, "AB", 10)},
      {"inv.lib", view("inv", 0.77, 0, "C", 20)}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  EXPECT_EQ(plan.separate, (std::vector<std::string>{"ram.lib"}));
  EXPECT_EQ(plan.corners[0].files, (std::vector<std::string>{"ao.lib", "inv.lib"}));
  EXPECT_EQ(plan.corners[0].text.find("RAM"), std::string::npos);
  EXPECT_TRUE(plan.warnings.empty());
  ASSERT_EQ(plan.notes.size(), 1);
  EXPECT_NE(plan.notes[0].find("ram.lib: kept as its own library"), std::string::npos);
  // With one standard-cell file left, that file is read as it is.
  const auto single = lib::merge_liberty({
      {"ao.lib", view("ao", 0.77, 0, "AB", 10)},
      {"ram.lib", macro}
  });
  ASSERT_EQ(single.corners.size(), 1);
  EXPECT_TRUE(single.corners[0].verbatim);
  EXPECT_TRUE(single.corners[0].text.empty());
  EXPECT_EQ(single.corners[0].cells, 2);
}

TEST(LibertyMerge, SeveralGroupsInOneFileAndMalformedText) {
  const auto plan = lib::merge_liberty({
      {"both.lib", view("a", 0.77, 0, "A", 10) + view("b", 0.77, 0, "B", 20)}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  EXPECT_FALSE(plan.corners[0].verbatim);
  EXPECT_EQ(lib::timing::parse(plan.corners[0].text).cells.size(), 2);
  EXPECT_THROW(lib::merge_liberty({}), std::invalid_argument);
  EXPECT_THROW(lib::merge_liberty({
                   {"empty.lib", "/* nothing */"}
  }),
               std::invalid_argument);
  EXPECT_THROW(lib::merge_liberty({
                   {"open.lib", "library (x) { cell (A) { area : 1;"}
  }),
               std::invalid_argument);
  EXPECT_THROW(lib::merge_liberty({
                   {"verilog.v", "module x; endmodule"}
  }),
               std::invalid_argument);
}

}  // namespace

TEST(LibertyMerge, ExpressionsAreResolvedBeforeComparingCornersAndCellModels) {
  auto corner = [](const std::string& name, const char* rail) {
    return lib::Liberty_source{name,
                               std::format(R"(library({}) {{
      nom_process : 1; nom_temperature : 25; VDD = {}; nom_voltage : 0.63 + VDD;
      cell(INV) {{ area : 2 * VDD; }}
    }})",
                                           name,
                                           rail)};
  };
  const auto plan = lib::merge_liberty({corner("slow", ".07"), corner("fast", ".17")});
  ASSERT_EQ(plan.corners.size(), 2);
  EXPECT_EQ(plan.corners[0].name, "P1_V0.7_T25");
  EXPECT_EQ(plan.corners[1].name, "P1_V0.8_T25");
  for (const auto& result : plan.corners) {
    ASSERT_FALSE(result.verbatim);
    EXPECT_EQ(result.text.find("VDD"), std::string::npos);
  }
  EXPECT_DOUBLE_EQ(lib::timing::parse(plan.corners[0].text).cells.at("INV").area, .14);
  EXPECT_DOUBLE_EQ(lib::timing::parse(plan.corners[1].text).cells.at("INV").area, .34);
}

TEST(LibertyMerge, RejectsUnboundOrMalformedNumericExpressions) {
  for (const auto rhs : {"0.63 + VDD", "1 / (2 - 2)", "1 +", "(1 + 2", "2 ^ 3", "1e309", "1e308 * 10", "0.7 junk", "sin(1)"}) {
    const auto source = std::format("library(x) {{ voltage_map(VDD, 0.1); nom_voltage : {}; }}", rhs);
    try {
      lib::merge_liberty({
          {"input.lib", source}
      });
      ADD_FAILURE() << "accepted " << rhs;
    } catch (const std::invalid_argument& e) {
      EXPECT_NE(std::string_view(e.what()).find("nom_voltage"), std::string::npos) << e.what();
    }
  }
}

TEST(LibertyMerge, ScopedVariablesAndOperatingConditionDependentRails) {
  const auto plan = lib::merge_liberty({
      {"input.lib", R"(library(x) {
    scale = -(1e-1 + .15) * +2;
    define(custom_cap, cell, float);
    input_voltage(in) { vil : -scale * VDD; vih : VCC; vimin : VSS; vimax : VDD + 0.5; }
    output_voltage(out) { vol : VSS; voh : VDD; vomin : VSS - 0.3; vomax : VCC + 0.3; }
    cell(A) {
      scale = (1+2)*4/2;
      area : scale - 2 * 2
      custom_cap : scale / 2;
      pin(scale) { direction : input; }
      pin(Q) { direction : output; function : "scale + VDD"; }
    }
    cell(B) { area : -scale; }
  })"}
  });
  ASSERT_EQ(plan.corners.size(), 1);
  const auto& text = plan.corners.front().text;
  EXPECT_NE(text.find("(-0.5) * VDD"), text.npos);
  EXPECT_NE(text.find("VCC + 0.3"), text.npos);
  EXPECT_NE(text.find("custom_cap : 3;"), text.npos);
  EXPECT_NE(text.find("function : \"scale + VDD\""), text.npos);
  const auto library = lib::timing::parse(text);
  EXPECT_DOUBLE_EQ(library.cells.at("A").area, 2);
  EXPECT_DOUBLE_EQ(library.cells.at("B").area, .5);
  EXPECT_THROW(lib::timing::parse("library(a){X=1;} library(b){nom_voltage:X;}"), std::invalid_argument);
  EXPECT_THROW(lib::timing::parse("library(a){define(count,library,integer); count: 1/2;}"), std::invalid_argument);
  EXPECT_NO_THROW(lib::timing::parse("library(a){define(area,library,string); area: typical;}"));
}
