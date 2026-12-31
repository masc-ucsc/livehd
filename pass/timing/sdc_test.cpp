// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sdc.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "sdc_tcl.hpp"
#include "test_library.hpp"

namespace fast = livehd::timing::fast;
namespace lt = livehd::liberty::timing;
namespace tcl = livehd::timing::fast::tcl;

namespace {
constexpr float inf = std::numeric_limits<float>::infinity();

// A netlist with names: ports, cells by instance name, nets by the name given to their driver.
struct Design : fast::Design_names {
  lt::Library library = lt::parse(fast::test::library_text(1.0));
  fast::Cell_types types;
  std::unique_ptr<fast::Netlist> netlist;
  std::map<std::string, uint32_t, std::less<>> cell_by, net_by;

  Design() {
    const lt::Library* pointer = &library;
    const std::vector<std::string> names{"c0"};
    types = fast::Cell_types::build(std::span<const lt::Library* const>(&pointer, 1), names);
    netlist = std::make_unique<fast::Netlist>(types);
  }
  uint32_t in(const char* name) { return netlist->pin(netlist->add_input_port(name), 0u); }
  uint32_t out(const char* name) { return netlist->pin(netlist->add_output_port(name), 0u); }
  uint32_t cell(const char* type, const char* name) {
    const auto c = netlist->add_cell(types.find(type));
    cell_by[name] = c;
    return c;
  }
  uint32_t pin(const char* instance, const char* name) const { return netlist->pin(cell_by.find(instance)->second, name); }
  void wire(uint32_t driver, uint32_t sink) { netlist->connect(driver, sink); }
  uint32_t port(const std::string& name) const {
    for (const auto& p : netlist->ports()) {
      if (p.name == name) {
        return netlist->pin(p.cell, 0u);
      }
    }
    return fast::no_index;
  }
  fast::Constraints read(std::string_view text, fast::Sdc_units units = {}) const { return fast::read_constraints(text, units, *netlist, this); }

  [[nodiscard]] uint32_t cell(std::string_view instance) const override {
    const auto it = cell_by.find(instance);
    return it == cell_by.end() ? fast::no_index : it->second;
  }
  void cells(const std::function<void(std::string_view, uint32_t)>& visit) const override {
    for (const auto& [name, c] : cell_by) {
      visit(name, c);
    }
  }
  [[nodiscard]] uint32_t net_driver(std::string_view net) const override {
    const auto it = net_by.find(net);
    return it == net_by.end() ? fast::no_index : it->second;
  }
  void nets(const std::function<void(std::string_view, uint32_t)>& visit) const override {
    for (const auto& [name, driver] : net_by) {
      visit(name, driver);
    }
  }
};

// Ports only: clock `clk`, inputs `reset`, `a[0]`, `a[1]`, outputs `z`, `y[0]`, `y[1]`.
struct Ports : Design {
  Ports() {
    for (const char* n : {"clk", "reset", "a[0]", "a[1]"}) {
      in(n);
    }
    for (const char* n : {"z", "y[0]", "y[1]"}) {
      out(n);
    }
    netlist->finalize();
  }
};

bool listed(const std::vector<std::string>& unsupported, std::string_view part) {
  return std::ranges::any_of(unsupported, [&](const auto& u) { return u.find(part) != std::string::npos; });
}
std::string all(const std::vector<std::string>& unsupported) {
  std::string text;
  for (const auto& u : unsupported) {
    text += u + "\n";
  }
  return text;
}

std::string run(std::string_view script) {
  tcl::Interp interp([](tcl::Interp::Words&, std::string&) { return false; });
  return interp.eval(script);
}
}  // namespace

TEST(SdcRegisterPaths, OneLaunchToOneCapturePreservesCompetingPaths) {
  Design d;
  const auto clk = d.in("clk");
  for (const auto cell : {"a", "b", "c", "other"}) {
    d.cell("FF", cell);
    d.wire(clk, d.pin(cell, "CLK"));
  }
  d.cell("XOR2", "mix");
  d.wire(d.pin("a", "Q"), d.pin("mix", "A"));
  d.wire(d.pin("b", "Q"), d.pin("mix", "B"));
  d.wire(d.pin("mix", "Y"), d.pin("c", "D"));
  d.wire(d.pin("a", "Q"), d.pin("other", "D"));
  d.netlist->finalize();
  const std::string clocks = "create_clock -period 100 [get_ports clk]\n";
  const auto paths = d.read(clocks + "set_max_delay 23 -from [get_cells a] -to [get_pins c/D]\n"
                                     "set_false_path -from [get_cells b] -to [get_pins c/D]");
  ASSERT_TRUE(paths.unsupported.empty()) << all(paths.unsupported);
  fast::Engine base(*d.netlist, d.read(clocks)), timer(*d.netlist, paths);
  base.evaluate();
  timer.evaluate();
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(d.pin("c", "D")), base.endpoint_setup_slack(d.pin("c", "D")) - 77);
  EXPECT_FLOAT_EQ(timer.endpoint_setup_slack(d.pin("other", "D")), base.endpoint_setup_slack(d.pin("other", "D")));
}

TEST(SdcClockLatency, SchedulesIndividualIdealSinkEdgesAndAnalyses) {
  Design d;
  const auto clk = d.in("clk");
  d.cell("FF", "a");
  d.cell("FF", "b");
  d.wire(clk, d.pin("a", "CLK"));
  d.wire(clk, d.pin("b", "CLK"));
  d.wire(d.pin("a", "Q"), d.pin("b", "D"));
  d.netlist->finalize();
  const std::string clocks = "create_clock -period 100 [get_ports clk]\n";
  const auto constraints=d.read(clocks + "set_clock_latency 12 [get_pins b/CLK]\n"
                      "set_clock_latency -rise -max 18 [get_pins b/CLK]\n");
  ASSERT_TRUE(constraints.unsupported.empty()) << all(constraints.unsupported);
  fast::Engine plain(*d.netlist, d.read(clocks)), scheduled(*d.netlist, constraints);
  plain.evaluate();
  scheduled.evaluate();
  const auto ck = d.pin("b", "CLK"), data = d.pin("b", "D");
  EXPECT_FLOAT_EQ(scheduled.clock_edge(ck, 0, 0, false).arrival, 18);
  EXPECT_FLOAT_EQ(scheduled.clock_edge(ck, 0, 0, true).arrival, 12);
  EXPECT_FLOAT_EQ(scheduled.clock_edge(ck, 0, 1, false).arrival, 12);
  EXPECT_FLOAT_EQ(scheduled.endpoint_setup_slack(data) - plain.endpoint_setup_slack(data), 12);
  EXPECT_FLOAT_EQ(scheduled.hold_slack(data) - plain.hold_slack(data), -18);
  const auto source = d.read(clocks + "set_clock_latency -source 2 [get_clocks clk]\nset_clock_latency 4 [get_clocks clk]");
  ASSERT_TRUE(source.unsupported.empty()) << all(source.unsupported);
  fast::Engine shifted(*d.netlist, source);
  shifted.evaluate();
  EXPECT_FLOAT_EQ(shifted.clock_edge(ck, 0, 0, false).arrival, 6);
}

TEST(SdcClockLatency, VirtualPortClockStaysIndependentOfTheBuiltTree) {
  Design d;
  const auto clk = d.in("clk"), input = d.in("a"), output = d.out("z");
  d.cell("FF", "ff");
  d.wire(clk, d.pin("ff", "CLK"));
  d.wire(input, d.pin("ff", "D"));
  d.wire(d.pin("ff", "Q"), output);
  d.netlist->finalize();
  for (const bool built : {false, true}) {
    const std::string clocks = std::string("create_clock -period 100 [get_ports clk]\ncreate_clock -period 100 -name io\n")
                               + (built ? "set_propagated_clock [get_clocks clk]\n" : "");
    const auto measure = [&](const std::string& flags, const std::string& latency) {
      const auto c
          = d.read(clocks + "set_input_delay -clock io " + flags + " 3 [get_ports a]\nset_output_delay -clock io " + flags + " 4 [get_ports z]\n" + latency);
      EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
      fast::Engine e(*d.netlist, c);
      e.evaluate();
      return std::pair{e.endpoint_setup_slack(output), e.endpoint_setup_slack(d.pin("ff", "D"))};
    };
    const auto base = measure("", "");
    const std::string latency = "set_clock_latency -source 12 [get_clocks io]\nset_clock_latency 18 [get_clocks io]\n";
    const auto shifted = measure("", latency);
    EXPECT_FLOAT_EQ(shifted.first, base.first + 30);
    EXPECT_FLOAT_EQ(shifted.second, base.second - 30);
    EXPECT_EQ(measure("-source_latency_included -network_latency_included", latency), base);
    EXPECT_FLOAT_EQ(measure("-source_latency_included", latency).first, base.first + 18);
    EXPECT_FLOAT_EQ(measure("-network_latency_included", latency).first, base.first + 12);
  }
}

// An input port without a delay and the read data of a memory launch with a clock, as the registers do. A latency of that
// clock moves the launch and the capture.
TEST(SdcClockLatency, AStartWithoutADelayLaunchesWithItsClock) {
  Design d;
  const auto clk = d.in("clk"), other = d.in("other");
  d.cell("BUF", "tree");
  d.wire(other, d.pin("tree", "A"));
  const auto tree = d.pin("tree", "Y");
  std::map<std::string, uint32_t> ends;
  const auto sample = [&](const char* name, uint32_t start, uint32_t clock) {
    d.cell("FF", name);
    d.wire(clock, d.pin(name, "CLK"));
    d.wire(start, d.pin(name, "D"));
    ends[name] = d.pin(name, "D");
  };
  const auto word = [&](const char* name, uint32_t clock) { return d.netlist->pin(d.netlist->add_input_port(name, true, clock), 0u); };
  sample("open", d.in("a"), clk);
  sample("slewed", d.in("b"), clk);
  sample("driven", d.in("c"), clk);
  sample("near", word("near:out_1[0]", clk), clk);
  sample("far", word("far:out_1[0]", tree), tree);
  sample("unknown", word("unknown:out_1[0]", fast::no_index), clk);
  d.netlist->finalize();
  const auto slacks = [&](const std::string& latency) {
    const auto c = d.read(R"(
create_clock -name clk -period 100 [get_ports clk]
create_clock -name other -period 100 [get_ports other]
set_input_transition 20 [get_ports b]
set_driving_cell -lib_cell INV [get_ports c]
)" + latency);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    fast::Engine e(*d.netlist, c);
    e.evaluate();
    std::map<std::string, std::pair<float, float>> out;
    for (const auto& [name, pin] : ends) {
      out[name] = {e.endpoint_setup_slack(pin), e.hold_slack(pin)};
    }
    return out;
  };
  const auto plain = slacks("");
  for (const char* latency : {"set_clock_latency 30 [get_clocks clk]", "set_clock_latency -source 30 [get_clocks clk]",
                              "set_clock_latency 30 [get_clocks other]", "set_clock_latency 30 [all_clocks]"}) {
    for (const auto& [name, slack] : slacks(latency)) {
      EXPECT_NEAR(slack.first, plain.at(name).first, 1e-3) << name << " setup, " << latency;
      EXPECT_NEAR(slack.second, plain.at(name).second, 1e-3) << name << " hold, " << latency;
    }
  }
  // Setup launches with the late latency and hold with the early one.
  for (const auto& [name, slack] : slacks("set_clock_latency -min 10 [all_clocks]\nset_clock_latency -max 30 [all_clocks]")) {
    EXPECT_NEAR(slack.first, plain.at(name).first - 20, 1e-3) << name;
    EXPECT_NEAR(slack.second, plain.at(name).second - 20, 1e-3) << name;
  }
}

namespace {
// Paths from a register, a port with a delay and a port without one (all launched by clock a) to a register, a port with a
// delay and a port without one (captured by clock b), each to an end of its own.
struct Deadlines : Design {
  using Slacks = std::vector<std::array<float, 3>>;  // [start][end]
  std::vector<std::array<uint32_t, 3>> ends;
  Deadlines() {
    const auto a = in("a"), b = in("b"), timed = in("timed"), open = in("open");
    in("c");  // of a clock that has no part in these paths
    cell("FF", "launch");
    wire(a, pin("launch", "CLK"));
    wire(timed, pin("launch", "D"));
    for (const auto& [name, start] : {
             std::pair{"r", pin("launch", "Q")},
             std::pair{"t", timed},
             std::pair{"o", open}
    }) {
      const auto flop = std::string(name) + "_ff";
      cell("FF", flop.c_str());
      wire(b, pin(flop.c_str(), "CLK"));
      ends.push_back({pin(flop.c_str(), "D"), out((std::string(name) + "_timed").c_str()), out((std::string(name) + "_open").c_str())});
      for (const auto end : ends.back()) {
        wire(start, end);
      }
    }
    netlist->finalize();
  }
  fast::Constraints constraints(const std::string& text) const {
    return read(R"(
create_clock -name a -period 1000 [get_ports a]
create_clock -name b -period 1000 [get_ports b]
set_input_delay 10 -clock a [get_ports timed]
set_output_delay 10 -clock b [get_ports *_timed]
)" + text);
  }
  Slacks slacks(const std::string& text) const {
    const auto c = constraints(text);
    EXPECT_TRUE(c.unsupported.empty()) << text << all(c.unsupported);
    return slacks(c);
  }
  Slacks slacks(const fast::Constraints& c) const {
    fast::Engine e(*netlist, c);
    e.evaluate();
    Slacks out;
    for (const auto& row : ends) {
      out.push_back({e.endpoint_setup_slack(row[0]), e.endpoint_setup_slack(row[1]), e.endpoint_setup_slack(row[2])});
    }
    return out;
  }
  // What a latency changes under a deadline, NaN at an end without a check.
  Slacks change(const std::string& deadline, const std::string& latency) const {
    const auto before = slacks(deadline);
    auto after = slacks(latency + deadline);
    for (size_t s = 0; s < after.size(); ++s) {
      for (size_t e = 0; e < 3; ++e) {
        after[s][e] -= before[s][e];
      }
    }
    return after;
  }
  // The forms of -from and of -to, and the starts and ends that each one names.
  struct Form {
    const char* text;
    std::array<bool, 3> named;
  };
  static constexpr std::array<Form, 4> from{
      {{"-from [get_clocks a]", {true, true, false}},
       {"-from [get_pins launch/CLK]", {true, false, false}},
       {"-from [get_ports {timed open}]", {false, true, true}},
       {"", {true, true, true}}}
  };
  static constexpr std::array<Form, 4> to{
      {{"-to [get_clocks b]", {true, true, false}},
       {"-to [get_pins *_ff/D]", {true, false, false}},
       {"-to [get_ports {*_timed *_open}]", {false, true, true}},
       {"", {true, true, true}}}
  };
};
const std::string launch_latency = "set_clock_latency 30 [get_clocks a]\n", capture_latency = "set_clock_latency 30 [get_clocks b]\n";
}  // namespace

