// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "abc_scl.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "liberty_abc_view.hpp"
#include "liberty_slim.hpp"

// clang-format off
extern "C" {
#include "base/abc/abc.h"
#include "base/main/main.h"
#include "base/cmd/cmd.h"
#include "map/mio/mio.h"
#include "map/scl/sclLib.h"
}
// clang-format on

namespace livehd::abc {
namespace {
namespace fs = std::filesystem;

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

// The libraries of the tree, and any named in LHD_ABC_VIEW_LIBS (`:`-separated): a PDK library too large to
// keep here is held to the same contract with `--test_env=LHD_ABC_VIEW_LIBS=/abs/a.lib:/abs/b.lib.gz`.
std::vector<std::string> libraries() {
  std::vector<std::string> libs = {"inou/prp/tests/abc/timing.lib", "inou/prp/tests/abc/test.lib", "inou/prp/tests/abc/test_qn.lib"};
  if (const char* more = std::getenv("LHD_ABC_VIEW_LIBS"); more != nullptr) {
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

// What a characterized library carries beside the NLDM tables ABC reads: CCS currents and receiver models, LVF
// sigmas, noise stages, power pins, constraint arcs, driver waveforms, user attributes; and the cells ABC skips
// (a flop, a tri-state, a dont_use cell, two outputs).
constexpr std::string_view kRich = R"lib(
/* a library header comment with a brace { and a paren ( */
library (rich) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  nom_voltage : 0.9;
  default_max_transition : 0.5;
  default_wire_load : "small";
  define (my_attr, cell, string);
  operating_conditions (tt) { process : 1; voltage : 0.9; temperature : 25; }
  wire_load ("small") { capacitance : 0.001; slope : 0.5; fanout_length (1, 2.0); fanout_length (4, 9.0); }
  lu_table_template (tmpl) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 0.1");
    index_2 ("0.001, 0.01");
  }
  power_lut_template (ptmpl) {
    variable_1 : input_transition_time;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 0.1");
    index_2 ("0.001, 0.01");
  }
  output_current_template (ccs_tmpl) {
    variable_1 : input_net_transition; variable_2 : total_output_net_capacitance; variable_3 : time;
  }
  normalized_driver_waveform (ndw) {
    driver_waveform_name : "ramp";
    index_1 ("0.01, 0.1");
    index_2 ("0, 0.5, 1");
    values ("0, 0.005, 0.01", "0, 0.05, 0.1");
  }
  cell (INV) {
    area : 1.0;  // the smallest cell
    my_attr : "x";
    cell_leakage_power : 0.1;
    leakage_power () { when : "A"; value : 0.2; }
    pg_pin (VDD) { voltage_name : VDD; pg_type : primary_power; }
    pin (A) {
      direction : input;
      capacitance : 0.002;
      rise_capacitance : 0.0021;
      fall_capacitance : 0.0019;
      receiver_capacitance () {
        receiver_capacitance1_rise (tmpl) { values ("9, 9", "9, 9"); }
        receiver_capacitance1_fall (tmpl) { values ("9, 9", "9, 9"); }
      }
      ccsn_first_stage () { is_needed : true; dc_current (dc) { index_1 ("0, 1"); index_2 ("0, 1"); values ("7, 7", "7, 7"); } }
    }
    pin (Y) {
      direction : output;
      function : "!A";
      max_capacitance : 0.2;
      internal_power () {
        related_pin : "A";
        rise_power (ptmpl) { values ("0.01, 0.02", "0.03, 0.04"); }
        fall_power (ptmpl) { values ("0.011, 0.021", \
                                     "0.031, 0.041"); }
      }
      timing () {
        related_pin : "A";
        timing_sense : negative_unate;
        cell_rise (tmpl) { values ("0.01, 0.02", "0.03, 0.04"); }
        ocv_sigma_cell_rise (tmpl) { sigma_type : early; values ("5, 5", "5, 5"); }
        rise_transition (tmpl) { values ("0.011, 0.021", "0.031, 0.041"); }
        cell_fall (tmpl) { values ("0.012, 0.022", "0.032, 0.042"); }
        ocv_sigma_cell_fall (tmpl) { sigma_type : late; values ("5, 5", "5, 5"); }
        fall_transition (tmpl) { values ("0.013, 0.023", "0.033, 0.043"); }
        output_current_rise () {
          vector (ccs_tmpl) { reference_time : 0.1; index_1 ("0.01"); index_2 ("0.001"); index_3 ("0.1, 0.2"); values ("8, 8"); }
          vector (ccs_tmpl) { reference_time : 0.2; index_1 ("0.1"); index_2 ("0.01"); index_3 ("0.1, 0.2"); values ("8, 8"); }
        }
        output_current_fall () {
          vector (ccs_tmpl) { reference_time : 0.1; index_1 ("0.01"); index_2 ("0.001"); index_3 ("0.1, 0.2"); values ("8, 8"); }
        }
        ccsn_last_stage () { is_needed : true; }
      }
    }
  }
  cell (BUF) {
    area : 1.5;
    pin (A) { direction : input; capacitance : 0.002; }
    pin (Y) {
      direction : output;
      function : "A";
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise (tmpl) { values ("0.02, 0.03", "0.04, 0.05"); }
        rise_transition (tmpl) { values ("0.021, 0.031", "0.041, 0.051"); }
        cell_fall (tmpl) { values ("0.022, 0.032", "0.042, 0.052"); }
        fall_transition (tmpl) { values ("0.023, 0.033", "0.043, 0.053"); }
      }
    }
  }
  cell (NAND2) {
    area : 2.0;
    pin (A) { direction : input; capacitance : 0.002; }
    pin (B) { direction : input; capacitance : 0.003; }
    pin (Y) {
      direction : output;
      function : "!(A*B)";
      timing () {
        related_pin : "A";
        timing_sense : negative_unate;
        when : "B";
        cell_rise (tmpl) { values ("0.03, 0.04", "0.05, 0.06"); }
        rise_transition (tmpl) { values ("0.031, 0.041", "0.051, 0.061"); }
        cell_fall (tmpl) { values ("0.032, 0.042", "0.052, 0.062"); }
        fall_transition (tmpl) { values ("0.033, 0.043", "0.053, 0.063"); }
        output_current_rise () { vector (ccs_tmpl) { reference_time : 0.1; index_3 ("0.1, 0.2"); values ("8, 8"); } }
      }
      timing () {
        related_pin : "B";
        timing_sense : negative_unate;
        cell_rise (tmpl) { values ("0.04, 0.05", "0.06, 0.07"); }
        rise_transition (tmpl) { values ("0.041, 0.051", "0.061, 0.071"); }
        cell_fall (tmpl) { values ("0.042, 0.052", "0.062, 0.072"); }
        fall_transition (tmpl) { values ("0.043, 0.053", "0.063, 0.073"); }
      }
    }
  }
  cell (XOR2) {
    area : 4.0;
    pin (A) { direction : input; capacitance : 0.004; }
    pin (B) { direction : input; capacitance : 0.004; }
    pin (Y) {
      direction : output;
      function : "A^B";
      timing () {
        related_pin : "A";
        timing_sense : non_unate;
        cell_rise (tmpl) { values ("0.05, 0.06", "0.07, 0.08"); }
        rise_transition (tmpl) { values ("0.051, 0.061", "0.071, 0.081"); }
        cell_fall (tmpl) { values ("0.052, 0.062", "0.072, 0.082"); }
        fall_transition (tmpl) { values ("0.053, 0.063", "0.073, 0.083"); }
      }
      timing () {
        related_pin : "B";
        timing_sense : non_unate;
        cell_rise (tmpl) { values ("0.06, 0.07", "0.08, 0.09"); }
        rise_transition (tmpl) { values ("0.061, 0.071", "0.081, 0.091"); }
        cell_fall (tmpl) { values ("0.062, 0.072", "0.082, 0.092"); }
        fall_transition (tmpl) { values ("0.063, 0.073", "0.083, 0.093"); }
      }
    }
  }
  cell (DFF) {
    area : 6.0;
    ff (IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
    pin (CK) { direction : input; clock : true; capacitance : 0.002; }
    pin (D) {
      direction : input;
      capacitance : 0.002;
      timing () { related_pin : "CK"; timing_type : setup_rising; rise_constraint (tmpl) { values ("1, 1", "1, 1"); } }
    }
    pin (Q) {
      direction : output;
      function : "IQ";
      timing () {
        related_pin : "CK";
        timing_type : rising_edge;
        cell_rise (tmpl) { values ("0.1, 0.2", "0.3, 0.4"); }
        rise_transition (tmpl) { values ("0.1, 0.2", "0.3, 0.4"); }
        cell_fall (tmpl) { values ("0.1, 0.2", "0.3, 0.4"); }
        fall_transition (tmpl) { values ("0.1, 0.2", "0.3, 0.4"); }
      }
    }
  }
  cell (TBUF) {
    area : 3.0;
    pin (A) { direction : input; capacitance : 0.002; }
    pin (EN) { direction : input; capacitance : 0.002; }
    pin (Y) { direction : output; function : "A"; three_state : "!EN"; }
  }
  cell (NOR2_UNUSED) {
    area : 2.0;
    dont_use : true;
    pin (A) { direction : input; capacitance : 0.002; }
    pin (B) { direction : input; capacitance : 0.002; }
    pin (Y) { direction : output; function : "!(A+B)"; }
  }
  cell (HA) {
    area : 5.0;
    pin (A) { direction : input; capacitance : 0.002; }
    pin (B) { direction : input; capacitance : 0.002; }
    pin (S) { direction : output; function : "A^B"; }
    pin (C) { direction : output; function : "A*B"; }
  }
}
)lib";

TEST(AbcScl, TheViewIsTheLibraryAbcReads) {
  for (const auto& lib : libraries()) {
    scl_forget();
    std::string why;
    const auto  whole  = scl_image_of_file(lib, why);
    ASSERT_NE(whole, nullptr) << lib << ": " << why;
    const auto viewed = scl_image(lib, "", why);
    ASSERT_NE(viewed, nullptr) << lib << ": " << why;
    EXPECT_TRUE(*whole == *viewed) << lib << ": ABC reads " << whole->size() << " bytes of library from the file and "
                                   << viewed->size() << " from its view";
    EXPECT_EQ(scl_image_bytes(lib), viewed->size());
    EXPECT_EQ(scl_image(lib, "", why), viewed) << "held for the next session";
  }
}

// The kernel hands the mapper the slim copy of a signoff library (pass/liberty/liberty_slim.hpp): ABC reads the
// same library from it, through its view, as from the file.
TEST(AbcScl, TheSlimCopyIsTheLibraryAbcReads) {
  const auto dir  = fresh_dir("abc_scl_slim");
  auto       libs = libraries();
  libs.push_back((dir / "rich.lib").string());
  std::ofstream(libs.back()) << kRich;
  size_t n = 0;
  for (const auto& lib : libs) {
    scl_forget();
    const auto slim = (dir / ("slim" + std::to_string(n++) + ".lib")).string();
    std::FILE* out  = std::fopen(slim.c_str(), "wb");
    ASSERT_NE(out, nullptr);
    std::string why;
    const bool  written = livehd::liberty::write_slim(lib, out, nullptr, &why);
    std::fclose(out);
    ASSERT_TRUE(written) << lib << ": " << why;
    const auto whole = scl_image_of_file(lib, why);
    ASSERT_NE(whole, nullptr) << lib << ": " << why;
    const auto slimmed = scl_image(slim, "", why);
    ASSERT_NE(slimmed, nullptr) << lib << ": " << why;
    EXPECT_TRUE(*whole == *slimmed) << lib << ": ABC reads " << whole->size() << " bytes of library from the file and "
                                    << slimmed->size() << " from its slim copy";
  }
}

TEST(AbcScl, WhatAbcNeverReadsIsNotInTheView) {
  const auto view = livehd::liberty::abc_view(kRich);
  ASSERT_TRUE(view.has_value());
  for (const auto* dropped : {"output_current",
                              "vector",
                              "receiver_capacitance",
                              "ocv_sigma",
                              "ccsn_",
                              "dc_current",
                              "pg_pin",
                              "normalized_driver_waveform",
                              "rise_constraint",
                              "my_attr",
                              "define",
                              "header comment",
                              "clocked_on"}) {
    EXPECT_EQ(view->find(dropped), std::string::npos) << dropped << "\n" << *view;
  }
  for (const auto* kept : {"library (rich)", "lu_table_template (tmpl)", "cell (NAND2)", "cell_rise (tmpl)", "ff (IQ, IQN)", "when : \"B\";"}) {
    EXPECT_NE(view->find(kept), std::string::npos) << kept << "\n" << *view;
  }
  EXPECT_LT(view->size(), kRich.size() * 3 / 4);

  const auto dir  = fresh_dir("abc_scl_rich");
  const auto rich = (dir / "rich.lib").string();
  std::ofstream(rich) << kRich;
  std::string why;
  const auto  whole  = scl_image_of_file(rich, why);
  ASSERT_NE(whole, nullptr) << why;
  const auto viewed = scl_image(rich, "", why);
  ASSERT_NE(viewed, nullptr) << why;
  EXPECT_TRUE(*whole == *viewed);
  // The view of a view is that view: nothing is left to drop.
  EXPECT_EQ(livehd::liberty::abc_view(*view), view);
  // No library group, or one that never closes: nothing to hand ABC.
  EXPECT_FALSE(livehd::liberty::abc_view("cell (X) { area : 1; }").has_value());
  EXPECT_FALSE(livehd::liberty::abc_view(kRich.substr(0, kRich.size() / 2)).has_value());
}

std::vector<std::string> gate_names() {
  std::vector<std::string> names;
  auto*                    lib  = static_cast<Mio_Library_t*>(Abc_FrameReadLibGen());
  Mio_Gate_t*              gate = nullptr;
  if (lib != nullptr) {
    Mio_LibraryForEachGate(lib, gate) { names.emplace_back(Mio_GateReadName(gate)); }
  }
  return names;
}

TEST(AbcScl, ASessionLoadsWhatReadLibLoads) {
  const auto dir = fresh_dir("abc_scl_load");
  for (const auto& lib : libraries()) {
    scl_forget();
    auto* read     = Abc_FrameCreate();
    auto* previous = Abc_FrameEnter(read);
    ASSERT_EQ(Cmd_CommandExecute(read, ("read_lib -s " + lib).c_str()), 0) << lib;
    const auto read_gates = gate_names();
    auto*      read_scl   = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
    auto       read_file  = (dir / "read.scl").string();
    if (read_scl != nullptr) {
      Abc_SclWriteScl(read_file.data(), read_scl);
    }

    auto* loaded = Abc_FrameCreate();
    Abc_FrameEnter(loaded);
    std::string why;
    const auto  image = scl_image(lib, "", why);
    ASSERT_NE(image, nullptr) << lib << ": " << why;
    ASSERT_TRUE(load_scl(loaded, *image, lib, why)) << lib << ": " << why;
    auto* loaded_scl = static_cast<SC_Lib*>(Abc_FrameReadLibScl());
    ASSERT_EQ(loaded_scl == nullptr, read_scl == nullptr) << lib;
    EXPECT_EQ(gate_names(), read_gates) << lib;
    if (loaded_scl != nullptr) {
      EXPECT_STREQ(loaded_scl->pFileName, read_scl->pFileName);
      auto loaded_file = (dir / "loaded.scl").string();
      Abc_SclWriteScl(loaded_file.data(), loaded_scl);
      EXPECT_TRUE(slurp(loaded_file) == slurp(read_file)) << lib;
      EXPECT_FALSE(read_gates.empty()) << lib;
    }
    Abc_FrameLeave(previous);
    Abc_FrameDestroy(loaded);
    Abc_FrameDestroy(read);
  }
}

std::vector<fs::path> files_of(const fs::path& dir) {
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(dir)) {
    files.push_back(entry.path());
  }
  return files;
}

