// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sizer.hpp"

#include <string>

#include "gtest/gtest.h"
#include "mapper.hpp"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {

using Cells = synth::Cell_netlist;

struct Builder {
  const Match_library& lib;
  Cells                net;

  [[nodiscard]] uint32_t type(const std::string& name) const {
    for (uint32_t id = 0; id < lib.size(); ++id) {
      if (lib.gate(id).name == name) {
        return id;
      }
    }
    throw std::runtime_error("no cell " + name);
  }
  uint32_t source() {
    const auto id = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Cells::Kind::source, static_cast<uint32_t>(net.sources.size())});
    net.sources.push_back(id);
    return id;
  }
  uint32_t cell(const std::string& name, std::vector<uint32_t> fanins) {
    const auto id = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Cells::Kind::cell, static_cast<uint32_t>(net.cells.size())});
    net.cells.push_back({type(name), std::move(fanins), id});
    return id;
  }
  [[nodiscard]] std::string name(uint32_t cell) const { return lib.gate(net.cells[cell].type).name; }
};

// source -> three inverters of one size -> an output loaded with 40 fF.
Builder chain(const Match_library& lib, const std::string& inverter) {
  Builder b{lib, {}};
  auto    s = b.source();
  for (int i = 0; i < 3; ++i) {
    s = b.cell(inverter, {s});
  }
  b.net.outputs.push_back(s);
  return b;
}

double delay_of(const Builder& b, const Size_options& options) {
  return time_netlist(b.net, b.lib, options.arrival, options.output_load_ff).delay;
}

TEST(Sizer, ListsTheDriveStrengthsOfAFunctionSmallestFirst) {
  const auto lib = test::timed_library_of(test::sized_library());
  Builder    b{lib, {}};
  const auto sizes = lib.sizes(b.type("INVx2"));
  ASSERT_EQ(sizes.size(), 3U);
  EXPECT_EQ(lib.gate(sizes[0]).name, "INVx1");
  EXPECT_EQ(lib.gate(sizes[2]).name, "INVx4");
  EXPECT_EQ(lib.sizes(b.type("NAND2x1")).size(), 2U);
  EXPECT_EQ(lib.sizes(b.type("BUFx1")).size(), 1U);
}

TEST(Sizer, ACellWithNegativeSlackGrowsWhileThatHelps) {
  const auto   lib = test::timed_library_of(test::sized_library());
  auto         b   = chain(lib, "INVx1");
  Size_options options;
  options.target         = 1;  // out of reach: every sweep has work
  options.output_load_ff = {40};
  const auto before      = delay_of(b, options);
  const auto reference   = b.net;
  const auto stats       = size_netlist(b.net, lib, options);
  EXPECT_GT(stats.upsized, 0U);
  EXPECT_GT(stats.area_delta, 0.0);
  EXPECT_EQ(b.name(2), "INVx4") << "the cell on the 40 fF output gains most";
  EXPECT_LT(delay_of(b, options), before - 50);
  EXPECT_EQ(test::simulate(b.net, lib.cells(), {0xF0F0F0F0F0F0F0F0ULL}),
            test::simulate(reference, lib.cells(), {0xF0F0F0F0F0F0F0F0ULL}));
  ASSERT_EQ(b.net.cells.size(), reference.cells.size());
  for (size_t c = 0; c < b.net.cells.size(); ++c) {
    EXPECT_EQ(b.net.cells[c].fanins, reference.cells[c].fanins);
  }
}

TEST(Sizer, WithoutATargetTheNetlistKeepsItsSizes) {
  const auto   lib = test::timed_library_of(test::sized_library());
  auto         b   = chain(lib, "INVx1");
  Size_options options;
  options.output_load_ff = {40};
  const auto stats       = size_netlist(b.net, lib, options);
  EXPECT_EQ(stats.upsized + stats.downsized + stats.swapped, 0U);
}