// A deadline counts the latency of the launch and of the capture. A port without a delay has neither: the latency that it
// launches with otherwise is not part of the deadline.
TEST(SdcClockLatency, ADeadlineCountsTheLatencyOfTheClocksOfThePath) {
  Deadlines d;
  for (const auto& from : Deadlines::from) {
    for (const auto& to : Deadlines::to) {
      if (!*from.text && !*to.text) {
        continue;
      }
      const auto deadline = std::string("set_max_delay 300 ") + from.text + " " + to.text + "\n";
      const auto launch = d.change(deadline, launch_latency), capture = d.change(deadline, capture_latency);
      for (size_t s = 0; s < 3; ++s) {
        for (size_t e = 0; e < 3; ++e) {
          const bool covered = from.named[s] && to.named[e];
          if (e == 2 && !covered) {
            EXPECT_TRUE(std::isnan(launch[s][e])) << deadline << s << e;
            continue;
          }
          EXPECT_NEAR(launch[s][e], covered && s == 2 ? 0 : -30, 1e-3) << deadline << "start " << s << ", end " << e;
          EXPECT_NEAR(capture[s][e], e == 2 ? 0 : 30, 1e-3) << deadline << "start " << s << ", end " << e;
        }
      }
    }
  }
}

// With -ignore_clock_latency no latency moves a path of the deadline. The other paths keep theirs.
TEST(SdcClockLatency, ADeadlineThatIgnoresTheLatencyOfItsClocks) {
  Deadlines d;
  for (const auto& from : Deadlines::from) {
    for (const auto& to : Deadlines::to) {
      if (!*from.text && !*to.text) {
        continue;
      }
      const auto deadline = std::string("set_max_delay 300 -ignore_clock_latency ") + from.text + " " + to.text + "\n";
      const auto launch = d.change(deadline, launch_latency), capture = d.change(deadline, capture_latency);
      for (size_t s = 0; s < 3; ++s) {
        for (size_t e = 0; e < 3; ++e) {
          const bool covered = from.named[s] && to.named[e];
          if (e == 2 && !covered) {
            EXPECT_TRUE(std::isnan(launch[s][e])) << deadline << s << e;
            continue;
          }
          EXPECT_NEAR(launch[s][e], covered ? 0 : -30, 1e-3) << deadline << "start " << s << ", end " << e;
          EXPECT_NEAR(capture[s][e], covered ? 0 : 30, 1e-3) << deadline << "start " << s << ", end " << e;
        }
      }
    }
  }
  // Of a deadline of each kind on one path the smaller rules, and the latency can decide which one that is.
  const std::string counted = "set_max_delay 300 -from [get_clocks a] -to [get_clocks b]\n",
                    ignoring = "set_max_delay 290 -ignore_clock_latency -from [get_clocks a] -to [get_clocks b]\n";
  const auto plain = d.slacks(counted);
  for (const auto& both : {counted + ignoring, ignoring + counted}) {
    EXPECT_NEAR(d.slacks(both)[0][0], plain[0][0] - 10, 1e-3);
    EXPECT_NEAR(d.slacks(launch_latency + both)[0][0], plain[0][0] - 30, 1e-3);
    EXPECT_NEAR(d.slacks(capture_latency + both)[0][0], plain[0][0] - 10, 1e-3);
  }
  // The latency that a port delay already includes is not in its launch, so there is none to take out.
  const std::string included = "set_input_delay 10 -clock a -network_latency_included [get_ports timed]\n";
  EXPECT_NEAR(d.change(included + ignoring, launch_latency)[1][0], 0, 1e-3);
  // A false path wins over a deadline of either kind.
  EXPECT_EQ(d.slacks(launch_latency + ignoring + "set_false_path -from [get_clocks a] -to [get_clocks b]\n")[0][0], inf);
}

// What no relation between two clocks can take out of a check is listed, and the deadline counts the latency. Every path still
// has its check, so this is no unsupported constraint, for which the flow stops.
TEST(SdcClockLatency, ALatencyThatADeadlineCannotIgnoreIsListed) {
  Deadlines d;
  const char* flag = "-ignore_clock_latency";
  const auto deadline = [](const std::string& rest) { return "set_max_delay 300 " + rest + "\n"; };
  const std::string clocks = " -from [get_clocks a] -to [get_clocks b]", pins = " -to [get_pins *_ff/D]",
                    third = "create_clock -name c -period 1000 [get_ports c]\n";
  for (const auto& [what, rest] : {
           std::pair<std::string, std::string>{     "set_propagated_clock [get_clocks a]\n",                                clocks},
           {     "set_propagated_clock [get_clocks b]\n",                                clocks},
           {     "set_propagated_clock [get_clocks b]\n",               " -from [get_clocks a]"},
           {     "set_propagated_clock [get_clocks a]\n", " -from [get_pins launch/CLK]" + pins},
           {     "set_propagated_clock [get_clocks b]\n",     " -from [get_ports timed]" + pins},
           { "set_clock_latency 5 [get_pins r_ff/CLK]\n",                                clocks},
           {"set_clock_latency -rise 5 [get_clocks b]\n",                                  pins}
  }) {
    const auto c = d.constraints(what + deadline(flag + rest) + deadline(flag + rest));
    EXPECT_TRUE(listed(c.approximated, flag)) << what << rest;
    EXPECT_EQ(c.approximated.size(), 1u) << all(c.approximated);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    const auto counted = d.constraints(what + deadline(rest));
    EXPECT_TRUE(counted.unsupported.empty()) << all(counted.unsupported);
    EXPECT_TRUE(counted.approximated.empty()) << all(counted.approximated);
    EXPECT_EQ(d.slacks(c), d.slacks(counted)) << what << rest;
  }
  for (const auto& [what, rest] : {
           std::pair<std::string, std::string>{third + "set_propagated_clock [get_clocks c]\n",                                            clocks},
           {        "set_propagated_clock [get_clocks b]\n", " -from [get_ports timed] -to [get_ports t_open]"},
           {   "set_clock_latency -rise 5 [get_clocks b]\n",                                            clocks}
  }) {
    const auto c = d.constraints(what + deadline(flag + rest));
    EXPECT_TRUE(c.unsupported.empty()) << what << rest << all(c.unsupported);
    EXPECT_TRUE(c.approximated.empty()) << what << rest << all(c.approximated);
  }
  // The flow propagates every clock once the tree is built.
  EXPECT_TRUE(listed(fast::read_constraints("create_clock -name a -period 1000 [get_ports a]\n" + deadline(std::string(flag) + " -to [get_clocks a]"), {},
                                            *d.netlist, &d, true)
                         .approximated,
                     flag));
}

namespace {
// clk -> near -> far -> the generated clock g -> deep -> the generated clock h. A register on each clock, in a row from the
// input to an output, and an output of g and of h.
struct Generated : Design {
  explicit Generated(const char* near = "INV") {
    const auto clk = in("clk"), din = in("din"), q = out("q"), z = out("z");
    for (const auto& [type, name] : {
             std::pair{ near, "near"},
             std::pair{"INV",  "far"},
             std::pair{"BUF", "deep"}
    }) {
      cell(type, name);
    }
    for (const char* name : {"on_clk", "on_g", "on_h"}) {
      cell("FF", name);
    }
    wire(clk, pin("near", "A"));
    wire(pin("near", "Y"), pin("far", "A"));
    wire(pin("far", "Y"), pin("deep", "A"));
    wire(clk, pin("on_clk", "CLK"));
    wire(pin("far", "Y"), pin("on_g", "CLK"));
    wire(pin("deep", "Y"), pin("on_h", "CLK"));
    wire(din, pin("on_clk", "D"));
    wire(pin("on_clk", "Q"), pin("on_g", "D"));
    wire(pin("on_g", "Q"), pin("on_h", "D"));
    wire(pin("on_g", "Q"), q);
    wire(pin("on_h", "Q"), z);
    netlist->finalize();
  }
  std::unique_ptr<fast::Engine> timed(const std::string& latency) const {
    const auto c = read(R"(
create_clock -name clk -period 1000 [get_ports clk]
create_generated_clock -name g -source [get_ports clk] -divide_by 1 [get_pins far/Y]
create_generated_clock -name h -source [get_pins far/Y] -master_clock g -divide_by 1 [get_pins deep/Y]
set_propagated_clock [all_clocks]
set_input_delay 10 -clock g [get_ports din]
set_output_delay 10 -clock g [get_ports q]
set_output_delay 10 -clock h [get_ports z]
)" + latency);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    auto e = std::make_unique<fast::Engine>(*netlist, c);
    e->evaluate();
    return e;
  }
  void expect_alike(const fast::Engine& a, const fast::Engine& b, const std::string& what) const {
    EXPECT_EQ(a.endpoint_pins().size(), 5u);
    for (const auto pin : a.endpoint_pins()) {
      EXPECT_NEAR(a.endpoint_setup_slack(pin), b.endpoint_setup_slack(pin), 1e-3) << what << " setup at pin " << pin;
      EXPECT_NEAR(a.hold_slack(pin), b.hold_slack(pin), 1e-3) << what << " hold at pin " << pin;
    }
  }
};
}  // namespace

// The source latency of a propagated generated clock is where the clock starts, for its registers as for its ports. The
// path from its master gives the start of an edge without one, and the slew of all.
TEST(SdcClockLatency, AGeneratedClockStartsAtItsOwnSourceLatency) {
  Generated d;
  const auto plain = d.timed(""), zero = d.timed("set_clock_latency -source 0 [get_clocks g]\n"),
             later = d.timed("set_clock_latency -source 300 [get_clocks g]\n"), rising = d.timed("set_clock_latency -source -rise 300 [get_clocks g]\n");
  const auto clock = d.pin("on_g", "CLK"), behind = d.pin("on_h", "CLK"), data = d.pin("on_g", "D");
  for (const bool early : {false, true}) {
    const auto insertion = plain->clock_edge(clock, 0, 0, early).arrival;
    EXPECT_GT(insertion, 20);
    EXPECT_FLOAT_EQ(zero->clock_edge(clock, 0, 0, early).arrival, 0);
    EXPECT_FLOAT_EQ(later->clock_edge(clock, 0, 0, early).arrival, 300);
    EXPECT_FLOAT_EQ(rising->clock_edge(clock, 0, 0, early).arrival, 300);
    EXPECT_FLOAT_EQ(rising->clock_edge(clock, 0, 1, early).arrival, plain->clock_edge(clock, 0, 1, early).arrival);
    EXPECT_FLOAT_EQ(later->clock_edge(clock, 0, 0, early).slew, plain->clock_edge(clock, 0, 0, early).slew);
    // A clock made from g goes on from there.
    EXPECT_NEAR(later->clock_edge(behind, 0, 0, early).arrival - plain->clock_edge(behind, 0, 0, early).arrival, 300 - insertion, 1e-3);
    if (early) {
      EXPECT_NEAR(later->endpoint_setup_slack(data) - plain->endpoint_setup_slack(data), 300 - insertion, 1e-3);
    } else {
      EXPECT_NEAR(later->hold_slack(data) - plain->hold_slack(data), insertion - 300, 1e-3);
    }
  }
  const auto q = d.port("q");
  EXPECT_NEAR(later->endpoint_setup_slack(q), zero->endpoint_setup_slack(q), 1e-3);
  EXPECT_NEAR(later->hold_slack(q), zero->hold_slack(q), 1e-3);
  // An edit of the path from the master keeps the start, like a design that has the other cell from the beginning.
  later->resize_cell(d.cell("near"), d.types.find("INV2"));
  later->evaluate_edits();
  EXPECT_FLOAT_EQ(later->clock_edge(clock, 0, 0, false).arrival, 300);
  const Generated other("INV2");
  other.expect_alike(*later, *other.timed("set_clock_latency -source 300 [get_clocks g]\n"), "after the edit");
}

// A source latency of the master reaches the registers of a propagated generated clock with the clock itself. The ports that
// name the generated clock have it too, so that a latency from which every clock derives changes nothing.
TEST(SdcClockLatency, APortOfAGeneratedClockHasTheSourceLatencyOfTheMaster) {
  Generated d;
  const std::string master = "set_clock_latency -source 300 [get_clocks clk]\n", own = "set_clock_latency -source 100 [get_clocks g]\n";
  d.expect_alike(*d.timed(master), *d.timed(""), "latency of the master");
  // A latency of its own counts instead, also for the clocks made from it.
  const auto both = d.timed(master + own), alone = d.timed(own);
  for (const char* port : {"q", "z"}) {
    EXPECT_NEAR(both->endpoint_setup_slack(d.port(port)), alone->endpoint_setup_slack(d.port(port)), 1e-3) << port;
    EXPECT_NEAR(both->hold_slack(d.port(port)), alone->hold_slack(d.port(port)), 1e-3) << port;
  }

  // Both edges of a divided clock come from the rising edges of its master.
  Design half;
  const auto clk = half.in("clk"), up = half.out("up"), down = half.out("down");
  half.cell("FF", "div");
  half.cell("FF", "rising");
  half.cell("NEGFF", "falling");
  half.wire(clk, half.pin("div", "CLK"));
  for (const auto& [name, port] : {
           std::pair{ "rising",   up},
           std::pair{"falling", down}
  }) {
    half.wire(half.pin("div", "Q"), half.pin(name, "CLK"));
    half.wire(half.pin(name, "Q"), port);
  }
  half.netlist->finalize();
  const auto slacks = [&](const std::string& latency) {
    const auto c = half.read(R"(
create_clock -name clk -period 1000 [get_ports clk]
create_generated_clock -name half -source [get_ports clk] -divide_by 2 [get_pins div/Q]
set_propagated_clock [all_clocks]
set_output_delay 10 -clock half [get_ports up]
set_output_delay 10 -clock half -clock_fall [get_ports down]
)" + latency);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    fast::Engine e(*half.netlist, c);
    e.evaluate();
    return std::array{e.endpoint_setup_slack(up), e.endpoint_setup_slack(down)};
  };
  const auto plain = slacks("");
  for (const std::string edge : {"-rise", "-fall"}) {
    const auto after = slacks("set_clock_latency -source " + edge + " 300 [get_clocks clk]\n");
    EXPECT_NEAR(after[0], plain[0], 1e-3) << edge;
    EXPECT_NEAR(after[1], plain[1], 1e-3) << edge;
  }
}

