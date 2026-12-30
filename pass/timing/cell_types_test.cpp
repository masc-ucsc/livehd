// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_types.hpp"

#include <cmath>
#include <format>
#include <limits>
#include <random>
#include <set>
#include <string>

#include "gtest/gtest.h"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace lt = livehd::liberty::timing;
using livehd::timing::fast::test::comb;
using livehd::timing::fast::test::library_text;

TEST(CellTypes, ClockQualificationChecksOnlyInstantiatedModels) {
  const auto slow = lt::parse(library_text(2.0));
  auto quick = lt::parse(library_text(1.0));
  quick.cells.at("XOR2").pins.at("Y").function = "B ^ A";
  quick.cells.at("FF").state_groups.at(0).attributes.at("next_state") = {"(D)"};
  quick.cells.at("NEGFF").state_groups.at(0).attributes.at("clocked_on") = {"CLK"};
  quick.cells.at("INV").pins.at("Y").function = "A";
  quick.cells.erase("INV2");
  const lt::Library* libs[] = {&slow, &quick};
  const std::string names[] = {"slow", "fast"};
  const auto types = fast::Cell_types::build(libs, names);
  uint32_t cells[] = {types.find("FF"), types.find("XOR2")};
  EXPECT_TRUE(types.model_conflict(cells).empty());
  cells[1] = types.find("NEGFF");
  EXPECT_TRUE(types.model_conflict(cells).contains("ff.clocked_on"));
  cells[1] = types.find("INV");
  EXPECT_TRUE(types.model_conflict(cells).contains("INV (Y function) in fast relative to slow"));
  cells[1] = types.find("INV2");
  EXPECT_TRUE(types.model_conflict(cells).contains("missing cell"));
}

TEST(CellTypes, LookupMatchesLibraryTables) {
  const auto slow = lt::parse(library_text(2.0)), fastc = lt::parse(library_text(1.0));
  const lt::Library* libs[] = {&fastc, &slow};
  const std::string names[] = {"fast", "slow"};
  const auto types = fast::Cell_types::build(libs, names);
  EXPECT_EQ(types.corners(), 2u);
  EXPECT_EQ(types.ignored_arcs(), 0u);
  // Two port types, then the library's cells in name order.
  ASSERT_EQ(types.types(), 2u + fastc.cells.size());
  EXPECT_EQ(types.type(fast::Cell_types::input_port_type).pin_count, 1);
  EXPECT_EQ(types.type(fast::Cell_types::output_port_type).pin_count, 1);

  std::mt19937 random(7);
  std::uniform_real_distribution<double> value(0, 160);  // beyond the 0..100 axes: extrapolation too
  size_t compared = 0;
  for (size_t k = 0; k < 2; ++k) {
    const auto& library = k == 0 ? fastc : slow;
    for (const auto& [name, cell] : library.cells) {
      const auto type = types.find(name);
      ASSERT_NE(type, fast::no_index) << name;
      for (const auto& [pin_name, pin] : cell.pins) {
        const auto local = types.find_pin(type, pin_name);
        ASSERT_NE(local, fast::no_index) << name << "/" << pin_name;
        EXPECT_NEAR(types.pin_cap(type, local, k, 0), pin.capacitance_ff[0].value_or(0), 1e-5) << name << "/" << pin_name;
        EXPECT_NEAR(types.pin_cap(type, local, k, 1), pin.capacitance_ff[1].value_or(0), 1e-5) << name << "/" << pin_name;
        const auto arcs = types.arcs_into(type, local);
        EXPECT_EQ(arcs.size(), pin.arcs.size()) << name << "/" << pin_name;
        for (size_t a = 0; a < arcs.size() && a < pin.arcs.size(); ++a) {
          for (unsigned group = 0; group < 3; ++group) {
            for (unsigned t = 0; t < 2; ++t) {
              const auto& reference = group == 0 ? pin.arcs[a].delay[t] : group == 1 ? pin.arcs[a].slew[t] : pin.arcs[a].constraint[t];
              const auto id = types.table(arcs[a], k, group, t);
              ASSERT_EQ(id == fast::no_index, !reference.has_value()) << name << "/" << pin_name;
              if (!reference) {
                continue;
              }
              for (int i = 0; i < 40; ++i) {
                const double s = value(random), l = value(random), r = value(random), c = value(random);
                const lt::Query query{.input_slew_ps = s, .output_load_ff = l, .related_slew_ps = r, .constrained_slew_ps = c};
                const fast::Query mine{static_cast<float>(s), static_cast<float>(l), static_cast<float>(r), static_cast<float>(c)};
                const double expected = reference->lookup(query);
                EXPECT_NEAR(types.lookup(id, mine), expected, 1e-3 + 1e-5 * std::abs(expected)) << name << "/" << pin_name;
                ++compared;
              }
            }
          }
        }
      }
    }
  }
  EXPECT_GT(compared, 1000u);
  // The axes are shared: far fewer axes than tables.
  EXPECT_LT(types.axis_count(), 10u);
  EXPECT_GT(types.table_count(), types.axis_count());
  EXPECT_GT(types.bytes(), 0u);
}

