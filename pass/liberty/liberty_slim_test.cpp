// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "liberty_slim.hpp"

#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "liberty_dff.hpp"
#include "liberty_text.hpp"
#include "timing_model.hpp"

namespace livehd::liberty {
namespace {
namespace fs = std::filesystem;

// A library characterized for signoff, in small: every kind of table beside the NLDM ones, written the ways
// libraries write them (a head on two lines, a comment before the brace, no semicolons, braces in strings).
constexpr std::string_view kSignoff = R"lib(
/* characterized { for signoff */
library (signoff) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  voltage_unit : "1V";
  nom_voltage : 0.8;
  // a line comment with a brace {
  lu_table_template (delay_2x2) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 0.1");
    index_2 ("0.001, 0.01");
  }
  lu_table_template (setup_2x2) {
    variable_1 : related_pin_transition;
    variable_2 : constrained_pin_transition;
    index_1 ("0.01, 0.1");
    index_2 ("0.01, 0.1");
  }
  output_current_template (ccs_out) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    variable_3 : time;
  }
  ocv_table_template (ocv_depth) {
    variable_1 : path_depth;
    index_1 ("1, 2");
  }
  cell (INVx1) {
    area : 0.5;
    cell_footprint : "inv"
    dynamic_current () {
      related_inputs : "A";
      switching_group () {
        pg_current (VDD) {
          vector (pg) { reference_time : 0.1; index_3 ("1, 2"); values ("3, 4 } {"); }
        }
      }
    }
    leakage_current () { value : 1.0; gate_leakage (A) { input_low_value : 1; } }
    leakage_power () { when : "A"; value : 0.25; }
    intrinsic_parasitic () { intrinsic_resistance (G) { related_output : "Y"; value : 1; } }
    pin (A) {
      direction : input
      capacitance : 0.002;
      receiver_capacitance () {
        receiver_capacitance1_rise (delay_2x2) { values ("1, 2", "3, 4"); }
      }
      ccsn_first_stage () /* the first stage */ {
        is_needed : true;
        dc_current (dc) { values ("1 \" } 2"); }
      }
    }
    pin (Y) {
      direction : output;
      function : "!A";
      max_capacitance : 0.05;
      timing () {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise (delay_2x2) { values ("0.010, 0.020", \
                                       "0.030, 0.040"); }
        rise_transition (delay_2x2) { values ("0.011, 0.021", "0.031, 0.041"); }
        cell_fall (delay_2x2) { values ("0.012, 0.022", "0.032, 0.042"); }
        fall_transition (delay_2x2) { values ("0.013, 0.023", "0.033, 0.043"); }
        ocv_sigma_cell_rise (delay_2x2) { sigma_type : early; values ("9, 9", "9, 9"); }
        ocv_mean_shift_cell_fall (delay_2x2) { values ("9, 9", "9, 9"); }
        output_current_rise ( )
        {
          vector (ccs_out) { reference_time : 0.1; index_3 ("1, 2"); values ("7, 7"); }
        }
        output_current_fall () { vector (ccs_out) { reference_time : 0.1; index_3 ("1, 2"); values ("8, 8"); } }
        receiver_capacitance2_fall (delay_2x2) { values ("1, 2", "3, 4"); }
      }
      my_output_current_rise () { note : "a group of another name stays"; }
    }
  }
  cell (DFFx1) {
    area : 2.0;
    ff (IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    dynamic_current () { related_inputs : "CLK"; switching_group () { pg_current (VDD) { vector (pg) { values ("1"); } } } }
    pin (CLK) { direction : input; clock : true; capacitance : 0.003; }
    pin (D) {
      direction : input;
      capacitance : 0.002;
      timing () {
        related_pin : "CLK";
        timing_type : setup_rising;
        rise_constraint (setup_2x2) { values ("0.05, 0.06", "0.07, 0.08"); }
        fall_constraint (setup_2x2) { values ("0.05, 0.06", "0.07, 0.08"); }
        ocv_sigma_rise_constraint (setup_2x2) { sigma_type : late; values ("9, 9", "9, 9"); }
      }
    }
    pin (Q) {
      direction : output;
      function : "IQ";
      timing () {
        related_pin : "CLK";
        timing_type : rising_edge;
        cell_rise (delay_2x2) { values ("0.10, 0.20", "0.30, 0.40"); }
        rise_transition (delay_2x2) { values ("0.11, 0.21", "0.31, 0.41"); }
        cell_fall (delay_2x2) { values ("0.12, 0.22", "0.32, 0.42"); }
        fall_transition (delay_2x2) { values ("0.13, 0.23", "0.33, 0.43"); }
        output_current_rise () { vector (ccs_out) { reference_time : 0.1; index_3 ("1, 2"); values ("7, 7"); } }
      }
      ccsn_last_stage () { is_needed : true; }
    }
  }
}
)lib";