// A register behind an inverter and one of the falling edge both work with the falling edge of their clock, so with its latency.
TEST(SdcClockLatency, AnInvertedClockPathHasTheLatencyOfTheOtherEdge) {
  Design d;
  const auto clk = d.in("clk"), din = d.in("din");
  d.cell("INV", "inv");
  d.wire(clk, d.pin("inv", "A"));
  for (const auto& [type, name] : {
           std::pair{   "FF",   "direct"},
           std::pair{   "FF", "inverted"},
           std::pair{"NEGFF",  "falling"}
  }) {
    d.cell(type, name);
    d.wire(name == std::string("inverted") ? d.pin("inv", "Y") : clk, d.pin(name, "CLK"));
    d.wire(name == std::string("direct") ? din : d.pin("direct", "Q"), d.pin(name, "D"));
  }
  d.netlist->finalize();
  const auto timed = [&](const std::string& text) {
    const auto c = d.read("create_clock -name clk -period 1000 [get_ports clk]\nset_input_delay 0 -clock clk [get_ports din]\n" + text);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    auto e = std::make_unique<fast::Engine>(*d.netlist, c);
    e->evaluate();
    return e;
  };
  // The pin and the transition that triggers the register, and whether the clock falls then.
  const std::array<std::tuple<const char*, unsigned, bool>, 3> registers{
      {{"direct", 0, false}, {"inverted", 0, true}, {"falling", 1, true}}
  };
  for (const std::string base : {"", "set_propagated_clock [get_clocks clk]\n"}) {
    const auto plain = timed(base);
    for (const std::string kind : {"-source ", ""}) {
      if (!base.empty() && kind.empty()) {
        continue;  // a network latency makes the clock ideal
      }
      for (const bool fall : {false, true}) {
        const auto latency = "set_clock_latency " + kind + (fall ? "-fall" : "-rise") + " 100 [get_clocks clk]\n";
        const auto moved = timed(base + latency);
        for (const auto& [name, t, falls] : registers) {
          for (const bool early : {false, true}) {
            const auto pin = d.pin(name, "CLK");
            EXPECT_NEAR(moved->clock_edge(pin, 0, t, early).arrival - plain->clock_edge(pin, 0, t, early).arrival, falls == fall ? 100 : 0, 1e-3)
                << name << " " << base << latency;
          }
        }
        // Launched by the rising edge and captured by the falling one.
        const auto data = d.pin("inverted", "D");
        EXPECT_NEAR(moved->endpoint_setup_slack(data) - plain->endpoint_setup_slack(data), fall ? 100 : -100, 1e-3) << base << latency;
        EXPECT_NEAR(moved->hold_slack(data) - plain->hold_slack(data), fall ? -100 : 100, 1e-3) << base << latency;
      }
    }
  }
  // The latency of a clock pin is that of its own transition. The source latency still follows the clock.
  const auto pin = d.pin("inverted", "CLK");
  const auto single = timed("set_clock_latency -source -fall 100 [get_clocks clk]\nset_clock_latency -rise 7 [get_pins inverted/CLK]\n");
  EXPECT_FLOAT_EQ(single->clock_edge(pin, 0, 0, false).arrival, 107);
}

// A clock is ideal or propagated as the last of the two commands says.
TEST(SdcClockLatency, ANetworkLatencyMakesAPropagatedClockIdeal) {
  Design d;
  const auto clk = d.in("clk"), a = d.in("a"), z = d.out("z");
  d.cell("BUF", "tree");
  d.cell("FF", "ff");
  d.wire(clk, d.pin("tree", "A"));
  d.wire(d.pin("tree", "Y"), d.pin("ff", "CLK"));
  d.wire(a, d.pin("ff", "D"));
  d.wire(d.pin("ff", "Q"), z);
  d.netlist->finalize();
  const std::string clocks
      = "create_clock -name clk -period 100 [get_ports clk]\nset_input_delay 5 -clock clk [get_ports a]\n"
        "set_output_delay 5 -clock clk [get_ports z]\n",
      propagated = "set_propagated_clock [get_clocks clk]\n", latency = "set_clock_latency 30 [get_clocks clk]\n";
  const auto slacks = [&](const std::string& text, bool built) {
    const auto c = d.read(clocks + text);
    EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    EXPECT_EQ(c.clocks.at(0).propagated, built) << text;
    fast::Engine e(*d.netlist, c);
    e.evaluate();
    const auto data = d.pin("ff", "D");
    return std::array{e.endpoint_setup_slack(data), e.hold_slack(data), e.endpoint_setup_slack(z), e.hold_slack(z)};
  };
  const auto ideal = slacks("", false), last = slacks(propagated + latency, false);
  for (size_t i = 0; i < ideal.size(); ++i) {
    EXPECT_NEAR(last[i], ideal[i], 1e-3) << i;
  }
  slacks(latency + propagated, true);
  slacks(propagated + "set_clock_latency -source 30 [get_clocks clk]\n", true);
}

// ---- the Tcl the constraint files are written in ----

TEST(SdcTcl, WordsVariablesAndLists) {
  EXPECT_EQ(run("set a 3; set b \"x $a\"; set b"), "x 3");
  EXPECT_EQ(run("set a {x $a [b]}"), "x $a [b]");
  EXPECT_EQ(run("set a 5\nset b ${a}0"), "50");
  EXPECT_EQ(run("set a 1 ;# a comment\n# another\nset a"), "1");
  EXPECT_EQ(run("set a [list 1 {b c} d]\nllength $a"), "3");
  EXPECT_EQ(run("lindex [list 1 {b c} d] 1"), "b c");
  EXPECT_EQ(run("lindex {a b c} end"), "c");
  EXPECT_EQ(run("concat {a b} c {d  e}"), "a b c d  e");
  EXPECT_EQ(run("set l {}; lappend l a; lappend l {b c}; set l"), "a {b c}");
  EXPECT_EQ(run("set a \\\n  7"), "7");
  EXPECT_EQ(run("lsort -unique {b a b c}"), "a b c");
  EXPECT_EQ(run("join {a b c} ,"), "a,b,c");
  EXPECT_EQ(run("lrange {a b c d} 1 2"), "b c");
  EXPECT_EQ(run("set ::g 4; set g"), "4");
  // A list element that needs it is braced, and comes back whole.
  EXPECT_EQ(run("set l [list {a[0]} b]; lindex $l 0"), "a[0]");
}

TEST(SdcTcl, Expressions) {
  EXPECT_EQ(run("expr 1300 / 2"), "650");
  EXPECT_EQ(run("expr 7 / 2"), "3");
  EXPECT_EQ(run("expr -7 / 2"), "-4");  // Tcl rounds an integer division down
  EXPECT_EQ(run("expr 7 / 2.0"), "3.5");
  EXPECT_EQ(run("set p 2500; set f 0.2; expr $p * $f"), "500.0");
  EXPECT_EQ(run("expr {4.0 * 0.683716}"), "2.734864");
  EXPECT_EQ(run("set p 10; expr {$p * 0.2 + 1}"), "3.0");
  EXPECT_EQ(run("expr (1 + 2) * 3"), "9");
  EXPECT_EQ(run("expr {[llength {a b}] == 2}"), "1");
  EXPECT_EQ(run("set d tx; expr {$d eq \"tx\"}"), "1");
  EXPECT_EQ(run("set d rx; expr {$d eq \"tx\" || $d ne \"rx\"}"), "0");
  EXPECT_EQ(run("expr {1 < 2 && 2 <= 2 && 3 > 2 && 2 >= 2 && 1 != 2}"), "1");
  EXPECT_EQ(run("expr {max(1, 2.5, 2)}"), "2.5");
  EXPECT_EQ(run("expr {int(3.7) + round(2.5) + abs(-1)}"), "7");
  EXPECT_EQ(run("expr {1 ? 5 : 6}"), "5");
  EXPECT_EQ(run("expr {\"b\" in {a b c}}"), "1");
  EXPECT_EQ(run("expr {\"d\" in {a b c}}"), "0");
  EXPECT_EQ(run("set l {a b}; expr {\"d\" ni $l}"), "1");
  EXPECT_EQ(run("expr 1e3 + 1"), "1001.0");
  EXPECT_EQ(run("expr 10 % 3"), "1");
  // The side that is not needed is not evaluated.
  EXPECT_EQ(run("expr {0 && [nosuchcommand]}"), "0");
  EXPECT_EQ(run("expr {[info exists x] && $x > 3}"), "0");
  EXPECT_THROW(run("expr {1 +}"), tcl::Error);
  EXPECT_THROW(run("expr {$undefined + 1}"), tcl::Error);
}

TEST(SdcTcl, ControlFlow) {
  EXPECT_EQ(run("set s 0; foreach x {1 2 3} { set s [expr $s + $x] }; set s"), "6");
  EXPECT_EQ(run("set s {}; foreach {a b} {p 1 q 2} { append s $a=$b, }; set s"), "p=1,q=2,");
  EXPECT_EQ(run("set s {}; foreach {a b} {p 1 q} { append s $a=$b, }; set s"), "p=1,q=,");
  EXPECT_EQ(run("set s 0; foreach x {1 2 3 4} { if {$x == 2} continue; if {$x == 4} break; incr s $x }; set s"), "4");
  EXPECT_EQ(run("if {0} { set r a } elseif {1} { set r b } else { set r c }"), "b");
  EXPECT_EQ(run("if {0} { set r a } elseif {0} { set r b } else { set r c }"), "c");
  EXPECT_EQ(run("if {0} { set r a }"), "");
  EXPECT_EQ(run("set s 0; for {set i 0} {$i < 4} {incr i} { incr s $i }; set s"), "6");
  EXPECT_EQ(run("set i 0; while {$i < 3} { incr i }; set i"), "3");
  EXPECT_EQ(run("proc twice {x {y 1}} { return [expr $x * 2 + $y] }\ntwice 4"), "9");
  EXPECT_EQ(run("proc twice {x {y 1}} { expr $x * 2 + $y }\ntwice 4 0"), "8");
  EXPECT_EQ(run("catch { error boom } m; set m"), "boom");
  EXPECT_EQ(run("catch { set a 1 }"), "0");
  EXPECT_EQ(run("set a 1; unset a; info exists a"), "0");
  EXPECT_THROW(run("error {not here}"), tcl::Error);
  EXPECT_THROW(run("nosuchcommand 1"), tcl::Error);
}

TEST(SdcTcl, StringsFormatAndSearch) {
  EXPECT_EQ(run("format {sync0\\[%d\\]/D} 3"), "sync0\\[3\\]/D");
  EXPECT_EQ(run("format %s_%03d_%.2f a 7 1.5"), "a_007_1.50");
  EXPECT_EQ(run("string match {a*[0-9]} ab7"), "1");
  EXPECT_EQ(run("string length hello"), "5");
  EXPECT_EQ(run("string toupper ab"), "AB");
  EXPECT_EQ(run("string equal a a"), "1");
  EXPECT_EQ(run("regexp {^clk_(.*)$} clk_core whole sub; set sub"), "core");
  EXPECT_EQ(run("regsub -all {\\.} a.b.c / r; set r"), "a/b/c");
  EXPECT_EQ(run("lsearch {a b c} b"), "1");
  EXPECT_EQ(run("lsearch {a b c} z"), "-1");
  EXPECT_EQ(run("lsearch -inline -all -not -exact {a b c b} b"), "a c");
  EXPECT_EQ(run("lsearch -inline -all -not {clk a1 a2 b} a*"), "clk b");
  EXPECT_EQ(run("lsearch -all -regexp {clk a1 a2 b} {^a[0-9]$}"), "1 2");
  EXPECT_EQ(run("lsearch -inline {a b c} c"), "c");
}

// ---- the constraint files of the benchmarks ----

TEST(Sdc, EyerissStyle) {
  Ports ports;
  const auto c = ports.read(R"(
set ::sta_dynamic_loop_breaking 1
current_design TOP
set clk_name  clk
set clk_port_name clk
set clk_period 2500
set clk_io_pct 0.2
set clk_port [get_ports $clk_port_name]
create_clock -name $clk_name -period $clk_period $clk_port
set non_clock_inputs [lsearch -inline -all -not -exact [all_inputs] $clk_port]
set_input_delay  [expr $clk_period * $clk_io_pct] -clock $clk_name $non_clock_inputs
set_output_delay [expr $clk_period * $clk_io_pct] -clock $clk_name [all_outputs]
# Reset is an asynchronous control input
set_false_path -from [get_ports reset]
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.clocks.size(), 1u);
  EXPECT_EQ(c.clocks[0].name, "clk");
  EXPECT_FLOAT_EQ(c.clocks[0].period_ps, 2500);
  ASSERT_EQ(c.clocks[0].source_pins.size(), 1u);
  EXPECT_EQ(c.clocks[0].source_pins[0], ports.port("clk"));
  // The three non-clock inputs and the three outputs have a 500 ps delay.
  EXPECT_EQ(c.inputs.size(), 3u);
  for (const auto& in : c.inputs) {
    EXPECT_NE(in.port, "clk");
    EXPECT_FLOAT_EQ(in.delay_ps, 500);
    EXPECT_EQ(in.clock, "clk");
    EXPECT_TRUE(in.late && in.early);
  }
  EXPECT_EQ(c.outputs.size(), 3u);
  ASSERT_EQ(c.cut_pins.size(), 1u);
  EXPECT_EQ(c.cut_pins[0], ports.port("reset"));
  EXPECT_EQ(c.groups, 1u);
}