// Whatever the axes of the table are, between their points and beyond them, and in whatever order the loads come.
TEST(CellTypes, ACurveAtOneSlewIsTheTableAtThatSlew) {
  const auto library = lt::parse(R"lib(library(curves) { time_unit : "1ps"; capacitive_load_unit(1, ff);
    lu_table_template(slew_load) { variable_1 : input_net_transition; variable_2 : total_output_net_capacitance;
      index_1("0, 10, 40"); index_2("1, 5, 20, 90"); }
    lu_table_template(load_slew) { variable_1 : total_output_net_capacitance; variable_2 : input_net_transition;
      index_1("1, 5, 20, 90"); index_2("0, 10, 40"); }
    lu_table_template(load) { variable_1 : total_output_net_capacitance; index_1("1, 5, 20, 90"); }
    lu_table_template(slew) { variable_1 : input_net_transition; index_1("5, 10, 40"); }
    cell(TWO) { pin(A) { direction : input; capacitance : 1; } pin(Y) { direction : output; function : "A";
      timing() { related_pin : A; timing_sense : positive_unate;
        cell_rise(slew_load) { values("1, 4, 9, 11", "2, 8, 5, 30", "7, 9, 8, 60"); }
        rise_transition(slew_load) { values("3, 1, 4, 15", "9, 2, 6, 5", "3, 5, 8, 9"); }
        cell_fall(load_slew) { values("1, 4, 9", "11, 2, 8", "5, 30, 7", "9, 8, 60"); }
        fall_transition(load_slew) { values("3, 1, 4", "15, 9, 2", "6, 5, 3", "5, 8, 9"); } } } }
    cell(ONE) { pin(A) { direction : input; capacitance : 1; } pin(Y) { direction : output; function : "A";
      timing() { related_pin : A; timing_sense : positive_unate;
        cell_rise(load) { values("1, 4, 9, 11"); }
        rise_transition(slew) { values("2, 8, 5"); }
        cell_fall(scalar) { values("7"); }
        fall_transition(scalar) { values("9"); } } } } })lib");
  const lt::Library* libs[] = {&library};
  const std::string names[] = {"typ"};
  const auto types = fast::Cell_types::build(libs, names);
  for (const auto* name : {"TWO", "ONE"}) {
    const auto type = types.find(name);
    ASSERT_NE(type, fast::no_index);
    const auto arcs = types.arcs_into(type, types.find_pin(type, "Y"));
    ASSERT_EQ(arcs.size(), 1u);
    for (unsigned group = 0; group < 2; ++group) {
      for (unsigned transition = 0; transition < 2; ++transition) {
        const auto table = types.table(arcs[0], 0, group, transition);
        ASSERT_NE(table, fast::no_index);
        for (const float slew : {0.f, 3.f, 10.f, 25.f, 40.f, 90.f, std::numeric_limits<float>::infinity()}) {
          auto curve = types.at_slew(table, slew);
          for (const float load : {0.f, 1.f, 3.f, 5.f, 300.f, 90.f, 60.f, 20.f, 19.f, 2.f}) {
            const float expected = types.lookup(table, {.input_slew = slew, .output_load = load});
            EXPECT_NEAR(curve(load), expected, 1e-5 * (1 + std::abs(expected))) << name << ", table " << table << ", " << slew << " ps, " << load << " fF";
          }
        }
      }
    }
  }
}

