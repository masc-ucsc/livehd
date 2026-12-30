// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
// The design mapping BSYN runs and the cone providers of the placement, with no ABC linked into this test.
#include "tmap_provider.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <set>
#include <vector>

#include "cone_map.hpp"
#include "design_prepare.hpp"
#include "flatten.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "synth/bsyn/backseed.hpp"
#include "test_library.hpp"
#include "tmap_backend.hpp"
namespace livehd::tmap {
namespace {
namespace gu = graph_util;
TEST(NativeProof, AllColorOutputsMustMatchIncludingTheHighHalfOfAWideLut) {
  using Net = synth::Lnet;
  const auto build = [](bool broken) {
    Net net;
    std::array<synth::Lid, 8> pins;
    for (auto& pin : pins) {
      pin = net.add_input("");
    }
    std::array<uint64_t, 4> truth{0, 0, 0, broken ? 0ULL : (1ULL << 63)};
    net.add_output(Net::kConst0, "zero");
    net.add_output(net.add_lut(pins, truth), "all");
    return net;
  };
  Net ref;
  auto term = ref.add_input("");
  for (int i = 1; i < 8; ++i) {
    term = ref.add_lut({term, ref.add_input("")}, Net::kAnd2);
  }
  ref.add_output(Net::kConst0, "zero");
  ref.add_output(term, "all");
  EXPECT_EQ(synth::prove_equivalent("native", ref, build(false)), true);
  EXPECT_EQ(synth::prove_equivalent("native", ref, build(true)), false);
  ref.add_latch("state", '0');
  EXPECT_EQ(synth::prove_equivalent("native", ref, ref), false);
}

class NativeTmap : public ::testing::Test {
protected:
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> top;
  hhds::Node_class flop;
  std::string directory;
  void SetUp() override {
    directory = (std::filesystem::temp_directory_path() / "native-tmap-XXXXXX").string();
    ASSERT_NE(mkdtemp(directory.data()), nullptr);
    diag::sink().clear();
    diag::sink().set_human_stderr(false);
    diag::sink().set_jsonl_path("off");
    auto io = library.create_io("top");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_input("clk", 3);
    io->add_output("q", 4);
    for (auto name : {"a", "b", "clk", "q"}) {
      io->set_bits(name, 1);
      io->set_unsign(name, true);
    }
    top = io->create_graph();
    auto x = gu::create_typed_node(*top, Ntype_op::Xor);
    top->get_input_pin("a").connect_sink(x.create_sink_pin(0));
    top->get_input_pin("b").connect_sink(x.create_sink_pin(1));
    auto data = x.create_driver_pin(0);
    gu::set_ubits(data, 1);
    flop = gu::create_typed_node(*top, Ntype_op::Flop);
    flop.attr(hhds::attrs::name).set("state");
    data.connect_sink(gu::setup_sink_by_name(flop, "din"));
    top->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
    auto q = flop.create_driver_pin(0);
    gu::set_ubits(q, 1);
    gu::set_pin_name(q, "state");
    q.connect_sink(top->get_output_pin("q"));
  }
  // Another top, with one-bit ports.
  void open(const std::string& name, const std::vector<std::string>& inputs, const std::vector<std::string>& outputs) {
    auto io = library.create_io(name);
    int port = 0;
    for (const auto* names : {&inputs, &outputs}) {
      for (const auto& pin : *names) {
        names == &inputs ? io->add_input(pin, ++port) : io->add_output(pin, ++port);
        io->set_bits(pin, 1);
        io->set_unsign(pin, true);
      }
    }
    top = io->create_graph();
  }
  hhds::Pin_class gate(Ntype_op op, const std::vector<hhds::Pin_class>& inputs, int color = 0) {
    auto node = gu::create_typed_node(*top, op);
    if (color) {
      gu::set_color(node, color);
    }
    for (size_t i = 0; i < inputs.size(); ++i) {
      inputs[i].connect_sink(node.create_sink_pin(i));
    }
    auto out = node.create_driver_pin(0);
    gu::set_ubits(out, 1);
    return out;
  }
  void TearDown() override {
    if (HasFailure()) {
      for (const auto& d : diag::sink().records()) {
        std::cerr << d.code << ": " << d.message << '\n';
      }
    }
    diag::sink().clear();
    std::filesystem::remove_all(directory);
  }
};

TEST_F(NativeTmap, ReloadsPreBackwardColorAndPinBindings) {
  synth::Tmap_options options;
  options.library = "inou/prp/tests/abc/test.lib";
  options.cache_directory = directory + "/mapping";
  options.backsynth_seed = "native";
  unsigned maps = 0;
  options.admission = [&](std::string_view stage) {
    maps += stage == "native-map";
    return true;
  };
  auto cold = map_design(top, options);
  ASSERT_TRUE(cold.design) << cold.reason;
  ASSERT_GT(maps, 0u);
  const auto& initial = cold.design->backsynth_seeds->regions;
  ASSERT_FALSE(initial.empty());
  maps = 0;
  auto warm = map_design(top, options);
  ASSERT_TRUE(warm.design) << warm.reason;
  EXPECT_EQ(maps, 0u);
  const auto& restored = warm.design->backsynth_seeds->regions;
  ASSERT_EQ(restored.size(), initial.size());
  for (const auto& [name, seed] : initial) {
    EXPECT_EQ(restored.at(name)->bindings(), seed->bindings());
  }
}

TEST_F(NativeTmap, TimesFromTheClockEdgeLeaveTheRegistersTheirShareOfThePeriod) {
  // The output of the register changes 50 ps after the edge, and its input has to be ready 20 ps before the next one.
  // The AO22 is small and slow. The NAND2s that can replace it are large and fast.
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("AO22x1", 3, 1, {"A", "B", "C", "D"}, {400, 400, 400, 400}, 0, "(A&B)|(C&D)") + R"(  cell(DFFx1) {
    area : 5;
    ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    pin(CLK) { direction : input; capacitance : 1; clock : true; }
    pin(D) { direction : input; capacitance : 1;
      timing() { related_pin : "CLK"; timing_type : setup_rising;
        rise_constraint(t) { values("20, 20", "20, 20"); }
        fall_constraint(t) { values("20, 20", "20, 20"); } } }
    pin(Q) { direction : output; function : "IQ";
      timing() { related_pin : "CLK"; timing_type : rising_edge;
        cell_rise(t) { values("50, 50", "50, 50"); }
        cell_fall(t) { values("50, 50", "50, 50"); }
        rise_transition(t) { values("5, 5", "5, 5"); }
        fall_transition(t) { values("5, 5", "5, 5"); } } }
  }
)");
  synth::Tmap_options options;
  options.library = directory + "/registers.lib";
  std::ofstream(options.library) << text;
  options.backsynth_seed = "balanced";
  open("registers", {"a", "b", "c", "clk"}, {"q"});
  flop = gu::create_typed_node(*top, Ntype_op::Flop);
  flop.attr(hhds::attrs::name).set("state");
  gu::set_color(flop, 1);
  top->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
  const auto state = flop.create_driver_pin(0);
  gu::set_ubits(state, 1);
  state.connect_sink(top->get_output_pin("q"));
  gate(Ntype_op::Or, {gate(Ntype_op::And, {top->get_input_pin("a"), state}, 1), gate(Ntype_op::And, {top->get_input_pin("b"), top->get_input_pin("c")}, 1)}, 1)
      .connect_sink(gu::setup_sink_by_name(flop, "din"));
  const auto apart = map_design(top, options);
  ASSERT_TRUE(apart.design) << apart.reason;
  ASSERT_EQ(apart.design->backsynth_seeds->places.size(), 1U);
  // `due`: when the register reads its input, in inverter delays. Zero: at the end of the period. `joined`: asked for the
  // region as a group.
  const auto area = [&](float target, int32_t due = 0, bool joined = false) {
    const auto& [name, place] = *apart.design->backsynth_seeds->places.begin();
    std::map<std::string, int32_t, std::less<>> registers;
    if (due > 0) {
      registers.emplace("=state", due);
    }
    auto plan = std::make_shared<synth::Cone_plan>();
    if (joined) {
      auto rest = std::make_shared<synth::Cone_plan>();
      rest->groups.push_back(
          {.definition = place.definition, .colors = {place.color}, .target = target, .price = 0.01f, .late = {}, .due = {}, .registers = registers});
      plan->rest = rest;
    } else {
      plan->regions[name] = {.target = target, .due = registers, .price = 0.01f};
    }
    options.cone_plan = plan;
    const auto mapped = map_design(top, options);
    EXPECT_TRUE(mapped.design) << mapped.reason;
    double sum = 0;
    for (const auto& row : mapped.design->regions) {
      sum += row.area;
    }
    return sum;
  };
  const auto slow = area(1000);
  EXPECT_EQ(area(480), slow);
  EXPECT_GT(area(460), slow) << "50 + 400 ps is later than 460 - 20 ps";
  const auto ready = static_cast<int32_t>(450 / Match_library(test::timed_library_of(text)).reference_delay_ps());
  for (const bool joined : {false, true}) {
    EXPECT_EQ(area(1000, ready + 1, joined), slow);
    EXPECT_GT(area(1000, ready - 1, joined), slow) << "the register reads its input before the AO22 is ready";
  }
}

