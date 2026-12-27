// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placement_technology.hpp"

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>

#include "clock_model.hpp"
#include "gtest/gtest.h"
#include "pass/liberty/timing_model.hpp"
#include "place.hpp"
#include "prects_networks.hpp"
#include "repair_internal.hpp"

namespace livehd::placement {
TEST(PlacementTechnology, SharedSnapshotNeedsNoFilesDuringCheckpoints) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  Options options;
  for (const auto* name : {"sky130hd.tlef", "sky130hd.lef", "sky130hd.lib"}) {
    std::filesystem::copy_file(std::filesystem::path("inou/lefdef/tests/data") / name, root / name, std::filesystem::copy_options::overwrite_existing);
  }
  options.lefs = {(root / "sky130hd.tlef").string(), (root / "sky130hd.lef").string()};
  options.liberty = (root / "sky130hd.lib").string();
  const auto& technology = options.technology();
  const auto standard = technology.clock_library();
  const std::string macro = R"(library(macros) { cell(ram) { pin(CLK) { direction : input; clock : true; } } })";
  const auto with_macro = technology.clock_library(macro);
  EXPECT_FALSE(standard->cells.contains("ram"));
  EXPECT_TRUE(with_macro->cells.contains("ram"));
  const auto roles = prects_library(technology.cells);
  const auto special = detail::scan_special_pins(technology.cells, true);
  const auto cells = detail::inventory(options, technology.lef);
  ASSERT_FALSE(cells.empty());
  auto checkpoint = options;
  for (const auto& path : options.lefs) {
    std::filesystem::remove(path);
  }
  std::filesystem::remove(options.liberty);
  EXPECT_EQ(&checkpoint.technology(), &technology);
  EXPECT_EQ(checkpoint.technology().clock_library(), standard);
  EXPECT_EQ(checkpoint.technology().clock_library(macro), with_macro);
  EXPECT_EQ(prects_library(checkpoint.technology().cells).controls, roles.controls);
  EXPECT_EQ(detail::scan_special_pins(checkpoint.technology().cells, true), special);
  EXPECT_EQ(detail::inventory(checkpoint, checkpoint.technology().lef).size(), cells.size());
  Options independent;
  independent.lefs = options.lefs;
  independent.liberty = options.liberty;
  EXPECT_THROW(independent.technology(), std::runtime_error);
}

// A macro that makes a clock times its other outputs against that output pin. The pin is a source of the clock, not a sink of the tree.
TEST(PlacementTechnology, AMacroOutputThatMakesAClockIsNoClockSink) {
  const auto lef = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "macro.lef";
  std::ofstream text(lef);
  text << "VERSION 5.8 ;\nUNITS\n  DATABASE MICRONS 1000 ;\nEND UNITS\n"
       << "LAYER M1\n  TYPE ROUTING ;\n  DIRECTION HORIZONTAL ;\n  PITCH 0.2 ;\n  WIDTH 0.1 ;\nEND M1\n"
       << "MACRO phy\n  CLASS BLOCK ;\n  SIZE 10 BY 10 ;\n";
  double x = 1;
  for (const std::string name : {"ref", "d", "clk", "ready"}) {
    const auto* direction = name == "clk" || name == "ready" ? "OUTPUT" : "INPUT";
    text << std::format("  PIN {0}\n    DIRECTION {1} ;\n    PORT\n      LAYER M1 ;\n      RECT {2} 0 {3} 0.1 ;\n    END\n  END {0}\n", name, direction, x,
                        x + .1);
    x += 1;
  }
  text << "END phy\nEND LIBRARY\n";
  text.close();
  const Technology technology({lef.string()}, "");
  const auto liberty = [](const char* clock_of_ready) {
    return std::format(R"(library(macros) {{ cell(phy) {{
      pin(ref) {{ direction : input; clock : true; }}
      pin(aux) {{ direction : input; }}
      pin(d) {{ direction : input; timing() {{ related_pin : "ref"; timing_type : setup_rising;
        rise_constraint(scalar) {{ values("0.1"); }} fall_constraint(scalar) {{ values("0.1"); }} }} }}
      pin(clk) {{ direction : output; }}
      pin(ready) {{ direction : output; timing() {{ related_pin : "{}"; timing_type : rising_edge;
        cell_rise(scalar) {{ values("0.1"); }} cell_fall(scalar) {{ values("0.1"); }} }} }}
    }} }})",
                       clock_of_ready);
  };
  std::map<std::string, std::string> instances;
  instances["phy"] = "u_phy";
  EXPECT_NO_THROW(technology.check_clock_sinks(instances, liberty("clk")));
  EXPECT_THROW(technology.check_clock_sinks(instances, liberty("aux")), std::invalid_argument) << "a clock input without a LEF pin";
}