TEST(CellTypes, ArcKindsSensesAndConditions) {
  const auto corner = lt::parse(library_text(1.0));
  const lt::Library* libs[] = {&corner};
  const std::string names[] = {"typ"};
  const auto types = fast::Cell_types::build(libs, names);
  const auto inv = types.find("INV");
  ASSERT_NE(inv, fast::no_index);
  const auto y = types.find_pin(inv, "Y");
  ASSERT_EQ(types.arcs_into(inv, y).size(), 1u);
  EXPECT_EQ(types.arcs_into(inv, y)[0].kind, fast::Arc_kind::combinational);
  EXPECT_EQ(types.arcs_into(inv, y)[0].sense, fast::Sense::negative);
  EXPECT_EQ(types.arcs_into(inv, y)[0].from, types.find_pin(inv, "A"));
  EXPECT_EQ(types.pin(inv, y).direction, fast::Direction::output);
  EXPECT_EQ(types.max_capacitance(inv, y, 0), 5.f);
  EXPECT_TRUE(std::isinf(types.max_capacitance(inv, types.find_pin(inv, "A"), 0)));

  const auto xorc = types.find("XOR2");
  EXPECT_EQ(types.arcs_into(xorc, types.find_pin(xorc, "Y")).size(), 2u);
  EXPECT_EQ(types.arcs_into(xorc, types.find_pin(xorc, "Y"))[0].sense, fast::Sense::non_unate);

  const auto ff = types.find("FF");
  ASSERT_NE(ff, fast::no_index);
  EXPECT_TRUE(types.type(ff).sequential);
  EXPECT_TRUE(types.pin(ff, types.find_pin(ff, "CLK")).clock);
  EXPECT_EQ(types.arcs_into(ff, types.find_pin(ff, "Q"))[0].kind, fast::Arc_kind::launch);
  const auto checks = types.arcs_into(ff, types.find_pin(ff, "D"));
  ASSERT_EQ(checks.size(), 2u);
  EXPECT_EQ(checks[0].kind == fast::Arc_kind::setup || checks[1].kind == fast::Arc_kind::setup, true);
  EXPECT_EQ(checks[0].kind == fast::Arc_kind::hold || checks[1].kind == fast::Arc_kind::hold, true);
  EXPECT_EQ(checks[0].from, types.find_pin(ff, "CLK"));
  const auto neg = types.find("NEGFF");
  ASSERT_NE(neg, fast::no_index);
  const auto launch = types.arcs_into(neg, types.find_pin(neg, "Q"));
  ASSERT_EQ(launch.size(), 1u);
  EXPECT_TRUE(launch[0].falling);
  EXPECT_EQ(launch[0].kind, fast::Arc_kind::launch);
  // The state-dependent arc keeps its condition.
  const auto mux = types.find("MUXC");
  ASSERT_NE(mux, fast::no_index);
  const auto arcs = types.arcs_into(mux, types.find_pin(mux, "Y"));
  ASSERT_EQ(arcs.size(), 1u);
  ASSERT_NE(arcs[0].when, fast::no_index);
  EXPECT_EQ(types.condition(arcs[0].when), "S");
}

TEST(CellTypes, ArcsAreIndexedByPinAndKnowWhetherAnyStateOpensThem) {
  // Two conditions between A and Y that cover every state of B leave nothing for the arc without one; between B and Y
  // one condition leaves the states it does not name.
  auto text = library_text(1.0);
  text.insert(text.rfind('}'),
              "cell(COND) { area : 9; pin(A) { direction : input; capacitance : 2; } pin(B) { direction : input; capacitance : 2; } "
              "pin(Y) { direction : output; function : \"A^B\"; "
                  + comb("A", "positive_unate", 10, 11, 1, "!B") + comb("A", "negative_unate", 12, 13, 1, "B") + comb("A", "non_unate", 14, 15, 1)
                  + comb("B", "positive_unate", 10, 11, 1, "!A") + comb("B", "non_unate", 14, 15, 1) + " } }\n");
  const auto corner = lt::parse(text);
  const lt::Library* libs[] = {&corner};
  const std::string names[] = {"typ"};
  const auto types = fast::Cell_types::build(libs, names);

  // The indexes say the same as a walk over all the arcs of the type.
  for (uint32_t t = 0; t < types.types(); ++t) {
    const auto arcs = types.arcs(t);
    size_t leaving = 0;
    for (uint16_t p = 0; p < types.type(t).pin_count; ++p) {
      for (const auto a : types.arcs_from(t, p)) {
        EXPECT_EQ(arcs[a].from, p);
        ++leaving;
      }
      for (uint16_t q = 0; q < types.type(t).pin_count; ++q) {
        size_t any = 0, combinational = 0, timed = 0;
        for (const auto& arc : arcs) {
          if (arc.from == p && arc.to == q) {
            ++any;
            combinational += arc.kind == fast::Arc_kind::combinational;
            timed += arc.kind == fast::Arc_kind::combinational || arc.kind == fast::Arc_kind::launch;
          }
        }
        const auto expect = [&](std::span<const fast::Cell_types::Link> links, uint16_t other) {
          size_t found = 0;
          for (const auto& link : links) {
            if (link.pin == other) {
              ++found;
              EXPECT_EQ(link.combinational, combinational);
              EXPECT_EQ(link.timed, timed);
            }
          }
          EXPECT_EQ(found, any ? 1u : 0u);
        };
        expect(types.links_from(t, p), q);
        expect(types.links_into(t, q), p);
      }
    }
    EXPECT_EQ(leaving, arcs.size());
  }

  const auto cond = types.find("COND");
  ASSERT_NE(cond, fast::no_index);
  size_t open_a = 0, open_b = 0;
  for (const auto& arc : types.arcs(cond)) {
    const bool a = arc.from == types.find_pin(cond, "A");
    if (arc.when == fast::no_index) {
      EXPECT_EQ(arc.open, !a);
    }
    (a ? open_a : open_b) += arc.open;
  }
  EXPECT_EQ(open_a, 2u);
  EXPECT_EQ(open_b, 2u);

  // A timer that counts the arc without a condition in every state drops it only where one of the conditions is certain.
  EXPECT_FALSE(types.model().default_arcs);
  const auto sign_off = fast::Cell_types::build(libs, names, {.default_arcs = true});
  EXPECT_TRUE(sign_off.model().default_arcs);
  size_t defaults = 0;
  for (const auto* both : {&types, &sign_off}) {
    for (const auto& arc : both->arcs(cond)) {
      EXPECT_EQ(arc.open, both->arc_timed(cond, arc, ~uint64_t{0}));
      EXPECT_TRUE(both == &types || arc.open);
      if (arc.when != fast::no_index) {
        continue;
      }
      ++defaults;
      for (const auto& peer : both->arcs(cond)) {
        if (peer.from == arc.from && peer.when != fast::no_index) {
          const auto holds = *both->condition_truth(peer.when);
          EXPECT_FALSE(both->arc_timed(cond, arc, holds)) << "this condition is certain";
          EXPECT_TRUE(both->arc_timed(cond, peer, holds));
          EXPECT_FALSE(both->arc_timed(cond, peer, ~holds));
        }
      }
    }
  }
  EXPECT_EQ(defaults, 4u);
}