// The design tells when a register reads its input by the name of the cell that it became.
TEST_F(NativeTmap, TheTimeOfARegisterIsFoundByTheNameOfItsCell) {
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("AO22x1", 3, 1, {"A", "B", "C", "D"}, {400, 400, 400, 400}, 0, "(A&B)|(C&D)"));
  for (const auto& [name, state, check, launch] : {
           std::tuple{"DFFx1", "ff(IQ, IQN) { clocked_on : \"CLK\"; next_state : \"D\"; }",  "setup_rising", "rising_edge"},
           {"LATx1",     "latch(IQ, IQN) { enable : \"CLK\"; data_in : \"D\"; }", "setup_falling", "rising_edge"}
  }) {
    text.insert(text.rfind('}'), std::format(R"(  cell({}) {{
    area : 5;
    {}
    pin(CLK) {{ direction : input; capacitance : 1; clock : true; }}
    pin(D) {{ direction : input; capacitance : 1;
      timing() {{ related_pin : "CLK"; timing_type : {};
        rise_constraint(t) {{ values("20, 20", "20, 20"); }}
        fall_constraint(t) {{ values("20, 20", "20, 20"); }} }} }}
    pin(Q) {{ direction : output; function : "IQ";
      timing() {{ related_pin : "CLK"; timing_type : {};
        cell_rise(t) {{ values("50, 50", "50, 50"); }}
        cell_fall(t) {{ values("50, 50", "50, 50"); }}
        rise_transition(t) {{ values("5, 5", "5, 5"); }}
        fall_transition(t) {{ values("5, 5", "5, 5"); }} }} }}
  }}
)",
                                             name, state, check, launch));
  }
  synth::Tmap_options options;
  options.library = directory + "/registers.lib";
  std::ofstream(options.library) << text;
  options.backsynth_seed = "balanced";
  const auto ready = static_cast<int32_t>(450 / Match_library(test::timed_library_of(text)).reference_delay_ps());
  for (const auto& [name, type, bits, lsb, cells] : {
           std::tuple{ "flop",  Ntype_op::Flop, 1, 0, std::vector<std::string>{"flop"}},
           { "word",  Ntype_op::Flop, 2, 0,           {"word[0]", "word[1]"}},
           { "part",  Ntype_op::Flop, 2, 3,           {"part[3]", "part[4]"}},
           {  "bit",  Ntype_op::Flop, 1, 3,                       {"bit[3]"}},
           { "gate", Ntype_op::Latch, 1, 0,                         {"gate"}},
           {"gates", Ntype_op::Latch, 2, 0,         {"gates[0]", "gates[1]"}}
  }) {
    SCOPED_TRACE(name);
    open(std::string("of_") + name, {"a", "b", "c", "clk"}, {"q"});
    for (const auto* port : {"a", "b", "c", "q"}) {
      top->get_io()->set_bits(port, bits);
    }
    auto state = gu::create_typed_node(*top, type);
    state.attr(hhds::attrs::name).set(name);
    gu::set_color(state, 1);
    if (lsb) {
      state.attr(attrs::packed_lsb).set(lsb);
    }
    top->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(state, type == Ntype_op::Flop ? "clock_pin" : "enable"));
    const auto q = state.create_driver_pin(0);
    gu::set_ubits(q, bits);
    q.connect_sink(top->get_output_pin("q"));
    const auto word = [&](Ntype_op op, const hhds::Pin_class& x, const hhds::Pin_class& y) {
      const auto out = gate(op, {x, y}, 1);
      gu::set_ubits(out, bits);
      return out;
    };
    for (const auto* port : {"a", "b", "c"}) {
      gu::set_ubits(top->get_input_pin(port), bits);
    }
    word(Ntype_op::Or, word(Ntype_op::And, top->get_input_pin("a"), q), word(Ntype_op::And, top->get_input_pin("b"), top->get_input_pin("c")))
        .connect_sink(gu::setup_sink_by_name(state, "din"));
    options.cone_plan = nullptr;
    const auto apart = map_design(top, options);
    ASSERT_TRUE(apart.design) << apart.reason;
    std::set<std::string> found;
    for (const auto gid : apart.design->library.all_gids()) {
      if (const auto graph = apart.design->library.get_graph(gid)) {
        for (const auto& node : graph->body().nodes()) {
          if (const auto io = node.get_subnode_io(); io && (io->get_name() == "DFFx1" || io->get_name() == "LATx1")) {
            found.insert(std::string(node.get_name()));
          }
        }
      }
    }
    EXPECT_EQ(found, std::set<std::string>(cells.begin(), cells.end()));
    const auto area = [&](const std::string& early) {
      auto plan = std::make_shared<synth::Cone_plan>();
      auto& choice = plan->regions[apart.design->backsynth_seeds->places.begin()->first];
      choice = {.target = 1000, .price = 0.01f};
      for (const auto& cell : cells) {
        choice.due.emplace("=" + cell, cell == early ? ready / 2 : ready + 1);
      }
      options.cone_plan = plan;
      const auto mapped = map_design(top, options);
      EXPECT_TRUE(mapped.design) << mapped.reason;
      double sum = 0;
      for (const auto& row : mapped.design->regions) {
        sum += row.area;
      }
      return sum;
    };
    const auto slow = area("");
    for (const auto& cell : cells) {
      EXPECT_EQ(area(cell), slow + 3) << cell << " reads its input before the AO22 is ready: NAND2s for this bit alone";
    }
  }
}