TEST(Sdc, Sha3StyleWithLoadDrivingCellAndFanout) {
  Ports ports;
  const auto c = ports.read(R"(
current_design sha3
set clk_name  clk
set clk_port_name clk
set clk_period 929
set clk_port [get_ports $clk_port_name]

create_clock -name $clk_name -period $clk_period $clk_port

set non_clock_inputs [all_inputs -no_clocks]
set_input_delay 10 -clock $clk_name $non_clock_inputs
set_output_delay 10 -clock $clk_name [all_outputs]

set_driving_cell -lib_cell BUF -pin Y $non_clock_inputs
set_load [expr 4.0 * 0.5] [all_outputs]
set_max_fanout 32 [current_design]
set_wire_load_mode enclosed
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.inputs.size(), 3u);
  for (const auto& in : c.inputs) {
    EXPECT_EQ(in.drive_type, ports.types.find("BUF"));
    EXPECT_EQ(ports.types.pin(in.drive_type, in.drive_pin).name, "Y");
  }
  ASSERT_EQ(c.outputs.size(), 3u);
  for (const auto& out : c.outputs) {
    EXPECT_FLOAT_EQ(out.load_ff, 2.0f);
    EXPECT_FLOAT_EQ(out.delay_ps, 10);
    EXPECT_TRUE(out.check);
  }
  EXPECT_FLOAT_EQ(c.max_fanout, 32);

  const auto missing = ports.read("create_clock -name c -period 5 [get_ports clk]\nset_driving_cell -lib_cell NOPE -pin QN [all_inputs -no_clocks]\n");
  EXPECT_TRUE(listed(missing.unsupported, "NOPE")) << all(missing.unsupported);
}

// A wrapper that sets variables and sources a shared body, which names its clocks with OpenSTA's get_name and
// filters the clock out of the inputs with `ni` (LogikBench's default.sdc).
TEST(Sdc, SourcedBodyWithGetNameAndListMembership) {
  const auto body = std::string(::testing::TempDir()) + "/sdc_body.sdc";
  {
    std::ofstream file(body);
    file << R"(
set clks [get_ports -quiet {*clk* *clock*}]
foreach p $clks { create_clock -name [get_name $p] -period $PERIOD $p }
set names {}
foreach p $clks { lappend names [get_name $p] }
set data {}
foreach p [all_inputs] {
  if { [get_name $p] ni $names } { lappend data $p }
}
set_input_delay 0 -clock clk $data
set_driving_cell -lib_cell BUF -pin Y $data
)";
  }
  Ports ports;
  const auto c = ports.read("set PERIOD 100\nsource " + body + "\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.clocks.size(), 1u);
  EXPECT_EQ(c.clocks.front().name, "clk");
  EXPECT_FLOAT_EQ(c.clocks.front().period_ps, 100);
  ASSERT_EQ(c.inputs.size(), 3u);  // reset, a[0], a[1]: the clock is not a data input
  for (const auto& in : c.inputs) {
    EXPECT_EQ(in.drive_type, ports.types.find("BUF"));
  }
  EXPECT_TRUE(listed(ports.read("source /no/such/file.sdc\n").unsupported, "source"));
}

TEST(Sdc, PortsByPatternBitsAndFalseToOutput) {
  Ports ports;
  const auto c = ports.read(R"(
create_clock -name core -period 1000 [get_ports clk]
set_clock_uncertainty 25 [get_clocks core]
set_clock_transition 12 core
set_input_delay 100 -clock core [get_ports {a[0] reset}]
set_input_delay 300 -max -clock core [get_ports a*]
set_input_delay 5 -min -clock core [get_ports a*]
set_output_delay 50 -clock core [get_ports y*]
set_input_transition 20 [all_inputs]
set_load 7 [get_ports z]
set_false_path -to [get_ports z]
set_false_path -from [get_ports nothere]
)");
  EXPECT_FLOAT_EQ(c.clocks[0].uncertainty_ps, 25);
  EXPECT_FLOAT_EQ(c.clocks[0].slew_ps, 12);
  // The clock has an electrical transition only. Reset and both data bits have input delays.
  ASSERT_EQ(c.inputs.size(), 4u);
  for (const auto& in : c.inputs) {
    EXPECT_FLOAT_EQ(in.slew_ps, 20);
    if (in.port == "clk") {
      EXPECT_FALSE(in.late);
      EXPECT_FALSE(in.early);
      EXPECT_EQ(in.delay_ps, 0);
    } else if (in.port == "reset") {
      EXPECT_FLOAT_EQ(in.delay_ps, 100);
      EXPECT_FALSE(in.early_set);
    } else {
      EXPECT_FLOAT_EQ(in.delay_ps, 300);
      EXPECT_TRUE(in.early_set);
      EXPECT_FLOAT_EQ(in.early_delay_ps, 5);
    }
  }
  // The two bits of y are checked; z only carries its load.
  ASSERT_EQ(c.outputs.size(), 3u);
  for (const auto& out : c.outputs) {
    EXPECT_EQ(out.check, out.port != "z");
    EXPECT_FLOAT_EQ(out.load_ff, out.port == "z" ? 7 : 0);
  }
  ASSERT_EQ(c.excluded_endpoints.size(), 1u);
  EXPECT_EQ(c.excluded_endpoints[0], ports.port("z"));
  EXPECT_TRUE(c.cut_pins.empty());
  // A port that is not there is said, and the exception that names only it is not applied to anything.
  EXPECT_TRUE(listed(c.unsupported, "nothere")) << all(c.unsupported);
}

// A constraint on all inputs or outputs is for the ports of the top. The pins of a memory inside start and end paths, but
// they are no ports.
TEST(Sdc, ThePinsOfAMemoryAreNoPorts) {
  Design d;
  d.in("clk");
  const auto a = d.in("a"), z = d.out("z");
  auto& net = *d.netlist;
  const auto read = net.pin(net.add_input_port("mem:out_0[0]", true), 0u), written = net.pin(net.add_output_port("mem:in_3[0]", true), 0u);
  d.wire(a, written);
  d.wire(read, z);
  net.finalize();
  const auto c = d.read(R"(
create_clock -name clk -period 1000 [get_ports clk]
set_input_delay 200 -clock clk [all_inputs -no_clocks]
set_output_delay 300 -clock clk [all_outputs]
set_input_transition 50 [get_ports m*]
set_load 4 [all_outputs]
)");
  const auto ports = [](const auto& delays) {
    std::vector<std::string> names;
    for (const auto& delay : delays) {
      names.push_back(delay.port);
    }
    return names;
  };
  EXPECT_EQ(ports(c.inputs), std::vector<std::string>{"a"});
  EXPECT_EQ(ports(c.outputs), std::vector<std::string>{"z"});
}

TEST(Sdc, AnUnmatchedQueryCountsOnlyForACommandWithEffect) {
  Ports ports;
  // set_ideal_network is accepted without effect, so a net it names that synthesis removed loses nothing.
  const auto ideal = ports.read("create_clock -name c -period 5 [get_ports clk]\nset_ideal_network -no_propagate [get_nets gone_rstn]\n");
  EXPECT_TRUE(ideal.unsupported.empty()) << all(ideal.unsupported);
  const auto cut = ports.read("create_clock -name c -period 5 [get_ports clk]\nset_false_path -from [get_ports gone_port]\n");
  EXPECT_TRUE(listed(cut.unsupported, "gone_port")) << all(cut.unsupported);
}

TEST(Sdc, MinAndMaxOnlyDelays) {
  Ports ports;
  const auto c = ports.read(R"(
create_clock -name c -period 1000 [get_ports clk]
set_input_delay -max 300 -clock c [get_ports reset]
set_input_delay -min 40 -clock c [get_ports {a[0]}]
set_output_delay -min 5 -clock c [get_ports z]
)");
  ASSERT_EQ(c.inputs.size(), 2u);
  for (const auto& in : c.inputs) {
    if (in.port == "reset") {
      EXPECT_TRUE(in.late);
      EXPECT_FALSE(in.early);
      EXPECT_FLOAT_EQ(in.delay_ps, 300);
    } else {
      EXPECT_FALSE(in.late);
      EXPECT_TRUE(in.early);
      EXPECT_FLOAT_EQ(in.delay_ps, 40);
    }
  }
  ASSERT_EQ(c.outputs.size(), 1u);
  EXPECT_FALSE(c.outputs.front().check);
  EXPECT_EQ(c.outputs.front().min_delay_ps, 5);
  EXPECT_EQ(c.outputs.front().min_clock, "c");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
}

// The timer infers the check of a clock gate. A zero margin asks for nothing more, so the constraints stay complete.
TEST(Sdc, ZeroClockGatingMarginIsTheInferredCheck) {
  Ports ports;
  const std::string clock = "create_clock -name c -period 100 [get_ports clk]\n";
  const auto zero = ports.read(clock + "set_clock_gating_check -rise -setup 0\nset_clock_gating_check -fall -setup 0 -hold 0.0\n");
  EXPECT_TRUE(zero.unsupported.empty()) << all(zero.unsupported);
  for (const auto* margin : {"-setup 5", "-setup 0 -hold 2", "-high -setup 0"}) {
    EXPECT_TRUE(listed(ports.read(clock + "set_clock_gating_check " + margin + "\n").unsupported, "set_clock_gating_check")) << margin;
  }
}

TEST(Sdc, WhatIsNotModelledIsListedOnceAndTheScriptGoesOn) {
  Ports ports;
  const auto c = ports.read(R"(
create_clock -name c -period 100 [get_ports clk]
set_multicycle_path 2 -from [get_ports a*]
set_multicycle_path 3 -from [get_ports a*]
set_input_delay [expr $undefined * 2] -clock c [all_inputs]
set_false_path -rise_from [get_ports reset]
set_false_path -from [get_ports reset] -through [get_ports z] -through [get_ports z]
some_tool_command 1 2
foreach p {reset nothere} {
  if {[llength [get_ports -quiet $p]] == 0} {
    error "port $p is missing"
  }
  set_input_delay 1 -clock c [get_ports $p]
}
set_output_delay 7 -clock c [get_ports z]
)");
  size_t multicycle = 0;
  for (const auto& u : c.unsupported) {
    multicycle += u.starts_with("set_multicycle_path");
  }
  EXPECT_EQ(multicycle, 1u);
  EXPECT_TRUE(listed(c.unsupported, "undefined")) << all(c.unsupported);
  EXPECT_TRUE(listed(c.unsupported, "-rise_from"));
  EXPECT_TRUE(listed(c.unsupported, "more than one -through"));
  EXPECT_TRUE(listed(c.unsupported, "some_tool_command"));
  EXPECT_TRUE(listed(c.unsupported, "port nothere is missing"));
  // The loop set the delay of reset before it failed, and the command after the loop still ran.
  ASSERT_EQ(c.inputs.size(), 1u);
  EXPECT_EQ(c.inputs[0].port, "reset");
  ASSERT_EQ(c.outputs.size(), 1u);
  EXPECT_FLOAT_EQ(c.outputs[0].delay_ps, 7);
}

TEST(Sdc, UnitsContinuationAndWaveform) {
  Ports ports;
  const auto c = ports.read(
      "create_clock -name c \\\n -period 2 -waveform [list 0 [expr 2 / 2]] [get_ports clk]\nset_load 3 [all_outputs]\n"
      "set_clock_transition -rise -min 0.1 [get_clocks c]\nset_clock_transition -fall -max 0.2 [get_clocks {c}]\n",
      {.time_ps = 1000, .capacitance_ff = 1000});
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.clocks.size(), 1u);
  EXPECT_FLOAT_EQ(c.clocks[0].period_ps, 2000);
  EXPECT_FLOAT_EQ(c.clocks[0].slew_ps, 200);
  ASSERT_EQ(c.outputs.size(), 3u);
  EXPECT_FLOAT_EQ(c.outputs[0].load_ff, 3000);
  EXPECT_FALSE(c.outputs[0].check);
}

TEST(Sdc, GlobalClockDeratesAreDimensionlessAndScopedByDelayType) {
  const auto sdc = fast::read_sdc(R"(
set_timing_derate -clock -early .95
set_timing_derate -clock -late 1.1
set_timing_derate -net_delay -clock -early .8
set_timing_derate -cell_delay -clock -late 1.2
)");
  EXPECT_TRUE(sdc.unsupported.empty()) << all(sdc.unsupported);
  EXPECT_EQ(sdc.clock_derates.cell, (std::array<float, 2>{.95f, 1.2f}));
  EXPECT_EQ(sdc.clock_derates.net, (std::array<float, 2>{.8f, 1.1f}));
  for (const auto cmd :
       {"-data -early .8", "-clock -early -rise .8", "-clock -late -cell_check 1.2", "-clock -early .9 cells", "-clock -early -late 2", "-clock -early 0"}) {
    const auto bad = fast::read_sdc(std::string("set_timing_derate ") + cmd);
    EXPECT_FALSE(bad.unsupported.empty()) << cmd;
    EXPECT_EQ(bad.clock_derates, fast::Clock_derates{}) << cmd;
  }
}

TEST(Sdc, NestedCollectionsPreserveBusBitsInExceptionsAndReplay) {
  const auto sdc = fast::read_sdc(R"(
set_false_path -from [list [get_ports rst] [get_ports {bus[0]}] [get_ports {bus[1] bus[2]}]]
)");
  ASSERT_TRUE(sdc.unsupported.empty()) << all(sdc.unsupported);
  ASSERT_EQ(sdc.false_paths.size(), 1u);
  const auto& from = sdc.false_paths.front().from;
  ASSERT_EQ(from.size(), 4u);
  EXPECT_EQ(from[1].name, "bus[0]");
  EXPECT_EQ(from.back().name, "bus[2]");
  const auto replay = fast::read_sdc(sdc.commands.front().text);
  ASSERT_EQ(replay.false_paths.size(), 1u);
  EXPECT_EQ(replay.false_paths.front().from, from);
}