// A record of a timing result names the choices of its timer, and the default adds nothing to the records that exist.
TEST(CellTypes, EveryTimingModelHasAKeyOfItsOwn) {
  std::set<std::string> keys;
  for (unsigned i = 0; i < 8; ++i) {
    const fast::Timing_model model{.default_arcs = (i & 1) != 0, .effective_load = (i & 2) != 0, .opposite_credit = (i & 4) != 0};
    EXPECT_EQ(model.key().empty(), i == 0);
    EXPECT_EQ(model == fast::Timing_model{}, i == 0);
    keys.insert(model.key());
  }
  EXPECT_EQ(keys.size(), 8u);
}

TEST(CellTypes, KnowsWhetherAPinHasARangeOfCapacitances) {
  const std::string names[] = {"typ"};
  for (const std::string_view range : {"", "rise_capacitance_range(2, 2);", "rise_capacitance_range(1, 2);"}) {
    auto text = library_text(1.0);
    text.insert(text.rfind('}'), std::format("cell(LOAD) {{ pin(A) {{ direction : input; rise_capacitance : 2; fall_capacitance : 1; {} }} }}\n", range));
    const auto library = lt::parse(text);
    const lt::Library* libs[] = {&library};
    EXPECT_EQ(fast::Cell_types::build(libs, names).pin_ranges(), range.contains("(1,")) << range;
  }
}

TEST(CellTypes, ACellOrArcMissingFromACornerUsesTheReference) {
  auto text_fast = library_text(1.0);
  auto text_slow = library_text(2.0, /*without=*/"XOR2");
  const auto fast_lib = lt::parse(text_fast), slow_lib = lt::parse(text_slow);
  const lt::Library* libs[] = {&fast_lib, &slow_lib};
  const std::string names[] = {"fast", "slow"};
  const auto types = fast::Cell_types::build(libs, names);
  ASSERT_FALSE(types.diagnostics().empty());
  bool said = false;
  for (const auto& line : types.diagnostics()) {
    said = said || (line.find("XOR2") != std::string::npos && line.find("slow") != std::string::npos);
  }
  EXPECT_TRUE(said);
  const auto xorc = types.find("XOR2");
  ASSERT_NE(xorc, fast::no_index);
  const auto& arc = types.arcs_into(xorc, types.find_pin(xorc, "Y"))[0];
  // The slow corner answers with the fast corner's tables.
  EXPECT_EQ(arc.borrowed_corners, 2u);
  const fast::Query query{10, 10, 0, 0};
  EXPECT_FLOAT_EQ(types.lookup(types.table(arc, 1, 0, 0), query), types.lookup(types.table(arc, 0, 0, 0), query));
  EXPECT_THROW(fast::Cell_types::build({}, {}), std::invalid_argument);
}