TEST_F(NativeTmap, AGroupOfColorsIsOneRegionWithTheTimesOfItsSourcePins) {
  open("colors", {"a", "b", "c"}, {"y", "z"});
  const auto c = top->get_input_pin("c");
  const auto x = gate(Ntype_op::Xor, {top->get_input_pin("a"), top->get_input_pin("b")}, 1);
  const auto y = gate(Ntype_op::Xor, {x, c}, 2), z = gate(Ntype_op::Xor, {x, c}, 3);
  y.connect_sink(top->get_output_pin("y"));
  z.connect_sink(top->get_output_pin("z"));
  const auto pin = [](const hhds::Pin_class& p) {
    return synth::Source_pin{static_cast<uint64_t>(p.get_master_node().get_debug_nid()), static_cast<uint32_t>(p.get_port_id())};
  };

  synth::Tmap_options options;
  options.library = "inou/prp/tests/abc/test.lib";
  options.cache_directory = directory + "/mapping";
  options.backsynth_seed = "balanced";
  const auto apart = map_design(top, options);
  ASSERT_TRUE(apart.design) << apart.reason;
  EXPECT_EQ(apart.design->regions.size(), 3U);
  // Where each region comes from, and the source pins behind its ports.
  std::map<int, std::set<synth::Source_pin>> behind;
  for (const auto& [name, place] : apart.design->backsynth_seeds->places) {
    EXPECT_EQ(place.definition, "colors");
    for (const auto& [port, driver] : place.drivers) {
      behind[place.color].insert(driver);
    }
  }
  EXPECT_EQ(behind[1], (std::set{pin(top->get_input_pin("a")), pin(top->get_input_pin("b")), pin(x)}));
  EXPECT_EQ(behind[2], (std::set{pin(x), pin(c), pin(y)}));
  EXPECT_EQ(behind[3], (std::set{pin(x), pin(c), pin(z)}));

  const auto grouped = [&](int due) {
    auto rest = std::make_shared<synth::Cone_plan>();
    rest->groups.push_back({
        .definition = "colors", .colors = {1, 2},
             .target = 100, .price = 0.01f, .late = {{{pin(c), 0}, 2}},
             .due = {{{pin(y), 0}, due}}
    });
    auto plan = std::make_shared<synth::Cone_plan>();
    plan->rest = rest;
    auto asked = options;
    asked.cone_plan = plan;
    return map_design(top, asked);
  };
  const auto hits = [](const synth::Tmap_result& mapped) {
    return std::ranges::count_if(mapped.design->regions, [](const auto& row) { return std::string_view(row.cache) == "hit"; });
  };
  const auto joined = grouped(5);
  ASSERT_TRUE(joined.design) << joined.reason;
  EXPECT_EQ(joined.design->regions.size(), 2U);
  EXPECT_EQ(hits(joined), 1) << "color 3 keeps its cells";
  EXPECT_EQ(joined.design->backsynth_seeds->available.rest->groups.size(), 1U);
  EXPECT_EQ(hits(grouped(5)), 2);
  EXPECT_EQ(hits(grouped(6)), 1) << "the time asked for `y` is part of the request";
  EXPECT_EQ(gu::color_of(x.get_master_node()), 1) << "the design keeps its colors";
  EXPECT_EQ(gu::color_of(y.get_master_node()), 2);
}