TEST(Sizer, AreaComesBackWhereTheTargetIsStillMet) {
  const auto   lib = test::timed_library_of(test::sized_library());
  auto         b   = chain(lib, "INVx4");
  Size_options options;
  options.target         = 10000;
  options.output_load_ff = {40};
  const auto stats       = size_netlist(b.net, lib, options);
  EXPECT_EQ(stats.upsized, 0U);
  EXPECT_EQ(stats.downsized, 6U);  // two steps for each of the three
  EXPECT_DOUBLE_EQ(stats.area_delta, -9.0);
  for (uint32_t c = 0; c < 3; ++c) {
    EXPECT_EQ(b.name(c), "INVx1");
  }
}

TEST(Sizer, AreaSweepsDoNotBreakATargetThatIsMet) {
  const auto   lib = test::timed_library_of(test::sized_library());
  auto         b   = chain(lib, "INVx4");
  Size_options options;
  options.output_load_ff = {40};
  const auto fast        = delay_of(b, options);
  options.target         = fast + 30;  // room for some of the area, not for all of it
  const auto stats       = size_netlist(b.net, lib, options);
  EXPECT_GT(stats.downsized, 0U);
  EXPECT_LE(delay_of(b, options), options.target + 1e-3);
  EXPECT_NE(b.name(2), "INVx1");
}

TEST(Sizer, TheLatestInputMovesToTheFasterPin) {
  const auto lib = test::timed_library_of(test::sized_library());
  Builder    b{lib, {}};
  const auto early = b.source(), other = b.source();
  const auto late = b.cell("INVx1", {b.cell("INVx1", {other})});
  b.net.outputs.push_back(b.cell("NAND2x1", {early, late}));  // the late input on B, the slow pin
  Size_options options;
  options.target         = 1;
  options.delay_sweeps   = 1;
  options.output_load_ff = {1};
  const auto reference   = b.net;
  const auto before      = delay_of(b, options);
  const auto stats       = size_netlist(b.net, lib, options);
  EXPECT_EQ(stats.swapped, 1U);
  EXPECT_EQ(b.net.cells[2].fanins, (std::vector<uint32_t>{late, early}));
  EXPECT_LT(delay_of(b, options), before - 15);
  const std::vector<uint64_t> in{kVar[0], kVar[1]};
  EXPECT_EQ(test::simulate(b.net, lib.cells(), in), test::simulate(reference, lib.cells(), in));
}

TEST(Sizer, ALargerPinIsChargedToTheNetThatDrivesIt) {
  // One weak inverter drives eight NAND2 that each drive a light output: growing them would slow the net they share
  // by more than it speeds them up.
  const auto lib = test::timed_library_of(test::sized_library());
  Builder    b{lib, {}};
  const auto shared = b.cell("INVx1", {b.source()});
  const auto side   = b.source();
  for (int i = 0; i < 8; ++i) {
    b.net.outputs.push_back(b.cell("NAND2x1", {shared, side}));
  }
  Size_options options;
  options.target = 1;
  options.output_load_ff.assign(8, 1.0);
  const auto before = delay_of(b, options);
  size_netlist(b.net, lib, options);
  for (uint32_t c = 1; c <= 8; ++c) {
    EXPECT_EQ(b.name(c), "NAND2x1");
  }
  EXPECT_LE(delay_of(b, options), before + 1e-3);
}

TEST(Sizer, AnUntimedLibraryAndARefusalChangeNothing) {
  {
    const auto lib = test::library_of(test::rich_library());
    Builder    b{lib, {}};
    b.net.outputs.push_back(b.cell("NAND2", {b.source(), b.source()}));
    Size_options options;
    options.target   = 0.5;
    const auto stats = size_netlist(b.net, lib, options);
    EXPECT_EQ(stats.upsized + stats.downsized + stats.swapped, 0U);
    EXPECT_EQ(b.name(0), "NAND2");
  }
  const auto lib = test::timed_library_of(test::sized_library());
  Builder    b{lib, {}};
  auto       s = b.source();
  for (int i = 0; i < 5000; ++i) {
    s = b.cell("INVx1", {s});
  }
  b.net.outputs.push_back(s);
  Size_options options;
  options.target = 1;
  options.admit  = [] { return false; };
  EXPECT_TRUE(size_netlist(b.net, lib, options).refused);
}