TEST(Sdc, SurveyWithoutADesign) {
  const auto sdc = fast::read_sdc(R"(
create_clock -name clk -period 10 [get_ports clk]
set_input_delay 2 -clock clk [lsearch -inline -all -not -exact [all_inputs] [get_ports clk]]
set_false_path -from [get_ports rst] -to [get_pins -hierarchical -regexp {^u\.sync\[0\]/D$}]
set_false_path -through [get_nets u.q]
)");
  EXPECT_TRUE(sdc.unsupported.empty()) << all(sdc.unsupported);
  ASSERT_EQ(sdc.clocks.size(), 1u);
  ASSERT_EQ(sdc.false_paths.size(), 2u);
  EXPECT_EQ(sdc.false_paths[0].to.front().kind, fast::Sdc_object::Kind::pin);
  EXPECT_EQ(sdc.false_paths[1].through.front().kind, fast::Sdc_object::Kind::net);
}

// A design bound again and again reads its constraint file once, unless the ports differ, a cell that the file names came
// or went, or the file goes through all the cells.
TEST(Sdc, ReadingIsKeptWhileThePortsAre) {
  Ports ports, same;
  constexpr std::string_view by_port = "create_clock -name clk -period 10 [get_ports clk]\nset_false_path -from [get_ports reset]\n";
  fast::Sdc_reading reading;
  EXPECT_EQ(reading.read(by_port, {}, *ports.netlist, &ports)->clocks.size(), 1u);
  EXPECT_EQ(reading.read(by_port, {}, *same.netlist, &same)->false_paths.size(), 1u);
  EXPECT_EQ(reading.reads(), 1u);
  EXPECT_FLOAT_EQ(static_cast<float>(reading.read(by_port, {10, 1}, *ports.netlist, &ports)->clocks.at(0).period_ps), 100.f);
  EXPECT_EQ(reading.reads(), 2u);
  same.netlist->add_input_port("late");
  reading.read(by_port, {10, 1}, *same.netlist, &same);
  EXPECT_EQ(reading.reads(), 3u);
  constexpr std::string_view by_cell = "create_clock -name clk -period 10 [get_ports clk]\nset_false_path -from [get_cells *]\n";
  reading.read(by_cell, {}, *ports.netlist, &ports);
  reading.read(by_cell, {}, *ports.netlist, &ports);
  EXPECT_EQ(reading.reads(), 5u);
}

TEST(Sdc, ReadingIsKeptWhileTheNamedCellsAre) {
  const auto bank = [](std::initializer_list<const char*> cells) {
    auto d = std::make_unique<Design>();
    const auto clk = d->in("clk");
    for (const auto* cell : cells) {
      d->cell("FF", cell);
      d->wire(clk, d->pin(cell, "CLK"));
    }
    d->netlist->finalize();
    return d;
  };
  const auto two = bank({"a", "b"}), grown = bank({"a", "b", "other"}), one = bank({"b"});
  constexpr std::string_view text = "create_clock -name clk -period 10 [get_ports clk]\n"
                                    "set_false_path -from [get_cells a] -to [get_pins b/D]\n";
  fast::Sdc_reading reading;
  const auto first = reading.read(text, {}, *two->netlist, two.get());
  EXPECT_EQ(first->false_paths.size(), 1u);
  EXPECT_EQ(reading.read(text, {}, *grown->netlist, grown.get()), first);
  EXPECT_EQ(reading.reads(), 1u);
  EXPECT_FALSE(reading.read(text, {}, *one->netlist, one.get())->unsupported.empty());
  EXPECT_EQ(reading.reads(), 2u);
  EXPECT_TRUE(reading.read(text, {}, *two->netlist, two.get())->unsupported.empty());
  EXPECT_EQ(reading.reads(), 3u);
}

// ---- the script as flat commands, for a consumer with its own command handlers (pass.opentimer) ----

TEST(Sdc, FlatCommands) {
  Ports ports;
  const fast::Netlist_design design(*ports.netlist, &ports);
  const auto sdc = fast::read_sdc(R"(current_design top
set clk_name core
set clk_period 1300
set clk_port [get_ports clk]
create_clock -name $clk_name -period $clk_period -waveform [list 0 [expr $clk_period / 2]] $clk_port
set non_clock_inputs [lsearch -inline -all -not -exact [all_inputs] $clk_port]
set_input_delay [expr $clk_period * 0.2] -clock $clk_name $non_clock_inputs
set_input_delay 5 -clock [get_clocks core] [all_inputs -no_clocks]
set_output_delay 10 -clock $clk_name [all_outputs]
foreach p {reset a} {
  set_false_path -from [get_ports $p]
}
set_false_path -from [get_ports -quiet nothere]
set_max_fanout 8 [current_design]
set_input_delay $oops -clock core [all_inputs]
set_load 2 [get_ports {y[1]}]
)",
                                  {}, design);
  std::vector<std::string> text;
  for (const auto& command : sdc.commands) {
    text.push_back(command.error.empty() ? command.text : "error in " + command.name + ": " + command.error);
  }
  const std::vector<std::string> expected{
      "create_clock -name core -period 1300 -waveform {0 650} [get_ports {clk}]",
      // A list that was filtered names its ports; a whole [all_inputs] or [all_outputs] stays the selector.
      "set_input_delay 260.0 -clock core [get_ports {reset a[0] a[1]}]",
      "set_input_delay 5 -clock core [all_inputs -no_clocks]",
      "set_output_delay 10 -clock core [all_outputs]",
      "set_false_path -from [get_ports {reset}]",
      "set_false_path -from [get_ports {a[0] a[1]}]",
      // The exception on a port that is not there is not a command of this design.
      "set_max_fanout 8 [current_design]",
      "error in set_input_delay: can't read \"oops\": no such variable",
      "set_load 2 [get_ports {y[1]}]",
  };
  EXPECT_EQ(text, expected);
  // The line of each command is the line of its top-level command in the file.
  ASSERT_EQ(sdc.commands.size(), expected.size());
  EXPECT_EQ(sdc.commands[0].line, 5u);
  EXPECT_EQ(sdc.commands[4].line, 10u);
  EXPECT_EQ(sdc.commands[5].line, 10u);
  EXPECT_EQ(sdc.commands[7].line, 15u);
  EXPECT_EQ(sdc.commands[8].line, 16u);
}

// ---- clocks on pins, generated clocks, clock groups (litedram, litepci, liteeth, NVDLA partition_o) ----

namespace {
// clk_a and clk_b; ffa (clk_a) <- in; ffb (clk_b) <- INV(ffa.Q); ffc (clk_a) <- XOR(ffa.Q, ffb.Q); out <- ffc.Q.
struct Two_clocks : Design {
  uint32_t ffa, ffb, ffc, inv, x;
  Two_clocks() {
    const auto clk_a = in("clk_a"), clk_b = in("clk_b"), d = in("in"), o = out("out");
    ffa = cell("FF", "ffa");
    ffb = cell("FF", "ffb");
    ffc = cell("FF", "ffc");
    inv = cell("INV", "i1");
    x = cell("XOR2", "x1");
    wire(clk_a, pin("ffa", "CLK"));
    wire(clk_a, pin("ffc", "CLK"));
    wire(clk_b, pin("ffb", "CLK"));
    wire(d, pin("ffa", "D"));
    wire(pin("ffa", "Q"), pin("i1", "A"));
    wire(pin("ffa", "Q"), pin("x1", "A"));
    wire(pin("i1", "Y"), pin("ffb", "D"));
    wire(pin("ffb", "Q"), pin("x1", "B"));
    wire(pin("x1", "Y"), pin("ffc", "D"));
    wire(pin("ffc", "Q"), o);
    netlist->finalize();
  }
};
const char* two_clock_text = R"(
create_clock -name a -period 1000 [get_ports clk_a]
create_clock -name b -period 1500 [get_ports clk_b]
set_input_delay 100 -clock a [get_ports in]
set_output_delay 100 -clock a [get_ports out]
)";
}  // namespace

TEST(Sdc, TwoClocksOfDifferentPeriods) {
  Two_clocks d;
  const auto c = d.read(two_clock_text);
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  // Each clock launches in its own group: from a rising edge of a (0, 1000, 2000) the next edge of b (1500,
  // 3000) is at least 500 away, and so is the next edge of a from one of b.
  ASSERT_EQ(c.groups, 2u);
  const auto ga = c.clocks[0].group, gb = c.clocks[1].group;
  EXPECT_NE(ga, gb);
  EXPECT_FLOAT_EQ(c.setup_relation_ps[ga * 2 + 0], 1000);
  EXPECT_FLOAT_EQ(c.setup_relation_ps[ga * 2 + 1], 500);
  EXPECT_FLOAT_EQ(c.setup_relation_ps[gb * 2 + 0], 500);
  EXPECT_FLOAT_EQ(c.setup_relation_ps[gb * 2 + 1], 1500);
  EXPECT_FLOAT_EQ(c.hold_relation_ps[ga * 2 + 0], 0);
  EXPECT_FLOAT_EQ(c.hold_relation_ps[ga * 2 + 1], 0);  // the edges at 0 coincide
  EXPECT_EQ(c.inputs.at(0).group, ga);

  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  const auto dc = d.pin("ffc", "D"), db = d.pin("ffb", "D");
  // ffb is reached only from clock a, in a's group, and is checked against the 500 ps relation.
  EXPECT_EQ(engine.arrival(db, 0, 0, gb), -inf);
  EXPECT_NEAR(engine.required(db, 0, 0, ga), 500 - 10, 1e-3);
  // ffc is reached from both: each group has its own arrival and its own requirement.
  EXPECT_NE(engine.arrival(dc, 0, 0, ga), -inf);
  EXPECT_NE(engine.arrival(dc, 0, 0, gb), -inf);
  EXPECT_NEAR(engine.required(dc, 0, 0, ga), 1000 - 10, 1e-3);
  EXPECT_NEAR(engine.required(dc, 0, 0, gb), 500 - 10, 1e-3);
  float worst = inf;
  for (const auto g : {ga, gb}) {
    for (unsigned t = 0; t < 2; ++t) {
      worst = std::min(worst, engine.required(dc, 0, t, g) - engine.arrival(dc, 0, t, g));
    }
  }
  EXPECT_FLOAT_EQ(engine.slack(dc), worst);
  EXPECT_EQ(engine.report().groups, 2u);
}

TEST(Sdc, FalsePathBetweenClocksLeavesTheOtherPaths) {
  Two_clocks d;
  const auto blocked = d.read(std::string(two_clock_text) + R"(
set_false_path -from [get_clocks b] -to [get_clocks a]
set_false_path -from [get_clocks a] -to [get_clocks b]
)");
  EXPECT_TRUE(blocked.unsupported.empty()) << all(blocked.unsupported);
  ASSERT_EQ(blocked.groups, 2u);
  const auto ga = blocked.clocks[0].group, gb = blocked.clocks[1].group;
  EXPECT_EQ(blocked.setup_relation_ps[ga * 2 + 1], inf);
  EXPECT_EQ(blocked.setup_relation_ps[gb * 2 + 0], inf);
  EXPECT_EQ(blocked.hold_relation_ps[gb * 2 + 0], inf);

  fast::Engine engine(*d.netlist, blocked);
  engine.evaluate();
  const auto dc = d.pin("ffc", "D"), db = d.pin("ffb", "D");
  // a -> b is not checked at all; ffc keeps the path from ffa and loses the one from ffb.
  EXPECT_EQ(engine.slack(db), inf);
  EXPECT_EQ(engine.hold_slack(db), inf);
  EXPECT_NE(engine.slack(dc), inf);
  EXPECT_EQ(engine.required(dc, 0, 0, gb), inf);

  // The same netlist with one clock domain only and the pin from ffb cut: the path from ffa, alone.
  auto reference = d.read(two_clock_text);
  reference.cut_pins.push_back(d.pin("x1", "B"));
  fast::Engine alone(*d.netlist, reference);
  alone.evaluate();
  for (unsigned t = 0; t < 2; ++t) {
    EXPECT_FLOAT_EQ(engine.arrival(dc, 0, t, ga), alone.arrival(dc, 0, t, reference.clocks[0].group));
  }
  EXPECT_FLOAT_EQ(engine.slack(dc), alone.slack(dc));
  EXPECT_FLOAT_EQ(engine.hold_slack(dc), alone.hold_slack(dc));
  // The worst path ends at an endpoint that is still checked and starts in clock a.
  const auto path = engine.worst_path();
  ASSERT_FALSE(path.empty());
  EXPECT_NE(path.back().pin, db);
}

TEST(Sdc, AsynchronousClockGroups) {
  Two_clocks d;
  const auto groups = d.read(std::string(two_clock_text) + "set_clock_groups -asynchronous -group [get_clocks a] -group [get_clocks b]\n");
  const auto paths = d.read(std::string(two_clock_text)
                            + "set_false_path -from [get_clocks b] -to [get_clocks a]\nset_false_path -from [get_clocks a] -to [get_clocks b]\n");
  EXPECT_TRUE(groups.unsupported.empty()) << all(groups.unsupported);
  EXPECT_EQ(groups.setup_relation_ps, paths.setup_relation_ps);
  EXPECT_EQ(groups.hold_relation_ps, paths.hold_relation_ps);
  // One group named: it is apart from every other clock.
  const auto one = d.read(std::string(two_clock_text) + "set_clock_groups -asynchronous -group {a}\n");
  EXPECT_EQ(one.setup_relation_ps, paths.setup_relation_ps);
  // Clocks of one period and no exception share a group: nothing is paid for a second clock.
  const auto same = d.read("create_clock -name a -period 1000 [get_ports clk_a]\ncreate_clock -name b -period 1000 [get_ports clk_b]\n");
  EXPECT_EQ(same.groups, 1u);
}