TEST_F(NativeTmap, AGroupMapsTheLogicOfItsMemoryForTheTimesAtItsPins) {
  // The AO22 is small and slow. The NAND2s that can replace it are large and fast.
  auto text = test::sized_library();
  text.insert(text.rfind('}'), test::timed_cell("AO22x1", 3, 1, {"A", "B", "C", "D"}, {400, 400, 400, 400}, 0, "(A&B)|(C&D)"));
  synth::Tmap_options options;
  options.library = directory + "/cells.lib";
  std::ofstream(options.library) << text;
  options.backsynth_seed = "balanced";
  open("buffered", {"a", "b", "c"}, {"q"});
  auto memory = gu::create_typed_node(*top, Ntype_op::Memory);
  memory.attr(hhds::attrs::name).set("words");
  gu::set_color(memory, 1);
  const auto word = memory.create_driver_pin(0);
  gu::set_ubits(word, 1);
  word.connect_sink(top->get_output_pin("q"));
  const auto a = top->get_input_pin("a"), b = top->get_input_pin("b"), c = top->get_input_pin("c");
  gate(Ntype_op::Or, {gate(Ntype_op::And, {a, word}, 1), gate(Ntype_op::And, {b, c}, 1)}, 1).connect_sink(memory.create_sink_pin(3));
  const auto apart = map_design(top, options);
  ASSERT_TRUE(apart.design) << apart.reason;
  ASSERT_EQ(apart.design->backsynth_seeds->places.size(), 1U);
  const auto& pins = apart.design->backsynth_seeds->places.begin()->second.drivers;
  ASSERT_TRUE(pins.contains("words:in_3") && pins.contains("words:out_0"));
  EXPECT_NE(pins.at("words:in_3").second, pins.at("words:out_0").second);
  const auto unit = Match_library(test::timed_library_of(text)).reference_delay_ps();
  const auto area = [&](double written, double read) {
    auto rest = std::make_shared<synth::Cone_plan>();
    rest->groups.push_back({.definition = "buffered",
                            .colors = {1},
                            .target = 1000,
                            .price = 0.01f,
                            .late = {{{pins.at("words:out_0"), 0}, static_cast<uint32_t>(read / unit)}},
                            .due = {{{pins.at("words:in_3"), 0}, static_cast<int32_t>(written / unit)}}});
    auto plan = std::make_shared<synth::Cone_plan>();
    plan->rest = rest;
    options.cone_plan = plan;
    const auto mapped = map_design(top, options);
    EXPECT_TRUE(mapped.design) << mapped.reason;
    return mapped.design->regions.front().area;
  };
  const auto slow = area(1000, 0);
  EXPECT_EQ(area(500, 0), slow);
  EXPECT_GT(area(300, 0), slow) << "the memory reads its data before the AO22 can be ready";
  EXPECT_GT(area(500, 200), slow) << "and the word it writes back comes late";
}