TEST(Sizer, TheMapperSizesItsCoverAgainstTheTarget) {
  const auto            lib = test::timed_library_of(test::sized_library());
  Subject               g;
  std::vector<uint32_t> in;
  for (int i = 0; i < 6; ++i) {
    in.push_back(g.add_source());
  }
  auto all = in[0];
  for (int i = 1; i < 6; ++i) {
    all = g.add_and(all, in[i]);
  }
  for (int i = 0; i < 12; ++i) {  // twelve readers of one late net
    g.outputs.push_back(g.add_and(all, in[static_cast<size_t>(i % 6)]) ^ static_cast<uint32_t>(i & 1));
  }
  Map_options options;
  options.target   = 1;
  const auto plain = map(g, lib, options);
  options.size     = true;
  const auto sized = map(g, lib, options);
  ASSERT_TRUE(plain.ok && sized.ok);
  EXPECT_GT(sized.stats.upsized, 0U);
  EXPECT_LT(sized.stats.delay, plain.stats.delay);
  EXPECT_GT(sized.stats.area, plain.stats.area);
  std::vector<uint64_t> values;
  for (unsigned i = 0; i < 6; ++i) {
    values.push_back(kVar[i]);
  }
  EXPECT_EQ(test::simulate(sized.netlist, lib.cells(), values), test::simulate(g, values));
}

TEST(Sizer, AMeasuredWireLoadsTheCellThatDrivesIt) {
  const auto   lib = test::timed_library_of(test::sized_library());
  Size_options options;
  options.target         = 60;
  options.output_load_ff = {1};
  auto plain             = chain(lib, "INVx1");
  EXPECT_EQ(size_netlist(plain.net, lib, options).upsized, 0U);  // it meets the target with no wire
  // 10 fF of wire behind the second inverter, as a placement measured it.
  options.wire_ff  = {0, 10, 0};
  auto       wired = chain(lib, "INVx1");
  const auto timed
      = [&](const Builder& b) { return time_netlist(b.net, lib, {}, options.output_load_ff, {}, options.wire_ff).delay; };
  const auto before = timed(wired);
  EXPECT_GT(before, delay_of(plain, options) + 30);  // 4 ps per fF on an INVx1
  EXPECT_GT(size_netlist(wired.net, lib, options).upsized, 0U);
  EXPECT_NE(wired.name(1), "INVx1");
  EXPECT_LT(timed(wired), before);
}

TEST(Sizer, TheMapperLoadsARootWithItsMeasuredWire) {
  const auto            lib = test::timed_library_of(test::sized_library());
  Subject               g;
  std::vector<uint32_t> in;
  for (int i = 0; i < 4; ++i) {
    in.push_back(g.add_source());
  }
  g.outputs.push_back(g.add_and(g.add_and(in[0], in[1]), g.add_and(in[2], in[3])));
  Map_options options;
  options.size     = true;
  const auto plain = map(g, lib, options);
  ASSERT_TRUE(plain.ok);
  EXPECT_EQ(plain.stats.wired, 0U);
  options.target = plain.stats.delay;  // what the cover reaches with no wire
  options.wire_ff.assign(2 * g.nodes.size(), 0.0F);
  uint32_t rooted = 0;
  for (const auto root : plain.roots) {
    if (root != Map_result::kNoRoot) {
      options.wire_ff[root] = 20;
      ++rooted;
    }
  }
  const auto wired = map(g, lib, options);
  ASSERT_TRUE(wired.ok);
  EXPECT_EQ(wired.roots, plain.roots);  // the cover does not read the wire
  EXPECT_EQ(wired.stats.wired, rooted);
  EXPECT_GT(wired.stats.upsized, 0U);  // the sizing does
  EXPECT_GT(wired.stats.delay, plain.stats.delay);
  std::vector<uint64_t> values;
  for (unsigned i = 0; i < 4; ++i) {
    values.push_back(kVar[i]);
  }
  EXPECT_EQ(test::simulate(wired.netlist, lib.cells(), values), test::simulate(g, values));
}

}  // namespace
}  // namespace livehd::tmap