TEST(Sdc, GeneratedClockOnAPinAndOnAnOutputPort) {
  // clk -> div (a flip-flop that divides by two) -> the clock of ffx; clk also leaves through the port clk_out.
  Design d;
  const auto clk = d.in("clk"), din = d.in("din"), clk_out = d.out("clk_out"), q = d.out("q");
  d.cell("FF", "div");
  d.cell("INV", "divn");
  d.cell("FF", "ffx");
  d.cell("FF", "ff0");
  d.cell("BUF", "fwd");
  d.wire(clk, d.pin("div", "CLK"));
  d.wire(clk, d.pin("ff0", "CLK"));
  d.wire(clk, d.pin("fwd", "A"));
  d.wire(d.pin("fwd", "Y"), clk_out);
  d.wire(d.pin("div", "Q"), d.pin("divn", "A"));
  d.wire(d.pin("div", "Q"), d.pin("ffx", "CLK"));
  d.wire(d.pin("divn", "Y"), d.pin("div", "D"));
  d.wire(din, d.pin("ff0", "D"));
  d.wire(d.pin("ff0", "Q"), d.pin("ffx", "D"));
  d.wire(d.pin("ffx", "Q"), q);
  d.netlist->finalize();
  const auto c = d.read(R"(
set clk_port [get_ports clk]
create_clock -name clk -period 1000 $clk_port
set driver [get_pins -quiet div/Q]
if {[llength $driver] == 1} {
  create_generated_clock -name half -source $clk_port -divide_by 2 $driver
} else {
  error "the divider is missing"
}
create_generated_clock -name fwd -source [get_ports clk] -divide_by 1 [get_ports clk_out]
set_input_delay 100 -clock clk [all_inputs -no_clocks]
set_output_delay 100 -clock clk [all_outputs]
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.clocks.size(), 3u);
  EXPECT_EQ(c.clocks[1].name, "half");
  EXPECT_FLOAT_EQ(c.clocks[1].period_ps, 2000);
  ASSERT_EQ(c.clocks[1].source_pins.size(), 1u);
  EXPECT_EQ(c.clocks[1].source_pins[0], d.pin("div", "Q"));
  EXPECT_FLOAT_EQ(c.clocks[2].period_ps, 1000);
  EXPECT_EQ(c.clocks[2].source_pins[0], clk_out);

  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // ffx is clocked by the generated clock, the flip-flop on clk by clk, and nothing is unclocked.
  EXPECT_EQ(engine.report().unclocked_flops, 0u);
  EXPECT_TRUE(engine.clock_network(d.pin("ffx", "CLK")));
  EXPECT_TRUE(engine.clock_network(d.pin("div", "Q")));
  EXPECT_TRUE(engine.clock_network(clk_out));
  // clk -> half: from an edge of clk (0, 1000) to the next edge of half (2000): 1000.
  const auto dx = d.pin("ffx", "D");
  EXPECT_NEAR(engine.required(dx, 0, 0), 1000 - 10, 1e-3);
  // The forwarded clock is not a data endpoint; q is, launched by `half` and captured by clk a period later.
  bool has_clk_out = false, has_q = false;
  for (const auto pin : engine.endpoint_pins()) {
    has_clk_out = has_clk_out || pin == clk_out;
    has_q = has_q || pin == q;
  }
  EXPECT_FALSE(has_clk_out);
  EXPECT_TRUE(has_q);
  EXPECT_NEAR(engine.required(q, 0, 0), 1000 - 100, 1e-3);
}

TEST(Sdc, ClockOnThePinOfACellAndAVirtualClock) {
  // The clock comes out of a cell inside the design (a macro in litepci; a buffer here).
  Design d;
  const auto ref = d.in("ref"), din = d.in("din"), q = d.out("q");
  d.cell("BUF", "pll");
  d.cell("FF", "ff");
  d.wire(ref, d.pin("pll", "A"));
  d.wire(d.pin("pll", "Y"), d.pin("ff", "CLK"));
  d.wire(din, d.pin("ff", "D"));
  d.wire(d.pin("ff", "Q"), q);
  d.netlist->finalize();
  const auto c = d.read(R"(
create_clock -name sys -period 800 [get_pins pll/Y]
create_clock -name ref -period 10000 [get_ports ref]
create_clock -name io -period 800
set_clock_groups -asynchronous -group [get_clocks sys] -group [get_clocks ref]
set_input_delay 100 -clock io [get_ports din]
set_output_delay 100 -clock io [get_ports q]
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.clocks.size(), 3u);
  EXPECT_EQ(c.clocks[0].source_pins.front(), d.pin("pll", "Y"));
  EXPECT_TRUE(c.clocks[2].source_pins.empty());
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  EXPECT_EQ(engine.report().unclocked_flops, 0u);
  // The flip-flop is clocked by sys, not by ref whose network ends at the pin sys is made on.
  EXPECT_NEAR(engine.required(d.pin("ff", "D"), 0, 0), 800 - 10, 1e-3);
  EXPECT_EQ(engine.report().endpoints, 2u);

  const auto gone = d.read("create_clock -name sys -period 800 [get_pins nothere/Y]\n");
  EXPECT_TRUE(listed(gone.unsupported, "nothere/Y")) << all(gone.unsupported);
}

// ---- false paths on pins and nets (NVDLA partition_c, NyuziProcessor) ----

namespace {
// in -> ff1.D through an XOR with ffq.Q, in -> ff2.D directly; tck -> sync.D directly; rst -> a net named
// `u.rstn` (the output of a buffer) -> the XOR of ff3.
struct Exceptions : Design {
  Exceptions() {
    const auto clk = in("clk"), din = in("in"), tck = in("tck"), rst = in("rst");
    for (const char* name : {"ffq", "ff1", "ff2", "ff3", "u.sync0[3]"}) {
      cell("FF", name);
      wire(clk, pin(name, "CLK"));
    }
    cell("XOR2", "x1");
    cell("XOR2", "x3");
    cell("BUF", "rbuf");
    wire(din, pin("x1", "A"));
    wire(pin("ffq", "Q"), pin("x1", "B"));
    wire(pin("x1", "Y"), pin("ff1", "D"));
    wire(din, pin("ff2", "D"));
    wire(tck, pin("u.sync0[3]", "D"));
    wire(rst, pin("rbuf", "A"));
    wire(pin("rbuf", "Y"), pin("x3", "A"));
    wire(pin("ffq", "Q"), pin("x3", "B"));
    wire(pin("x3", "Y"), pin("ff3", "D"));
    wire(pin("ff1", "Q"), pin("ffq", "D"));
    net_by["u.rstn"] = pin("rbuf", "Y");
    netlist->finalize();
  }
};
const char* exception_clock = "create_clock -name clk -period 1000 [get_ports clk]\nset_input_delay 100 -clock clk [all_inputs -no_clocks]\n";
}  // namespace

TEST(Sdc, FalsePathThroughANetOfTheDesign) {
  Exceptions d;
  const auto c = d.read(std::string(exception_clock) + R"(
foreach reset_sync_net {
    u.rstn
} {
  set net [get_nets $reset_sync_net]
  if {[llength $net] == 0} {
    error "constraint.sdc: reset synchronizer net $reset_sync_net not found -- update this false-path"
  }
  set_false_path -through $net
}
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.cut_pins.size(), 1u);
  EXPECT_EQ(c.cut_pins[0], d.pin("rbuf", "Y"));
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // ff3 keeps the path from ffq and loses the one through the net.
  auto reference = d.read(exception_clock);
  reference.cut_pins.push_back(d.pin("x3", "A"));
  fast::Engine alone(*d.netlist, reference);
  alone.evaluate();
  EXPECT_FLOAT_EQ(engine.slack(d.pin("ff3", "D")), alone.slack(d.pin("ff3", "D")));

  // The same file on a netlist without the net stops at its own error, which is listed.
  const auto missing = d.read(
      std::string(exception_clock)
      + "set net [get_nets -quiet nope]\nif {[llength $net] == 0} { error \"net nope not found\" }\nset_false_path -through "
        "$net\n");
  EXPECT_TRUE(listed(missing.unsupported, "net nope not found")) << all(missing.unsupported);
  EXPECT_TRUE(missing.cut_pins.empty());
}

TEST(Sdc, FalsePathFromAPortToTheOnlyPinItFeedsIsAnExclusion) {
  Exceptions d;
  const auto c = d.read(std::string(exception_clock) + R"(
foreach {jtag_port jtag_bit} {
    tck 3
} {
    set jtag_pin [get_pins -hierarchical -regexp [format \
        {^u\.sync0\[%d\]/D$} \
        $jtag_bit]]
    if {[llength $jtag_pin] != 1} {
        error "Expected one first-stage synchronizer pin for $jtag_port"
    }
    set_false_path -from [get_ports $jtag_port] -to $jtag_pin
}
unset jtag_port jtag_bit jtag_pin
)");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  // Nothing else reaches that pin, so the check goes and no launch group is needed.
  EXPECT_EQ(c.groups, 1u);
  ASSERT_EQ(c.excluded_endpoints.size(), 1u);
  EXPECT_EQ(c.excluded_endpoints[0], d.pin("u.sync0[3]", "D"));
  EXPECT_TRUE(c.cut_pins.empty());
  // A wildcard query finds the same pin.
  const auto wild = d.read(std::string(exception_clock) + "set_false_path -from [get_ports tck] -to [get_pins {u.sync0*/D}]\n");
  EXPECT_EQ(wild.excluded_endpoints, c.excluded_endpoints);
}