// The name of a region goes by the logic behind its outputs, so an edit changes it. The search for the form does not start
// again.
TEST_F(NativeTmap, AnEditedRegionKeepsTheFormOfItsLastSearch) {
  std::vector<std::string> inputs;
  for (const char bus : {'a', 'b'}) {
    for (int bit = 0; bit < 8; ++bit) {
      inputs.push_back(bus + std::to_string(bit));
    }
  }
  open("edited", inputs, {"y"});
  // color 1: the parity of a & b, one bit after the other. Color 2 reads it.
  hhds::Pin_class chain, last;
  for (int bit = 0; bit < 8; ++bit) {
    last = gate(Ntype_op::And, {top->get_input_pin(inputs[bit]), top->get_input_pin(inputs[bit + 8])}, 1);
    chain = bit == 0 ? last : gate(Ntype_op::Xor, {chain, last}, 1);
  }
  gate(Ntype_op::Or, {chain, top->get_input_pin("a0")}, 2).connect_sink(top->get_output_pin("y"));

  struct Mapped {
    std::string region;
    uint32_t form = 0;
    size_t forms = 0;  // tried after the first one
  };
  diag::set_stats(true);
  const auto map = [&](const std::string& cache) {
    synth::Tmap_options options;
    options.library = "inou/prp/tests/abc/test.lib";
    options.backsynth_seed = "balanced";
    options.backsynth_topology = "rewritten";
    Mapped out;
    const auto plain = map_design(top, options);
    EXPECT_TRUE(plain.design) << plain.reason;
    for (const auto& [name, place] : plain.design->backsynth_seeds->places) {
      if (place.color == 1) {
        out.region = name;
      }
    }
    auto plan = std::make_shared<synth::Cone_plan>();
    plan->regions[out.region] = {.target = 1, .price = 0.01f};
    options.cone_plan = plan;
    options.cache_directory = directory + "/" + cache;
    diag::sink().clear();
    const auto mapped = map_design(top, options);
    EXPECT_TRUE(mapped.design) << mapped.reason;
    out.form = mapped.design->backsynth_seeds->regions.at(out.region)->form;
    for (const auto& record : diag::sink().records()) {
      out.forms += record.code == "region-forms" && record.message.contains(out.region);
    }
    return out;
  };
  const auto before = map("cache");
  EXPECT_GT(before.forms, 1U);
  gu::set_type_op(last.get_master_node(), Ntype_op::Or);
  const auto after = map("cache"), fresh = map("fresh");
  diag::set_stats(false);
  EXPECT_NE(after.region, before.region);
  EXPECT_EQ(after.region, fresh.region);
  EXPECT_EQ(after.form, before.form);
  EXPECT_EQ(after.forms, 0U);
  EXPECT_GT(fresh.forms, 1U);
}