std::string slurp(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

fs::path fresh_dir(std::string_view name) {
  const auto dir = fs::path(testing::TempDir()) / name;
  fs::remove_all(dir);
  fs::create_directories(dir);
  return dir;
}

TEST(LibertySlim, OnlyTheOtherModelsGo) {
  const auto slim = slim_text(kSignoff);
  ASSERT_TRUE(slim.has_value());
  for (const std::string_view gone : {"dynamic_current",
                                      "pg_current",
                                      "leakage_current",
                                      "gate_leakage",
                                      "intrinsic_parasitic",
                                      "receiver_capacitance",
                                      "ccsn_first_stage",
                                      "ccsn_last_stage",
                                      "dc_current",
                                      "ocv_sigma_",
                                      "ocv_mean_shift_",
                                      "output_current_rise ( )",
                                      "output_current_fall",
                                      "reference_time",
                                      "for signoff",
                                      "a line comment"}) {
    EXPECT_EQ(slim->find(gone), std::string::npos) << gone;
  }
  for (const std::string_view kept : {"library (signoff) {",
                                      "output_current_template (ccs_out)",
                                      "ocv_table_template (ocv_depth)",
                                      "cell_footprint : \"inv\"",
                                      "leakage_power () { when : \"A\"; value : 0.25; }",
                                      "direction : input\n      capacitance : 0.002;",
                                      "cell_rise (delay_2x2) { values (\"0.010, 0.020\", \\\n",
                                      "\"0.030, 0.040\"); }",
                                      "fall_transition (delay_2x2)",
                                      "rise_constraint (setup_2x2)",
                                      "my_output_current_rise () { note : \"a group of another name stays\"; }",
                                      "ff (IQ, IQN) { clocked_on : \"CLK\"; next_state : \"D\"; }"}) {
    EXPECT_NE(slim->find(kept), std::string::npos) << kept;
  }
  EXPECT_LT(slim->size(), kSignoff.size() * 3 / 4);
  // The slim copy of a slim copy is that copy, and a library with nothing to drop loses only its comments.
  EXPECT_EQ(slim_text(*slim), slim);
  EXPECT_EQ(slim_text("library (l) {\n  cell (a) { area : 1; }\n}\n"), "library (l) {\n  cell (a) { area : 1; }\n}\n");
  EXPECT_EQ(slim_text("library (l) { a : 1 /* c */; b : 2/3; // d\n}"), "library (l) { a : 1  ; b : 2/3; \n}");
}

TEST(LibertySlim, TheBlocksDoNotMatter) {
  const auto whole = slim_text(kSignoff);
  ASSERT_TRUE(whole.has_value());
  for (size_t block = 1; block <= 97; ++block) {
    ASSERT_EQ(slim_text(kSignoff, block), whole) << "block " << block;
  }
}

TEST(LibertySlim, ATruncatedLibraryIsLeftAlone) {
  const auto cut = [](std::string_view marker) { return kSignoff.substr(0, kSignoff.find(marker) + marker.size()); };
  EXPECT_FALSE(slim_text(cut("pg_current (VDD) {")).has_value());         // inside a dropped group
  EXPECT_FALSE(slim_text(cut("cell_footprint : \"in")).has_value());     // inside a string
  EXPECT_FALSE(slim_text(cut("/* characterized")).has_value());           // inside a comment
  EXPECT_TRUE(slim_text(cut("cell (INVx1) {")).has_value());              // an open kept group is its readers' to judge
  std::string why;
  EXPECT_FALSE(write_slim((fresh_dir("slim_missing") / "none.lib").string(), stdout, nullptr, &why));
  EXPECT_EQ(why, "the file cannot be opened");
}

TEST(LibertySlim, AFileIsStreamed) {
  const auto  dir  = fresh_dir("slim_file");
  const auto  lib  = (dir / "signoff.lib").string();
  const auto  slim = (dir / "slim.lib").string();
  std::ofstream(lib) << kSignoff;
  std::FILE* out = std::fopen(slim.c_str(), "wb");
  ASSERT_NE(out, nullptr);
  Slim_stats  stats;
  std::string why;
  ASSERT_TRUE(write_slim(lib, out, &stats, &why)) << why;
  std::fclose(out);
  EXPECT_EQ(slurp(slim), slim_text(kSignoff));
  EXPECT_EQ(stats.bytes_in, kSignoff.size());
  EXPECT_EQ(stats.bytes_out, fs::file_size(slim));
  EXPECT_EQ(stats.groups_dropped, 14U);
}

// ---- every reader answers the same from the slim copy ----

std::string show(const Dff_cell& c) {
  return std::format("{}:{}:{}:{}:{}:{}:{}:{}:{}:{}/{}:{}/{}:{}:{}:{}",
                     c.name, c.d_pin, c.clk_pin, c.q_pin, c.q_inverted, c.area, c.n_out, c.clk_to_q_ps, c.setup_ps,
                     c.reset0_pin, c.reset0_low, c.reset1_pin, c.reset1_low, c.both_value, c.latch, c.en_low);
}
std::string show(const Icg_cell& c) {
  std::string text = icg_descriptor(c) + std::format(":{}", c.area);
  for (const auto& line : c.state_model) {
    text += "|" + line;
  }
  return text;
}
template <class T>
std::string show(const std::optional<T>& value) {
  return value ? std::format("{}", *value) : std::string{"-"};
}
std::string show(const Comb_cell& c) {
  std::string text = std::format("{}:{}:{}:{}:{}:{}:", c.name, c.output, c.function, c.area, c.footprint, c.physical_barrier);
  for (size_t i = 0; i < c.inputs.size(); ++i) {
    text += std::format("{}={},", c.inputs[i], i < c.input_capacitance_ff.size() ? c.input_capacitance_ff[i] : -1.0);
  }
  return text + std::format(":{}:{}:{}:{}:{}", show(c.max_capacitance_ff), show(c.max_transition_ps), show(c.max_fanout),
                            c.intrinsic_ps, c.resistance_ohm);
}
std::string show(const Output_drive& d) {
  return std::format("{}:{}:{}:{}:{}:{}:{}:{}", d.name, d.output, d.sequential, show(d.max_capacitance_ff),
                     show(d.max_transition_ps), show(d.max_fanout), d.intrinsic_ps, d.resistance_ohm);
}
std::string show(const Function_cell& c) {
  std::string text = c.name + ":";
  for (const auto& in : c.inputs) {
    text += in + ",";
  }
  for (const auto& [pin, function] : c.outputs) {
    text += std::format("|{}={}", pin, function);
  }
  return text;
}
std::string show(const Constant_cell& c) {
  std::string text = c.name;
  for (const auto& [pin, value] : c.outputs) {
    text += std::format("|{}={}", pin, value);
  }
  return text;
}
std::string show(const Memory_cell& c) {
  std::string text = std::format("{}:{}:{}:{}", c.name, c.address_bits, c.word_bits, c.area);
  for (const auto& p : c.pins) {
    text += std::format("|{}:{}:{}:{}:{}:{}:{}:{}", p.name, p.direction, p.msb, p.lsb, p.bus, p.clocked, p.clock_input,
                        p.address_data_input);
  }
  return text;
}
std::string show(const std::string& text) { return text; }
template <class Cells>
std::string show_all(const Cells& cells) {
  std::string text;
  for (const auto& cell : cells) {
    text += show(cell) + "\n";
  }
  return text;
}

// Everything the scans of liberty_dff.hpp say about the library in `path`.
std::string inventory(const std::string& path) {
  std::string text;
  const auto  sel = resolve_dff_cells(path);
  text += "dff " + dff_selection_descriptor(sel) + "\n" + show_all(selection_cells(sel)) + show_all(sel.dont_use);
  text += "flops\n" + show_all(scan_dff_cells(path)) + show_all(scan_async_dff_cells(path)) + show_all(scan_latch_cells(path));
  text += "icg\n" + show_all(scan_icg_cells(path));
  std::vector<Memory_skip> skipped;
  text += "memory\n" + show_all(scan_memory_cells(path, &skipped));
  for (const auto& skip : skipped) {
    text += skip.name + ": " + skip.reason + "\n";
  }
  text += "comb\n" + show_all(scan_comb_cells(path));
  text += "drives\n" + show_all(scan_output_drives(path));
  text += "constants\n" + show_all(scan_constant_cells(path));
  text += "sequential\n" + show_all(sequential_cell_names(path));
  text += "flop area " + show(smallest_flop_area(path)) + "\n";
  if (const auto functions = scan_function_cells(path)) {
    text += "functions\n" + show_all(*functions);
  }
  std::string why;
  if (const auto proxy = tech_proxy(path, &why)) {
    text += std::format("proxy {}:{}:{}:{}:{}:{}:{}:{}:{}\n", proxy->not_cell, proxy->not_area, proxy->not_cin_ff,
                        proxy->not_fo4_ps, proxy->flop_cell, proxy->flop_area, proxy->flop_clk_to_q_ps, proxy->flop_setup_ps,
                        show(proxy->voltage));
  } else {
    text += "no proxy: " + why + "\n";
  }
  if (const auto wire = default_wire_load(path)) {
    text += std::format("wire {}:{}:{}:{}\n", wire->cap_ff_um, wire->res_ohm_um, wire->slope_um, wire->length_um.size());
  }
  return text;
}

// The libraries of the tree, the signoff one above, and any named in LHD_SLIM_LIBS (`:`-separated).
std::vector<std::string> libraries(const fs::path& dir) {
  std::vector<std::string> libs = {"inou/prp/tests/abc/timing.lib", "inou/prp/tests/abc/test.lib", "inou/prp/tests/abc/test_qn.lib"};
  libs.push_back((dir / "signoff.lib").string());
  std::ofstream(libs.back()) << kSignoff;
  if (const char* more = std::getenv("LHD_SLIM_LIBS"); more != nullptr) {
    std::string_view rest = more;
    while (!rest.empty()) {
      const auto cut = rest.find(':');
      if (const auto one = rest.substr(0, cut); !one.empty()) {
        libs.emplace_back(one);
      }
      rest = cut == std::string_view::npos ? std::string_view{} : rest.substr(cut + 1);
    }
  }
  return libs;
}

TEST(LibertySlim, EveryReaderAnswersTheSame) {
  const auto dir = fresh_dir("slim_readers");
  size_t     n   = 0;
  for (const auto& lib : libraries(dir)) {
    SCOPED_TRACE(lib);
    const auto slim = (dir / std::format("slim{}.lib", n++)).string();
    std::FILE* out  = std::fopen(slim.c_str(), "wb");
    ASSERT_NE(out, nullptr);
    Slim_stats  stats;
    std::string why;
    const bool  written = write_slim(lib, out, &stats, &why);
    std::fclose(out);
    ASSERT_TRUE(written) << why;
    EXPECT_LE(stats.bytes_out, stats.bytes_in);

    const auto from_file = inventory(lib);
    EXPECT_FALSE(from_file.empty());
    EXPECT_EQ(inventory(slim), from_file);

    // The NLDM reader the timers use: the same cells, arcs and tables, or the same refusal.
    const auto model = [](const std::string& path) -> std::pair<timing::Library, std::string> {
      const auto text = read_liberty_file(path);
      try {
        return {timing::parse(text.value_or("")), {}};
      } catch (const std::exception& error) {
        return {timing::Library{}, error.what()};
      }
    };
    const auto [full, full_error] = model(lib);
    const auto [cut, cut_error]   = model(slim);
    EXPECT_EQ(cut_error, full_error);
    EXPECT_EQ(cut.time_unit_ps, full.time_unit_ps);
    EXPECT_EQ(cut.capacitance_unit_ff, full.capacitance_unit_ff);
    EXPECT_TRUE(cut.cells == full.cells);
  }
}

}  // namespace
}  // namespace livehd::liberty