TEST(Sdc, FalsePathFromAPortToOneOfThePinsItFeedsIsALaunchGroup) {
  Exceptions d;
  const auto c = d.read(std::string(exception_clock) + "set_false_path -from [get_ports in] -to [get_pins ff1/D]\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  // `in` also reaches ff2, and ff1 is also reached from ffq: neither a cut nor an exclusion is right.
  EXPECT_TRUE(c.cut_pins.empty());
  EXPECT_TRUE(c.excluded_endpoints.empty());
  ASSERT_EQ(c.groups, 2u);
  uint32_t group = 0;
  for (const auto& in : c.inputs) {
    if (in.port == "in") {
      group = in.group;
    } else {
      EXPECT_EQ(in.group, c.clocks[0].group);
    }
  }
  EXPECT_NE(group, c.clocks[0].group);
  ASSERT_EQ(c.endpoint_relations.size(), 1u);
  EXPECT_EQ(c.endpoint_relations[0].pin, d.pin("ff1", "D"));
  EXPECT_EQ(c.endpoint_relations[0].group, group);
  EXPECT_EQ(c.endpoint_relations[0].setup_ps, inf);

  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // ff1: the path from ffq alone; ff2: still the path from `in`.
  auto reference = d.read(exception_clock);
  fast::Engine plain(*d.netlist, reference);
  plain.evaluate();
  reference.cut_pins.push_back(d.pin("x1", "A"));
  fast::Engine alone(*d.netlist, reference);
  alone.evaluate();
  EXPECT_FLOAT_EQ(engine.slack(d.pin("ff1", "D")), alone.slack(d.pin("ff1", "D")));
  EXPECT_GT(engine.slack(d.pin("ff1", "D")), plain.slack(d.pin("ff1", "D")));
  EXPECT_FLOAT_EQ(engine.slack(d.pin("ff2", "D")), plain.slack(d.pin("ff2", "D")));
  EXPECT_FLOAT_EQ(engine.hold_slack(d.pin("ff1", "D")), alone.hold_slack(d.pin("ff1", "D")));
}

// ---- set_max_delay ----

TEST(Sdc, MaxDelayOnABlockWithoutAClock) {
  // a -> INV -> XOR <- b, to the port z: no clock anywhere.
  Design d;
  const auto a = d.in("a"), b = d.in("b"), z = d.out("z");
  d.cell("INV", "i1");
  d.cell("XOR2", "x1");
  d.wire(a, d.pin("i1", "A"));
  d.wire(d.pin("i1", "Y"), d.pin("x1", "A"));
  d.wire(b, d.pin("x1", "B"));
  d.wire(d.pin("x1", "Y"), z);
  d.netlist->finalize();
  const auto c = d.read("set_max_delay 100 -from [all_inputs] -to [all_outputs]\nset_load 3 [all_outputs]\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  // The endpoint is reported under a virtual clock named after the command; nothing else reaches the port, so
  // the delay is the port's for every start and no launch group is needed.
  ASSERT_EQ(c.clocks.size(), 1u);
  EXPECT_EQ(c.clocks[0].name, "set_max_delay");
  EXPECT_FLOAT_EQ(c.clocks[0].period_ps, 100);
  EXPECT_EQ(c.groups, 1u);
  ASSERT_EQ(c.outputs.size(), 1u);
  EXPECT_TRUE(c.outputs[0].check);
  EXPECT_FALSE(c.outputs[0].clocked);
  EXPECT_FLOAT_EQ(c.outputs[0].load_ff, 3);
  ASSERT_EQ(c.endpoint_relations.size(), 1u);
  EXPECT_EQ(c.endpoint_relations[0].pin, z);
  EXPECT_EQ(c.endpoint_relations[0].group, fast::no_index);
  EXPECT_FLOAT_EQ(c.endpoint_relations[0].setup_ps, 100);

  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  ASSERT_EQ(engine.report().endpoints, 1u);
  // The inputs launch at 0, and the whole delay is the requirement: no setup time, no output delay.
  for (unsigned t = 0; t < 2; ++t) {
    EXPECT_FLOAT_EQ(engine.required(z, 0, t), 100);
  }
  const float longest = std::max(engine.arrival(z, 0, 0), engine.arrival(z, 0, 1));
  EXPECT_GT(longest, 30);  // an inverter and an XOR
  EXPECT_FLOAT_EQ(engine.slack(z), 100 - longest);
  EXPECT_FLOAT_EQ(engine.report().wns_ps, 100 - longest);
  // A tighter delay fails by exactly the difference.
  fast::Engine tight(*d.netlist, d.read("set_max_delay 20 -from [all_inputs] -to [all_outputs]\nset_load 3 [all_outputs]\n"));
  tight.evaluate();
  EXPECT_FLOAT_EQ(tight.report().wns_ps, 20 - longest);
}

namespace {
// in -> INV -> XOR <- ffq.Q, to the port out; in -> ffd.D as well.
struct Feedthrough : Design {
  uint32_t out_pin;
  Feedthrough() {
    const auto clk = in("clk"), din = in("in");
    out_pin = out("out");
    cell("FF", "ffq");
    cell("FF", "ffd");
    cell("INV", "i1");
    cell("XOR2", "x1");
    wire(clk, pin("ffq", "CLK"));
    wire(clk, pin("ffd", "CLK"));
    wire(din, pin("i1", "A"));
    wire(din, pin("ffd", "D"));
    wire(pin("i1", "Y"), pin("x1", "A"));
    wire(pin("ffq", "Q"), pin("x1", "B"));
    wire(pin("x1", "Y"), out_pin);
    wire(pin("ffd", "Q"), pin("ffq", "D"));
    netlist->finalize();
  }
};
const char* feedthrough_clock = "create_clock -name clk -period 1000 [get_ports clk]\nset_input_delay 100 -clock clk [get_ports in]\n";
}  // namespace

TEST(Sdc, InputDelayOverridesEachDataTransitionIndependently) {
  Feedthrough d;
  const auto c = d.read(std::string(feedthrough_clock) + R"(
set_input_delay -max -rise 420 -clock clk [get_ports in]
set_input_delay -min -fall 18 -clock clk [get_ports in]
set_output_delay 5 -clock clk [get_ports out]
)");
  ASSERT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  const auto data = d.pin("ffd", "D");
  EXPECT_FLOAT_EQ(engine.arrival(data, 0, 0), 420);
  EXPECT_FLOAT_EQ(engine.arrival(data, 0, 1), 100);
  EXPECT_FLOAT_EQ(engine.early_arrival(data, 0), 100);
  EXPECT_FLOAT_EQ(engine.early_arrival(data, 1), 18);
  EXPECT_GT(engine.arrival(d.pin("i1", "Y"), 0, 1), engine.arrival(d.pin("i1", "Y"), 0, 0));
  EXPECT_NEAR(engine.slack(data), 1000 - 10 - 420, 1e-3);
}

TEST(Sdc, DataTransitionIsIndependentOfTheClockEdge) {
  Feedthrough d;
  const auto c = d.read(R"(
create_clock -name clk -period 1000 [get_ports clk]
set_input_delay -max -rise 150 -clock clk -clock_fall [get_ports in]
set_input_delay -min -fall -5 -clock clk -clock_fall [get_ports in]
)");
  ASSERT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  const auto data = d.pin("ffd", "D");
  EXPECT_FLOAT_EQ(engine.arrival(data, 0, 0), 150);
  EXPECT_EQ(engine.arrival(data, 0, 1), -inf);
  EXPECT_EQ(engine.early_arrival(data, 0), inf);
  EXPECT_FLOAT_EQ(engine.early_arrival(data, 1), -5);
  EXPECT_NEAR(engine.slack(data), 500 - 10 - 150, 1e-3);
  EXPECT_TRUE(listed(d.read("set_output_delay -rise 2 [get_ports out]").unsupported, "-rise"));
}

TEST(Sdc, ADataEdgeWithoutAnInputDelayStaysUnlaunched) {
  for (unsigned t = 0; t < 2; ++t) {
    Feedthrough d;
    const auto c
        = d.read(std::format("create_clock -name clk -period 1000 [get_ports clk]\nset_input_delay -{} 75 -clock clk [get_ports in]\n", t ? "fall" : "rise"));
    ASSERT_TRUE(c.unsupported.empty()) << all(c.unsupported);
    fast::Engine engine(*d.netlist, c);
    engine.evaluate();
    const auto data = d.pin("ffd", "D"), inverted = d.pin("i1", "Y");
    EXPECT_FLOAT_EQ(engine.arrival(data, 0, t), 75);
    EXPECT_FLOAT_EQ(engine.early_arrival(data, t), 75);
    EXPECT_EQ(engine.arrival(data, 0, 1 - t), -inf);
    EXPECT_EQ(engine.early_arrival(data, 1 - t), inf);
    EXPECT_GT(engine.arrival(inverted, 0, 1 - t), 75);
    EXPECT_EQ(engine.arrival(inverted, 0, t), -inf);
    EXPECT_EQ(engine.early_arrival(inverted, t), inf);
    EXPECT_NEAR(engine.slack(data), 1000 - (t ? 12 : 10) - 75, 1e-3);
  }
}

TEST(Sdc, PortAimSeparatesInputAndOutputPathsFromState) {
  Feedthrough d;
  auto constraints = d.read(std::string(feedthrough_clock) + "set_output_delay 100 -clock clk [get_ports out]\n");
  fast::separate_port_paths(constraints, *d.netlist);
  const auto state = constraints.clocks.front().group, input = constraints.inputs.front().group;
  ASSERT_NE(state, input);
  fast::Engine original(*d.netlist, constraints);
  original.evaluate();
  std::vector<fast::Engine::Path_periods> paths;
  const auto before = original.needed_periods(&paths);
  ASSERT_GT(paths.at(0).ports, paths[0].registers);
  EXPECT_FLOAT_EQ(paths[0].ports, before.at(0));
  {  // Shared launch groups cost less in every edit, and tell the same.
    fast::Engine shared(*d.netlist, d.read(std::string(feedthrough_clock) + "set_output_delay 100 -clock clk [get_ports out]\n"));
    shared.evaluate();
    EXPECT_LT(shared.groups(), original.groups());
    std::vector<fast::Engine::Path_periods> both;
    EXPECT_FLOAT_EQ(shared.needed_periods(&both).at(0), before[0]);
    EXPECT_FLOAT_EQ(both.at(0).ports, paths[0].ports);
    EXPECT_FLOAT_EQ(both[0].registers, paths[0].registers);
  }
  const auto port_key = fast::port_period_key("clk", constraints.clocks);
  fast::set_setup_periods(constraints, {
                                           {   "clk", 400},
                                           {port_key, 600}
  });
  fast::Engine aimed(*d.netlist, constraints);
  aimed.evaluate();
  EXPECT_NEAR(aimed.required(d.pin("ffq", "D"), 0, 0, state), 390, 1e-3);
  EXPECT_NEAR(aimed.required(d.pin("ffd", "D"), 0, 0, input), 590, 1e-3);
  EXPECT_NEAR(aimed.required(d.out_pin, 0, 0, state), 500, 1e-3);
  EXPECT_NEAR(aimed.required(d.out_pin, 0, 0, input), 500, 1e-3);
  EXPECT_FLOAT_EQ(original.hold_slack(d.out_pin), aimed.hold_slack(d.out_pin));
  std::vector<fast::Engine::Path_periods> measured;
  EXPECT_NEAR(aimed.needed_periods(&measured).at(0), before[0], 1e-3);
  EXPECT_NEAR(measured.at(0).registers, paths[0].registers, 1e-3);
  EXPECT_NEAR(measured.at(0).ports, paths[0].ports, 1e-3);
}

TEST(Sdc, ThePeriodOfTheFullCyclesLeavesOutHalfOnes) {
  const std::string full = "create_clock -name clk -period 1000 [get_ports clk]\nset_output_delay 100 -clock clk [get_ports out]\n";
  const std::string half = full + "set_input_delay 150 -clock clk -clock_fall [get_ports in]\n";
  const auto reached = [](const std::string& sdc, bool full_cycles, bool apart) {
    Feedthrough d;
    auto constraints = d.read(sdc);
    EXPECT_TRUE(constraints.unsupported.empty()) << all(constraints.unsupported);
    if (apart) {
      fast::separate_port_paths(constraints, *d.netlist);
    }
    fast::Engine engine(*d.netlist, constraints);
    engine.evaluate();
    std::vector<fast::Engine::Path_periods> paths;
    const auto both = engine.needed_periods(&paths, full_cycles);
    fast::Engine::Path_periods longest;
    for (size_t c = 0; c < paths.size(); ++c) {
      EXPECT_FLOAT_EQ(both.at(c), std::max(paths[c].registers, paths[c].ports));
      longest = {std::max(longest.registers, paths[c].registers), std::max(longest.ports, paths[c].ports)};
    }
    return longest;
  };
  for (const bool apart : {false, true}) {
    const auto none = reached(full, false, apart), all = reached(half, false, apart), whole = reached(half, true, apart);
    ASSERT_GT(none.registers, 0);
    EXPECT_GT(all.ports, none.ports);  // the input launches at the falling edge
    EXPECT_FLOAT_EQ(whole.ports, none.ports);
    EXPECT_FLOAT_EQ(whole.registers, none.registers);
  }
}

TEST(Sdc, PeriodTraceKeepsTheLimitingEdgeWhenAnotherPathHasWorseSlack) {
  Design d;
  const auto clk = d.in("clk"), full = d.in("full"), half = d.in("half");
  for (const auto* name : {"one", "two"}) {
    d.cell("FF", name);
    d.wire(clk, d.pin(name, "CLK"));
  }
  d.wire(full, d.pin("one", "D"));
  d.wire(half, d.pin("two", "D"));
  d.netlist->finalize();
  const auto c = d.read(R"(
create_clock -name clk -period 1000 [get_ports clk]
set_input_delay 1280 -clock clk [get_ports full]
set_input_delay 680 -clock clk -clock_fall [get_ports half]
)");
  ASSERT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  ASSERT_FALSE(engine.worst_path().empty());
  EXPECT_EQ(engine.worst_path().back().pin, d.pin("one", "D"));
  fast::Engine::Period_limit limit;
  const auto periods = engine.needed_periods(nullptr, false, &limit);
  EXPECT_FLOAT_EQ(limit.needed_ps, periods.at(0));
  // Falling data needs 12 ps of setup, so the half cycle needs 692 ps.
  EXPECT_NEAR(limit.needed_ps, 1384, 1e-3);
  EXPECT_NEAR(limit.budget_ps, 500, 1e-3);
  EXPECT_NEAR(limit.slack_ps, -192, 1e-3);
  ASSERT_EQ(limit.path.size(), 2);
  EXPECT_EQ(limit.path.front().pin, half);
  EXPECT_EQ(limit.path.back().pin, d.pin("two", "D"));
  EXPECT_EQ(limit.path.back().transition, 1);
  (void)engine.needed_periods(nullptr, true, &limit);
  ASSERT_EQ(limit.path.size(), 2);
  EXPECT_EQ(limit.path.front().pin, full);
  EXPECT_NEAR(limit.needed_ps, 1292, 1e-3);
}

TEST(Sdc, MaxDelayFromAPortToAPortIsForThatPathOnly) {
  Feedthrough d;
  const auto c = d.read(std::string(feedthrough_clock)
                        + "set_output_delay 100 -clock clk [get_ports out]\nset_max_delay 180 -from [get_ports in] -to [get_ports out]\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  // The port out is also reached from ffq, so the port in launches in a group of its own.
  ASSERT_EQ(c.groups, 2u);
  const auto clock_group = c.clocks[0].group, port_group = c.inputs.at(0).group;
  EXPECT_NE(clock_group, port_group);
  ASSERT_EQ(c.endpoint_relations.size(), 1u);
  EXPECT_EQ(c.endpoint_relations[0].group, port_group);
  EXPECT_FLOAT_EQ(c.endpoint_relations[0].setup_ps, 180);

  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // From the port: the delay less the output delay (the input delay is part of the arrival). From the
  // flip-flop: the period less the output delay.
  EXPECT_FLOAT_EQ(engine.required(d.out_pin, 0, 0, port_group), 180 - 100);
  EXPECT_FLOAT_EQ(engine.required(d.out_pin, 0, 0, clock_group), 1000 - 100);
  EXPECT_GE(engine.arrival(d.out_pin, 0, 0, port_group), 100);
  // The same port into the flip-flop keeps the clock relation.
  EXPECT_NEAR(engine.required(d.pin("ffd", "D"), 0, 0, port_group), 1000 - 10, 1e-3);
  // Hold is not changed by a maximum delay.
  fast::Engine plain(*d.netlist, d.read(std::string(feedthrough_clock) + "set_output_delay 100 -clock clk [get_ports out]\n"));
  plain.evaluate();
  EXPECT_FLOAT_EQ(engine.hold_slack(d.pin("ffd", "D")), plain.hold_slack(d.pin("ffd", "D")));
  EXPECT_LT(engine.slack(d.out_pin), plain.slack(d.out_pin));
}

TEST(Sdc, MaxDelayMakesAnOutputWithoutADelayAnEndpointOfThatPath) {
  Feedthrough d;
  const auto c = d.read(std::string(feedthrough_clock) + "set_max_delay 180 -from [get_ports in] -to [get_ports out]\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  ASSERT_EQ(c.outputs.size(), 1u);
  EXPECT_FALSE(c.outputs[0].clocked);
  const auto clock_group = c.clocks[0].group, port_group = c.inputs.at(0).group;
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // Checked from the port, with the whole delay; from the flip-flop the port stays unconstrained.
  EXPECT_FLOAT_EQ(engine.required(d.out_pin, 0, 0, port_group), 180);
  EXPECT_EQ(engine.required(d.out_pin, 0, 0, clock_group), inf);
  // Without -to, every endpoint the port reaches has the delay: the flip-flop (less its setup) and the output.
  const auto from_only = d.read(std::string(feedthrough_clock) + "set_max_delay 70 -from [get_ports in]\n");
  fast::Engine all_ends(*d.netlist, from_only);
  all_ends.evaluate();
  const auto g = from_only.inputs.at(0).group;
  EXPECT_NEAR(all_ends.required(d.pin("ffd", "D"), 0, 0, g), 70 - 10, 1e-3);
  EXPECT_FLOAT_EQ(all_ends.required(d.out_pin, 0, 0, g), 70);
  EXPECT_NEAR(all_ends.required(d.pin("ffq", "D"), 0, 0, from_only.clocks[0].group), 1000 - 10, 1e-3);
  auto slower = from_only;
  fast::set_setup_periods(slower, {
                                      {"clk", 2000}
  });
  EXPECT_FLOAT_EQ(slower.setup_relation_ps[g], 70);
  EXPECT_FLOAT_EQ(slower.setup_relation_ps[slower.clocks[0].group], 2000);
}

TEST(Sdc, MaxDelayBetweenClocksAndToAPin) {
  Two_clocks d;
  // a -> b is 500 by the clock edges; the delay replaces it. b -> a keeps its 500.
  const auto c = d.read(std::string(two_clock_text) + "set_max_delay 300 -from [get_clocks a] -to [get_clocks b] -ignore_clock_latency\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  const auto ga = c.clocks[0].group, gb = c.clocks[1].group;
  EXPECT_FLOAT_EQ(c.setup_relation_ps[ga * 2 + 1], 300);
  EXPECT_FLOAT_EQ(c.setup_relation_ps[gb * 2 + 0], 500);
  EXPECT_FLOAT_EQ(c.hold_relation_ps[ga * 2 + 1], 0);
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  EXPECT_NEAR(engine.required(d.pin("ffb", "D"), 0, 0, ga), 300 - 10, 1e-3);
  // The only path captured by b has an absolute deadline. Slowing b cannot fix it.
  EXPECT_FLOAT_EQ(engine.needed_periods().at(1), 0);
  auto slower = c;
  fast::set_setup_periods(slower, {
                                      {"b", 3000}
  });
  EXPECT_FLOAT_EQ(slower.setup_relation_ps[ga * 2 + 1], 300);
  EXPECT_FLOAT_EQ(slower.setup_relation_ps[gb * 2 + 1], 3000);

  // A false path or asynchronous groups between the two clocks win over the delay.
  for (const char* stronger : {"set_false_path -from [get_clocks a] -to [get_clocks b]\n", "set_clock_groups -asynchronous -group a -group b\n"}) {
    const auto both = d.read(std::string(two_clock_text) + "set_max_delay 300 -from [get_clocks a] -to [get_clocks b]\n" + stronger);
    EXPECT_EQ(both.setup_relation_ps[both.clocks[0].group * 2 + 1], inf) << stronger;
    // ... also over a delay to a pin of the other domain.
    const auto to_pin = d.read(std::string(two_clock_text) + "set_max_delay 300 -to [get_pins ffb/D]\n" + stronger);
    fast::Engine unchecked(*d.netlist, to_pin);
    unchecked.evaluate();
    EXPECT_EQ(unchecked.slack(d.pin("ffb", "D")), inf) << stronger;
  }

  // To a pin, whatever the start: the delay less the setup time, for every group.
  const auto to_pin = d.read(std::string(two_clock_text) + "set_max_delay 250 -to [get_pins ffc/D]\n");
  ASSERT_EQ(to_pin.endpoint_relations.size(), 1u);
  EXPECT_EQ(to_pin.endpoint_relations[0].group, fast::no_index);
  fast::Engine pinned(*d.netlist, to_pin);
  pinned.evaluate();
  for (const auto g : {to_pin.clocks[0].group, to_pin.clocks[1].group}) {
    EXPECT_NEAR(pinned.required(d.pin("ffc", "D"), 0, 0, g), 250 - 10, 1e-3);
  }
  // Of two delays on one path the smaller rules.
  const auto twice = d.read(std::string(two_clock_text) + "set_max_delay 400 -to [get_pins ffc/D]\nset_max_delay 250 -to [get_pins ffc/D]\n");
  ASSERT_EQ(twice.endpoint_relations.size(), 1u);
  EXPECT_FLOAT_EQ(twice.endpoint_relations[0].setup_ps, 250);
}

TEST(Sdc, ClockExceptionsUseTheSelectedLaunchAndCapturePeriods) {
  Two_clocks d;
  const std::string base = std::string(two_clock_text) + "set_multicycle_path 2 -from [get_clocks a] -to [get_clocks b]\n";
  const auto setup = d.read(base);
  ASSERT_TRUE(setup.unsupported.empty()) << all(setup.unsupported);
  const auto ab = setup.clocks[0].group * 2 + 1;
  EXPECT_FLOAT_EQ(setup.setup_relation_ps.at(ab), 2000);
  EXPECT_FLOAT_EQ(setup.hold_relation_ps.at(ab), 1500);
  const auto hold = d.read(base + "set_multicycle_path 1 -hold -from [get_clocks a] -to [get_clocks b]\n");
  EXPECT_FLOAT_EQ(hold.hold_relation_ps.at(hold.clocks[0].group * 2 + 1), 500);
  const auto minimum = d.read(base + "set_min_delay 120 -from [get_clocks a] -to [get_clocks b]\n");
  EXPECT_FLOAT_EQ(minimum.hold_relation_ps.at(minimum.clocks[0].group * 2 + 1), 120);
}

TEST(Sdc, SetupPeriodsMoveTheEdgesThatCapture) {
  Two_clocks d;
  const std::string text = std::string(two_clock_text)
                           + "set_multicycle_path 2 -from [get_clocks a] -to [get_clocks b]\nset_max_delay 250 -to [get_ports out]\n"
                             "set_clock_uncertainty 20 [get_clocks b]\n";
  const auto asked = d.read(text);
  auto slower = asked;
  fast::set_setup_periods(slower, {
                                      {    "b", 4500},
                                      {"other",    7}
  });
  const auto ga = asked.clocks[0].group, gb = asked.clocks[1].group;
  EXPECT_FLOAT_EQ(slower.clocks[0].period_ps, 1000);  // nothing captured by it moves
  EXPECT_FLOAT_EQ(slower.clocks[1].period_ps, 4500);
  for (const auto from : {ga, gb}) {
    EXPECT_FLOAT_EQ(slower.setup_relation_ps.at(from * 2 + 0), asked.setup_relation_ps.at(from * 2 + 0));
    EXPECT_FLOAT_EQ(slower.setup_relation_ps.at(from * 2 + 1), 3 * asked.setup_relation_ps.at(from * 2 + 1));
  }
  EXPECT_EQ(slower.hold_relation_ps, asked.hold_relation_ps);
  ASSERT_EQ(slower.endpoint_relations.size(), 1u);
  EXPECT_FLOAT_EQ(slower.endpoint_relations[0].setup_ps, 250);

  // On the timed design: a path gains the time its own edges moved apart, and one under set_max_delay nothing.
  fast::Engine before(*d.netlist, asked), after(*d.netlist, slower);
  before.evaluate();
  after.evaluate();
  const auto db = d.pin("ffb", "D"), dc = d.pin("ffc", "D"), out = d.port("out");
  EXPECT_NEAR(after.slack(db) - before.slack(db), 2 * asked.setup_relation_ps.at(ga * 2 + 1), 1e-2);
  EXPECT_FLOAT_EQ(after.slack(dc), before.slack(dc));
  EXPECT_FLOAT_EQ(after.slack(out), before.slack(out));
  EXPECT_FLOAT_EQ(after.hold_slack(db), before.hold_slack(db));

  // What each clock needs. The port under set_max_delay has no say, whatever its slack.
  const auto tight = d.read(std::string(two_clock_text) + "set_max_delay 1 -to [get_ports out]\n");
  fast::Engine timed(*d.netlist, tight);
  timed.evaluate();
  ASSERT_LT(timed.slack(out), 0);
  const auto need = timed.needed_periods();
  ASSERT_EQ(need.size(), 2u);
  EXPECT_NEAR(need[1], 1500 * (1 - timed.slack(db) / 500), 1e-2);  // from a to b the edges are 500 apart
  EXPECT_LT(need[0], 1000);
  auto exact = tight;
  fast::set_setup_periods(exact, {
                                     {"a", need[0]},
                                     {"b", need[1]}
  });
  fast::Engine passing(*d.netlist, exact);
  passing.evaluate();
  EXPECT_NEAR(passing.slack(db), 0, 1e-2);
  EXPECT_GT(passing.slack(dc), -1e-2);
}

TEST(Sdc, ShortestPeriodsAskAgainWhileTheAnswerMoves) {
  int questions = 0;
  const auto search = [&](std::vector<float> first, const std::function<std::vector<float>(std::span<const float>)>& needed) {
    questions = 0;
    return fast::shortest_periods(std::move(first), [&](std::span<const float> asked) {
      ++questions;
      return needed(asked);
    });
  };
  // Paths between flip-flops need the same time at any clock. The second question confirms the first answer.
  const auto fixed = search({1, 1}, [](auto) { return std::vector<float>{300, 0.25F}; });
  EXPECT_FLOAT_EQ(fixed[0], 300);
  EXPECT_FLOAT_EQ(fixed[1], 0.25F);
  EXPECT_LE(questions, 2);
  // Two stages of 40 and 50 around a latch that is open during the second half. At a clock of T the first stage may
  // borrow from the second: 90 fits into T once 40 fits before the latch closes.
  const auto latch = [](std::span<const float> asked) {
    const float t = asked[0], borrowed = std::max(0.F, 40 - t / 2);
    return std::vector<float>{t * std::max(40 / t, (borrowed + 50) / (t / 2))};
  };
  for (const float first : {1.F, 60.F, 90.F, 400.F}) {
    EXPECT_NEAR(search({first}, latch)[0], 100, 0.3) << first;  // the second stage alone takes half a clock
    EXPECT_LE(questions, 12) << first;
  }
  const auto chain = [](std::span<const float> asked) {  // 60 and 30: the first stage has to borrow
    const float t = asked[0], borrowed = std::max(0.F, 60 - t / 2);
    return std::vector<float>{t * std::max(60 / t, (borrowed + 30) / (t / 2))};
  };
  for (const float first : {1.F, 60.F, 90.F, 400.F}) {
    EXPECT_NEAR(search({first}, chain)[0], 90, 0.3) << first;
  }
  // A clock that checks nothing has no answer and does not hold up the others.
  EXPECT_FLOAT_EQ(search({1, 1}, [](auto) { return std::vector<float>{0, 5}; })[0], 0);
}

TEST(Sdc, MaxDelayFormsThatAreNotModelledAreListed) {
  Exceptions d;
  const auto c = d.read(std::string(exception_clock) + R"(
set_max_delay 50 -from [get_ports in] -through [get_nets u.rstn]
set_max_delay 50 -rise_from [get_ports in]
set_max_delay 50 -from [get_pins ffq/CLK] -to [get_pins ff1/D]
set_max_delay 50 -from [get_ports nothere] -to [get_pins ff1/D]
set_max_delay 50
set_min_delay 5 -to [get_pins ff1/D]
)");
  EXPECT_TRUE(listed(c.unsupported, "set_max_delay -through")) << all(c.unsupported);
  EXPECT_TRUE(listed(c.unsupported, "set_max_delay -rise_from"));
  EXPECT_FALSE(listed(c.unsupported, "set_max_delay from a register"));
  EXPECT_TRUE(listed(c.unsupported, "nothere"));
  EXPECT_TRUE(listed(c.unsupported, "set_max_delay without -from or -to"));
  EXPECT_TRUE(listed(c.unsupported, "set_min_delay"));
  // Only ffq launched toward ff1 has the explicit maximum.
  ASSERT_EQ(c.endpoint_relations.size(), 1u);
  EXPECT_EQ(c.endpoint_relations.front().pin, d.pin("ff1", "D"));
  EXPECT_FLOAT_EQ(c.endpoint_relations.front().setup_ps, 50);
  EXPECT_EQ(c.groups, 2u);
}

// ---- driving cells and the fanout limit in the engine ----

TEST(Sdc, DrivingCellAddsItsLoadDependentDelay) {
  Design d;
  const auto clk = d.in("clk"), a = d.in("a");
  d.cell("INV", "i1");
  d.cell("FF", "ff");
  d.wire(clk, d.pin("ff", "CLK"));
  d.wire(a, d.pin("i1", "A"));
  d.wire(d.pin("i1", "Y"), d.pin("ff", "D"));
  d.netlist->finalize();
  const std::string text = "create_clock -name clk -period 1000 [get_ports clk]\nset_input_delay 100 -clock clk [get_ports a]\n";
  const auto c = d.read(text + "set_driving_cell -lib_cell BUF -pin Y [get_ports a]\n");
  EXPECT_TRUE(c.unsupported.empty()) << all(c.unsupported);
  fast::Engine engine(*d.netlist, c);
  engine.evaluate();
  // BUF: delay 20 (22) + 0.1 slew + 2 load, slew 5 (6) + 0.1 slew + 0.2 load; the port drives INV/A, 2 fF.
  EXPECT_NEAR(engine.arrival(a, 0, 0), 100 + 2 * 2, 1e-3);
  EXPECT_NEAR(engine.arrival(a, 0, 1), 100 + 2 * 2, 1e-3);
  EXPECT_NEAR(engine.slew(a, 0, 0), 5 + 0.2 * 2, 1e-3);
  EXPECT_NEAR(engine.slew(a, 0, 1), 6 + 0.2 * 2, 1e-3);
  fast::Engine ideal(*d.netlist, d.read(text));
  ideal.evaluate();
  EXPECT_LT(engine.slack(d.pin("ff", "D")), ideal.slack(d.pin("ff", "D")));

  // A larger inverter loads the port more: the edit moves the launch of the port with it.
  const auto before = engine.arrival(a, 0, 0);
  const auto mark = engine.mark();
  engine.resize_cell(d.cell_by["i1"], d.types.find("INV2"));
  engine.settle();
  EXPECT_NEAR(engine.arrival(a, 0, 0), 100 + 2 * 4, 1e-3);
  engine.rollback(mark);
  EXPECT_FLOAT_EQ(engine.arrival(a, 0, 0), before);
}

TEST(Sdc, FanoutLimitOfTheDesign) {
  Design d;
  const auto clk = d.in("clk"), a = d.in("a");
  for (const char* name : {"f1", "f2", "f3"}) {
    d.cell("FF", name);
    d.wire(clk, d.pin(name, "CLK"));
  }
  d.cell("BUF", "b");
  d.wire(a, d.pin("b", "A"));
  for (const char* name : {"f1", "f2", "f3"}) {
    d.wire(d.pin("b", "Y"), d.pin(name, "D"));
  }
  d.netlist->finalize();
  const std::string text = "create_clock -name clk -period 1000 [get_ports clk]\n";
  fast::Engine within(*d.netlist, d.read(text + "set_max_fanout 3 [current_design]\n"));
  within.evaluate();
  EXPECT_EQ(within.report().fanout_violations, 0u);
  fast::Engine over(*d.netlist, d.read(text + "set_max_fanout 2 [current_design]\n"));
  over.evaluate();
  // The buffer drives three pins against a limit of two; the clock network is not counted.
  EXPECT_EQ(over.report().fanout_violations, 1u);
  ASSERT_EQ(over.electrical_pins().size(), 1u);
  EXPECT_EQ(over.electrical_pins()[0].pin, d.pin("b", "Y"));
  EXPECT_NEAR(over.electrical_pins()[0].excess, 0.5, 1e-6);
  EXPECT_EQ(over.pin_electrical(d.pin("b", "Y")).count, 1);
}