TEST_F(NativeTmap, MapsTheDesignAndPreservesItsStateFunction) {
  std::vector<std::string> stages;
  synth::Tmap_options options;
  options.library = "inou/prp/tests/abc/test.lib";
  options.cache_directory = directory + "/mapping";
  options.admission = [&](std::string_view stage) {
    stages.emplace_back(stage);
    return true;
  };
  auto mapped = map_design(top, options);
  ASSERT_EQ(mapped.status, synth::Tmap_status::mapped) << mapped.reason;
  ASSERT_TRUE(mapped.design);
  ASSERT_FALSE(mapped.design->regions.empty());
  EXPECT_GE(std::count(stages.begin(), stages.end(), "native-map"), 1);
  int gates = 0;
  for (const auto& row : mapped.design->regions) {
    EXPECT_EQ(row.ware_trials, 0);
    gates += row.gates;
  }
  EXPECT_EQ(gates, 1);  // a ^ b is one XOR2x1
  // The cover: the one cell realizes a literal of the logic that was mapped.
  size_t covered = 0;
  for (const auto& row : mapped.design->regions) {
    EXPECT_EQ(row.structure.size(), row.cover.empty() ? 0U : 16U);
    covered += static_cast<size_t>(std::count_if(row.cover.begin(), row.cover.end(), [](uint32_t l) { return l != UINT32_MAX; }));
  }
  EXPECT_EQ(covered, 1U);
  EXPECT_TRUE(mapped.design->cache_enabled);
  EXPECT_EQ(mapped.design->cache_store_failed, 0U);
  EXPECT_TRUE(std::filesystem::is_directory(directory + "/mapping"));
  stages.clear();
  auto warm = map_design(top, options);
  ASSERT_TRUE(warm.design) << warm.reason;
  EXPECT_EQ(std::count(stages.begin(), stages.end(), "native-map"), 0);
  EXPECT_EQ(warm.design->cache_invalid, 0U);
  ASSERT_EQ(warm.design->regions.size(), mapped.design->regions.size());
  for (size_t i = 0; i < warm.design->regions.size(); ++i) {
    const auto& row = warm.design->regions[i];
    EXPECT_STREQ(row.cache, "hit");
    EXPECT_EQ(row.gates, mapped.design->regions[i].gates);
    EXPECT_EQ(row.area, mapped.design->regions[i].area);
    EXPECT_EQ(row.structure, mapped.design->regions[i].structure);  // a hit reports the cover of the body it reuses
    EXPECT_EQ(row.cover, mapped.design->regions[i].cover);
  }
  // The same logic mapped again, cold, beside what a placement measured at its roots: the cell drives that wire.
  {
    auto record = std::make_shared<synth::Physical_record>();
    for (const auto& row : mapped.design->regions) {
      if (row.cover.empty()) {
        continue;
      }
      record->mapped(row.module, row.structure, row.cover);
      for (const auto literal : row.cover) {
        if (literal != UINT32_MAX) {
          synth::Physical_record::Root root;
          root.literal = literal;
          root.wire_ff = 5;
          record->regions[row.module].roots.push_back(root);
        }
      }
    }
    std::string why;
    const auto cells = shared_match_library(options.library, why);
    ASSERT_TRUE(cells) << why;
    auto measured = options;
    measured.cache_directory = directory + "/measured";
    measured.physical = record;
    auto again = map_design(top, measured);
    ASSERT_TRUE(again.design) << again.reason;
    int wired = 0;
    for (const auto& row : again.design->regions) {
      wired += row.wired;
    }
    EXPECT_EQ(wired, cells->timed() ? 1 : 0);  // an untimed library has no loads to add a wire to
    // Another structure of the region has no root in common with the record: nothing is read ...
    record->regions.begin()->second.structure = "0000000000000000";
    measured.cache_directory = directory + "/other";
    again = map_design(top, measured);
    ASSERT_TRUE(again.design) << again.reason;
    for (const auto& row : again.design->regions) {
      EXPECT_EQ(row.wired, 0);
    }
    // ... but the mean wire of the region, which then loads every cell.
    record->regions.begin()->second.wire_ff = 5;
    measured.cache_directory = directory + "/mean";
    again = map_design(top, measured);
    ASSERT_TRUE(again.design) << again.reason;
    wired = 0;
    for (const auto& row : again.design->regions) {
      wired += row.wired;
    }
    EXPECT_EQ(wired, cells->timed() ? 1 : 0);
  }
  mapped = std::move(warm);  // independently evaluate the restored netlist below
  hhds::GraphLibrary flat_library;
  auto flat = partition::flatten_hierarchy(mapped.design->top.get(), &flat_library, "flat");
  ASSERT_TRUE(flat);
  hhds::Node_class state;
  unsigned registers = 0;
  for (auto node : flat->body().nodes()) {
    if (gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io()->get_name() == "DFFx1") {
      state = node;
      ++registers;
    }
  }
  ASSERT_EQ(registers, 1U);
  EXPECT_NE(gu::node_name_of(state).find("state"), std::string_view::npos);
  const auto sink_driver = [](hhds::Node_class node, std::string_view name) {
    auto pin = node.get_sink_pin(node.get_subnode_io()->get_input_port_id(name));
    return pin.get_driver_pin();
  };
  for (unsigned assignment = 0; assignment < 16; ++assignment) {
    std::function<bool(hhds::Pin_class)> eval = [&](hhds::Pin_class pin) -> bool {
      if (pin.is_const()) {
        return gu::const_of(pin).bit_test(0);
      }
      if (pin == flat->get_input_pin("a")) {
        return assignment & 1;
      }
      if (pin == flat->get_input_pin("b")) {
        return assignment & 2;
      }
      if (pin == flat->get_input_pin("clk")) {
        return assignment & 4;
      }
      auto node = pin.get_master_node();
      if (node == state) {
        return assignment & 8;
      }
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        ADD_FAILURE() << "unexpected unmapped operator " << int(gu::type_op_of(node));
        return false;
      }
      const auto cell = node.get_subnode_io()->get_name();
      bool a = eval(sink_driver(node, "A"));
      if (cell == "INVx1") {
        return !a;
      }
      if (cell == "BUFx1") {
        return a;
      }
      bool b = eval(sink_driver(node, "B"));
      if (cell == "XOR2x1") {
        return a != b;
      }
      if (cell == "NAND2x1") {
        return !(a && b);
      }
      if (cell == "NOR2x1") {
        return !(a || b);
      }
      ADD_FAILURE() << "unexpected cell " << cell;
      return false;
    };
    EXPECT_EQ(eval(sink_driver(state, "D")), bool((assignment ^ (assignment >> 1)) & 1));
    EXPECT_EQ(eval(sink_driver(state, "CLK")), bool(assignment & 4));
    EXPECT_EQ(eval(flat->get_output_pin("q").get_driver_pin()), bool(assignment & 8));
  }
}