TEST(AbcScl, TheImageIsKeptBetweenRuns) {
  const std::string timing = "inou/prp/tests/abc/timing.lib", other = "inou/prp/tests/abc/test.lib";
  const auto        dir = fresh_dir("abc_scl_cache"), other_dir = fresh_dir("abc_scl_cache_other");
  std::string       why;
  scl_forget();
  const auto first = scl_image(timing, dir.string(), why);
  ASSERT_NE(first, nullptr) << why;
  const auto kept = files_of(dir);
  ASSERT_EQ(kept.size(), 1U) << "the image, and no view left behind";
  EXPECT_EQ(kept[0].extension(), ".scl");

  // The next run reads the image, not the library: put another library's image under this one's name.
  const auto other_image = scl_image(other, other_dir.string(), why);
  ASSERT_NE(other_image, nullptr) << why;
  ASSERT_FALSE(*other_image == *first);
  const auto other_kept = files_of(other_dir);
  ASSERT_EQ(other_kept.size(), 1U);
  fs::copy_file(other_kept[0], kept[0], fs::copy_options::overwrite_existing);
  scl_forget();
  const auto reread = scl_image(timing, dir.string(), why);
  ASSERT_NE(reread, nullptr) << why;
  EXPECT_TRUE(*reread == *other_image);

  // A damaged image is not trusted: the library is read again and the image replaced.
  const auto good = slurp(kept[0]);
  for (const auto& damaged : {good.substr(0, good.size() / 2), std::string("lhd-scl1"), std::string{}, good + "x",
                              good.substr(0, good.size() - 1) + static_cast<char>(good.back() ^ 1)}) {
    std::ofstream(kept[0], std::ios::binary | std::ios::trunc) << damaged;
    scl_forget();
    const auto again = scl_image(timing, dir.string(), why);
    ASSERT_NE(again, nullptr) << why;
    EXPECT_TRUE(*again == *first);
    EXPECT_EQ(files_of(dir).size(), 1U);
  }
  scl_forget();
}

TEST(AbcScl, AnUnreadableLibrarySaysWhy) {
  std::string why;
  EXPECT_EQ(scl_image("no/such/file.lib", "", why), nullptr);
  EXPECT_FALSE(why.empty());
  const auto dir   = fresh_dir("abc_scl_bad");
  const auto empty = (dir / "empty.lib").string();
  std::ofstream(empty) << "/* nothing */\n";
  why.clear();
  EXPECT_EQ(scl_image(empty, "", why), nullptr);
  EXPECT_NE(why.find("no library group"), std::string::npos) << why;
  EXPECT_EQ(scl_image_bytes(empty), 0U);
}

}  // namespace
}  // namespace livehd::abc