TEST(PlacementTechnology, ClockBuffersNeedAPropagationArc) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  const auto lef = root / "pulse.lef", lib = root / "pulse.lib";
  std::ofstream(lef) << R"(VERSION 5.8 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; END M1
MACRO Pulse CLASS CORE ; SIZE 1 BY 1 ;
  PIN A DIRECTION INPUT ; USE CLOCK ; PORT LAYER M1 ; RECT 0 0 0.1 0.1 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.5 0 0.6 0.1 ; END END Y
END Pulse
END LIBRARY
)";
  for (bool timed : {true, false}) {
    std::ofstream(lib) << R"(library(c) { cell(Pulse) { area : 1; pin(A) { direction : input; }
        pin(Y) { direction : output; function : "A"; )"
                       << (timed ? R"(timing() { related_pin : "A"; cell_rise(scalar) { values("0.1"); } cell_fall(scalar) { values("0.1"); } })" : "")
                       << "} } }";
    const Technology technology({lef.string()}, lib.string());
    ASSERT_EQ(technology.cells.combinational.size(), 1u);
    EXPECT_TRUE(technology.cells.combinational.front().clock_buffer);
    const std::map<std::string, std::string> instances{
        {"Pulse", "branch"}
    };
    if (timed) {
      EXPECT_NO_THROW(technology.check_clock_sinks(instances, {}));
    } else {
      EXPECT_THROW(technology.check_clock_sinks(instances, {}), std::invalid_argument);
    }
  }
}

TEST(PlacementTechnology, PreferAllowedClockDriversAndKeepDataBuffersForHold) {
  const auto root = std::filesystem::path(std::getenv("TEST_TMPDIR"));
  Options options;
  options.lefs = {(root / "drivers.lef").string()};
  options.liberty = (root / "drivers.lib").string();
  options.clock_tree = true;
  std::ofstream lef(options.lefs.front()), lib(options.liberty);
  lef << "VERSION 5.8 ;\n";
  lib << "library(c) {\n";
  for (const std::string name : {"Wire", "Pulse"}) {
    lef << "MACRO " << name << " CLASS CORE ; SIZE 1 BY 1 ;\n"
        << " PIN A DIRECTION INPUT ; USE " << (name == "Pulse" ? "CLOCK" : "SIGNAL") << " ; END A\n"
        << " PIN Y DIRECTION OUTPUT ; USE SIGNAL ; END Y\nEND " << name << "\n";
    lib << "cell(" << name << ") { area : " << (name == "Pulse" ? 4 : 1) << R"(;
      pin(A) { direction : input; capacitance : 1; }
      pin(Y) { direction : output; function : "A";
        timing() { related_pin : "A"; timing_sense : positive_unate;
          cell_rise(scalar) { values("0.1"); } cell_fall(scalar) { values("0.1"); }
          rise_transition(scalar) { values("0.1"); } fall_transition(scalar) { values("0.1"); }
        }
      }
    })";
  }
  lef << "END LIBRARY\n";
  lib << "}";
  lef.close();
  lib.close();
  const auto timing = options.technology().clock_library();
  const auto model = clock_planning_model(options, *timing, {}, {});
  ASSERT_EQ(model.drivers.size(), 1u);
  EXPECT_EQ(model.drivers.front().master, "Pulse");
  ASSERT_EQ(model.data_drivers.size(), 1u);
  EXPECT_EQ(model.data_drivers.front().master, "Wire");
  options.clock_tree_cells.insert("Wire");
  const auto limited = clock_planning_model(options, *timing, {}, {});
  ASSERT_EQ(limited.drivers.size(), 1u);
  EXPECT_EQ(limited.drivers.front().master, "Wire");
}

TEST(PlacementTechnology, InputChangesDoNotMutateOtherSnapshots) {
  Options options;
  options.lefs = {"inou/lefdef/tests/data/sky130hd.tlef", "inou/lefdef/tests/data/sky130hd.lef"};
  options.liberty = "inou/lefdef/tests/data/sky130hd.lib";
  const auto& first = options.technology();
  auto alternate = options;
  alternate.liberty.clear();
  const auto& second = alternate.technology();
  EXPECT_NE(&first, &second);
  EXPECT_FALSE(first.cells.combinational.empty());
  EXPECT_TRUE(second.cells.combinational.empty());
  EXPECT_NE(first.content_hash, second.content_hash);
  EXPECT_EQ(&options.technology(), &first);
}
}  // namespace livehd::placement