TEST_F(NativeTmap, DeclarationsBelongToEachMappingSession) {
  Backend_options options;
  options.library = "inou/prp/tests/abc/test.lib";
  partition::Region_body body;
  synth::Region_ctx ctx(body, options);
  std::optional<hhds::GraphLibrary> output;
  for (int run = 0; run < 2; ++run) {
    output.emplace();  // a fresh library at the same address
    Tmap_backend backend(options);
    ASSERT_EQ(backend.start(ctx), synth::Region_backend::Start::started);
    const auto& cells = backend.cells();
    ASSERT_TRUE(cells.inverter());
    const auto& decl = cells.decl(*output, *cells.inverter());
    EXPECT_EQ(output->find_io(decl.name), decl.io);
  }
}

TEST_F(NativeTmap, RefusalsAndBadLibrariesAreResults) {
  synth::Tmap_options options;
  options.library = directory + "/missing.lib";
  EXPECT_EQ(map_design(top, options).status, synth::Tmap_status::invalid);
  options.library = "inou/prp/tests/abc/test.lib";
  options.delay_ps = std::numeric_limits<double>::max();
  EXPECT_EQ(map_design(top, options).status, synth::Tmap_status::invalid);
  options.delay_ps = 0;
  EXPECT_EQ(map_design({}, options).status, synth::Tmap_status::invalid);
  for (const auto fanout : {1U, 4097U}) {
    options.sharing_fanout = fanout;
    EXPECT_EQ(map_design(top, options).status, synth::Tmap_status::invalid);
  }
  options.sharing_fanout = 0;
  for (const auto* margin : {"", "-1", "nan", "inf", "1ps"}) {
    options.reg_margin_percent = margin;
    EXPECT_EQ(map_design(top, options).status, synth::Tmap_status::invalid);
  }
  options.reg_margin_percent = "auto";
  options.admission = [](std::string_view stage) { return stage != "native-map"; };
  const auto refused = map_design(top, options);
  EXPECT_FALSE(refused.design);
  {
    std::ofstream out(directory + "/no_inverter.lib");
    out << "library(x) {\n  cell(NAND2) { area : 1; pin(A) { direction : input; } pin(B) { direction : input; }\n"
           "    pin(Y) { direction : output; function : \"!(A&B)\"; } }\n}\n";
  }
  options.admission = {};
  options.library = directory + "/no_inverter.lib";
  const auto unusable = map_design(top, options);
  EXPECT_FALSE(unusable.design);
  bool reported = false;
  for (const auto& d : diag::sink().records()) {
    reported = reported || d.code == "library";
  }
  EXPECT_TRUE(reported);
  diag::sink().clear();
}

TEST_F(NativeTmap, ConeProvidersMapAPlacedCut) {
  ASSERT_TRUE(synth::has_cone_provider("native"));
  ASSERT_TRUE(synth::has_cone_provider("native.color"));
  ASSERT_TRUE(synth::has_cone_provider("native.color.delay"));
  synth::Lnet logic;
  const auto a = logic.add_input("a"), b = logic.add_input("b"), c = logic.add_input("c");
  logic.add_output(logic.add_lut({logic.add_lut({a, b}, synth::Lnet::kAnd2), c}, synth::Lnet::kXor2), "y");
  synth::Cone_boundary boundary;
  boundary.inputs = {
      { 0, 10},
      { 5, 10},
      {40, 10}
  };
  boundary.outputs = {
      {200, 2}
  };
  boundary.budget_ps = 200;
  for (const auto* provider : {"native", "native.color", "native.color.delay"}) {
    const auto mapped = synth::map_cone(provider, logic, boundary, "inou/prp/tests/abc/timing.lib");
    ASSERT_TRUE(mapped) << provider;
    ASSERT_EQ(mapped->netlist.sources.size(), 3U);
    ASSERT_EQ(mapped->netlist.outputs.size(), 1U);
    // Evaluate the cells against (a & b) ^ c.
    for (unsigned x = 0; x < 8; ++x) {
      std::function<bool(uint32_t)> eval = [&](uint32_t signal) -> bool {
        const auto& s = mapped->netlist.signals[signal];
        if (s.kind == synth::Cell_netlist::Kind::source) {
          return (x >> s.index) & 1U;
        }
        const auto& cell = mapped->netlist.cells[s.index];
        unsigned pins = 0;
        for (size_t p = 0; p < cell.fanins.size(); ++p) {
          pins |= static_cast<unsigned>(eval(cell.fanins[p])) << p;
        }
        return (mapped->cells.type(cell.type).truth >> pins) & 1U;
      };
      EXPECT_EQ(eval(mapped->netlist.outputs[0]), bool((((x & 1U) && (x & 2U)) ? 1U : 0U) ^ ((x >> 2U) & 1U))) << provider << " " << x;
    }
  }
  boundary.inputs.pop_back();  // a boundary that does not match the cut maps nothing
  EXPECT_FALSE(synth::map_cone("native", logic, boundary, "inou/prp/tests/abc/timing.lib"));
}

}  // namespace
}  // namespace livehd::tmap
