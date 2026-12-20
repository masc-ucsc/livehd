// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backseed.hpp"

#include <array>
#include <format>

#include "gtest/gtest.h"
#include "pass/tmap/test_library.hpp"
#include "truth.hpp"

namespace livehd::bsyn {
namespace {
using synth::Lnet;

TEST(Backseed, LateSelectSharesBothCofactorsAcrossInvertedOutputs) {
  Lnet net;
  auto value = net.add_input("late");
  for (int i = 0; i < 5; ++i) {
    const auto side = net.add_input(std::format("x{}", i));
    value = net.add_lut({value, side}, i % 2 ? Lnet::kOr2 : Lnet::kAnd2);
  }
  net.add_output(value, "y");
  net.add_output(net.add_lut({value}, Lnet::kNot), "yn");
  usyn::Budget work{usyn::unlimited_work};
  std::string why;
  const std::array<uint32_t, 6> late{20};
  auto seed = build_backseed(net, {}, true, "balanced", work, why, usyn::Chain_prefix::ripple, late, false, true);
  ASSERT_TRUE(seed) << why;
  const auto& logic = seed->region.logic;
  ASSERT_EQ(logic.outputs.size(), 2u);
  EXPECT_EQ(logic.outputs[0].signal, ~logic.outputs[1].signal);
  EXPECT_EQ(logic.graph.node(logic.inputs.front().id).level, 20u);
  EXPECT_LE(logic.graph.node(logic.outputs[0].signal.id).level, 22u);
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  auto mapped = map(seed->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
}

TEST(Backseed, CompactReductions) {
  for (auto op : {Lnet::kXor2, Lnet::kAnd2}) {
    Lnet net;
    auto a = net.add_input("a");
    auto b = net.add_input("b");
    auto c = net.add_input("c");
    auto d = net.add_input("d");
    auto ab = net.add_lut({a, b}, op);
    auto bc = net.add_lut({b, c}, op);
    auto cd = net.add_lut({c, d}, op);
    auto abc = net.add_lut({a, bc}, op);
    auto abcd = net.add_lut({ab, cd}, op);
    net.add_output(abcd, "full");
    net.add_output(net.add_lut({abc}, Lnet::kNot), "complement");
    net.add_output(ab, "short");
    auto lib = tmap::test::library_of(tmap::test::rich_library());
    usyn::Budget work{usyn::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, true, "balanced", work, why, usyn::Chain_prefix::ripple, {}, true);
    ASSERT_TRUE(seed) << why;
    EXPECT_EQ(seed->subject.nodes.size(), 8u);  // constant, four inputs, three shared gates
    auto mapped = map(seed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
}

TEST(Backseed, CompactEnabledUpdates) {
  for (bool invert : {false, true}) {
    Lnet net;
    const auto en = net.add_input("en");
    const auto set = net.add_input("set");
    const auto clear = net.add_input("clear");
    const auto mask = net.add_input("mask");
    const auto q0 = net.add_input("q0");
    const auto q1 = net.add_input("q1");
    const auto select = invert ? net.add_lut({en}, Lnet::kNot) : en;
    for (auto q : {q0, q1}) {
      const auto raised = net.add_lut({q, set}, Lnet::kOr2);
      const auto data = net.add_lut({raised, net.add_lut({clear}, Lnet::kNot)}, Lnet::kAnd2);
      const auto write = net.add_lut({select, data}, Lnet::kAnd2);
      const auto hold = net.add_lut({net.add_lut({select}, Lnet::kNot), q}, Lnet::kAnd2);
      const auto update = net.add_lut({write, hold}, Lnet::kOr2);
      net.add_output(q == q0 ? update : net.add_lut({mask, update}, ~Lnet::kAnd2), q == q0 ? "direct" : "masked");
    }
    usyn::Budget work{usyn::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, true, "balanced", work, why, usyn::Chain_prefix::ripple, {}, true);
    ASSERT_TRUE(seed) << why;
    // Six inputs, constant, two shared enabled controls, two gates per update and one mask.
    EXPECT_LE(seed->subject.nodes.size(), 14u);
    const std::vector<uint64_t> inputs{tmap::kVar[0], tmap::kVar[1], tmap::kVar[2], tmap::kVar[3], tmap::kVar[4], tmap::kVar[5]};
    const auto enabled = invert ? ~inputs[0] : inputs[0];
    auto expected = [&](uint64_t q) { return (enabled & ((q | inputs[1]) & ~inputs[2])) | (~enabled & q); };
    EXPECT_EQ(tmap::test::simulate(seed->subject, inputs), (std::vector<uint64_t>{expected(inputs[4]), ~(inputs[3] & expected(inputs[5]))}));
  }
}

TEST(Backseed, SharedMaskedSelect) {
  Lnet net;
  const auto enable = net.add_input("enable");
  const auto s = net.add_input("s");
  const auto ns = net.add_lut({s}, Lnet::kNot);
  for (int i = 0; i < 4; ++i) {
    const auto a = net.add_input("a" + std::to_string(i));
    const auto b = net.add_input("b" + std::to_string(i));
    const auto left = net.add_lut({s, a}, Lnet::kAnd2);
    const auto right = net.add_lut({ns, b}, Lnet::kAnd2);
    const auto selected = net.add_lut({left, right}, Lnet::kOr2);
    const auto y = net.add_lut({enable, selected}, Lnet::kAnd2);
    net.add_output(y, "y" + std::to_string(i));
  }
  usyn::Budget work{usyn::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "balanced", work, why, usyn::Chain_prefix::ripple, {}, true);
  ASSERT_TRUE(seed) << why;
  // Constant, ten pins, two decoded selects and three gates per lane.
  EXPECT_LE(seed->subject.nodes.size(), 25u);
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  auto mapped = map(seed->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
}

TEST(Backseed, CompactOverlappingMasks) {
  Lnet net;
  std::vector<synth::Lid> pins;
  for (int i = 0; i < 8; ++i) {
    pins.push_back(net.add_input(std::to_string(i)));
  }
  // The first four inputs are common, but no reduction contains another.
  auto mask = [&](std::initializer_list<int> order) {
    auto v = pins[*order.begin()];
    for (auto i = order.begin() + 1; i != order.end(); ++i) {
      v = net.add_lut({v, pins[*i]}, Lnet::kAnd2);
    }
    return v;
  };
  net.add_output(mask({4, 0, 1, 5, 2, 3}), "left");
  net.add_output(mask({5, 2, 3, 6, 0, 1}), "middle");
  net.add_output(net.add_lut({mask({6, 3, 1, 7, 0, 2})}, Lnet::kNot), "right");
  usyn::Budget work{usyn::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "balanced", work, why, usyn::Chain_prefix::ripple, {}, true);
  ASSERT_TRUE(seed) << why;
  // Constant, eight inputs, three common ANDs and two ANDs per output.
  EXPECT_LE(seed->subject.nodes.size(), 18u);
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  auto mapped = map(seed->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
}

TEST(Backseed, BalanceAfterExpansionPreservesArrivalAndOriginalSeed) {
  Lnet net;
  auto x = net.add_input("late");
  for (unsigned i = 0; i < 7; ++i) {
    const auto y = net.add_input(std::format("y{}", i));
    x = net.add_lut({x, y}, i == 0 ? Lnet::kXor2 : Lnet::kAnd2);
  }
  net.add_output(x, "z");
  usyn::Budget work{usyn::unlimited_work};
  const std::array<uint32_t, 8> late{10};
  std::string why;
  auto seed = build_backseed(net, {}, true, "raw", work, why, usyn::Chain_prefix::ripple, late);
  ASSERT_TRUE(seed) << why;
  const auto old = seed->subject.nodes.size();
  usyn::Budget none{0};
  EXPECT_FALSE(optimize_aig(*seed, none, why));
  auto aig = optimize_aig(*seed, work, why);
  ASSERT_TRUE(aig) << why;
  EXPECT_EQ(seed->subject.nodes.size(), old);
  const auto& logic = aig->region.logic;
  EXPECT_EQ(logic.graph.node(logic.inputs.front().id).level, 10u);
  EXPECT_LE(logic.graph.node(logic.outputs.front().signal.id).level, 13u);
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  for (const auto* candidate : {seed.get(), aig.get()}) {
    auto mapped = map(candidate->subject, lib, {});
    ASSERT_TRUE(mapped.ok);
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
}

TEST(Backseed, MixedBalancesTheReductionAndKeepsTheParity) {
  Lnet net;
  const auto a = net.add_input("a");
  const auto b = net.add_input("b");
  auto x = a;
  for (unsigned i = 0; i < 7; ++i) {
    x = net.add_lut({x, net.add_input(std::format("y{}", i))}, Lnet::kAnd2);
  }
  net.add_output(net.add_lut({a, b}, Lnet::kXor2), "parity");
  net.add_output(net.add_lut({x}, Lnet::kNot), "complement");
  net.add_output(Lnet::kConst0, "zero");
  usyn::Budget work{usyn::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "raw", work, why);
  ASSERT_TRUE(seed) << why;
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  for (double target : {0., 1000.}) {
    auto mixed = optimize_aig(*seed, work, why, target);
    ASSERT_TRUE(mixed) << why;
    EXPECT_EQ(mixed->aig_roots, 1u);
    const auto& logic = mixed->region.logic;
    EXPECT_EQ(logic.graph.node(logic.outputs[0].signal.id).kind, usyn::Xag::Kind::xor_gate);
    EXPECT_LE(logic.graph.node(logic.outputs[1].signal.id).level, 3u);
    auto mapped = map(mixed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
    mixed->cover = mapped.roots;
    EXPECT_TRUE(mixed->bind_cover(mapped.netlist, lib));
  }
}

TEST(Backseed, MixedSkipsParityExpansion) {
  Lnet net;
  const auto a = net.add_input("a");
  const auto b = net.add_input("b");
  net.add_output(net.add_lut({a, b}, Lnet::kXor2), "parity");
  usyn::Budget work{usyn::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "raw", work, why);
  ASSERT_TRUE(seed) << why;
  EXPECT_FALSE(optimize_aig(*seed, work, why, 0.));
  EXPECT_TRUE(why.empty());
  EXPECT_TRUE(optimize_aig(*seed, work, why));
}

TEST(Backseed, CompleteBoundary) {
  Lnet net;
  auto a = net.add_input("a");
  auto b = net.add_input("b");
  net.add_input("unused");
  auto k = net.add_latch("qn", '1');
  auto j = net.add_latch("q", '0');
  auto x = net.add_lut({a, net.latch(k).q}, Lnet::kXor2);
  auto y = net.add_lut({b, net.latch(j).q}, Lnet::kAnd2);
  auto nx = net.add_lut({x}, Lnet::kNot);
  net.set_latch_input(k, nx);
  net.set_latch_input(j, y);
  net.add_output(x, "x");
  net.add_output(nx, "nx");
  net.add_output(Lnet::kConst0, "zero");
  net.add_output(y, "reset");
  synth::Source_state_table table;
  for (unsigned i = 0; i < 3; ++i) {
    synth::Source_state s;
    s.node = 42 + i;
    s.role = synth::State_role::register_candidate;
    s.bits = s.stages = 1;
    s.translated_bits = i < 2;
    s.neg_clock = i == 0;
    s.async_reset = true;
    s.clock.node = 99;
    s.clock.bits = 1;
    s.clock.present = true;
    table.sources.push_back(s);
  }
  table.bits.push_back({
      1, 0, 0, j, "b", {net.latch(j).q, false},
           {             y, false}
  });
  table.bits.push_back({
      0, 0, 0, k, "a", {net.latch(k).q, false},
           {            nx,  true}
  });
  for (bool native : {true, false}) {
    auto lib = tmap::test::library_of(native ? tmap::test::rich_library() : tmap::test::nand_library());
    for (const auto mode : {"native", "raw", "balanced", "clean", "no_mux", "no_resub"}) {
      usyn::Budget work{usyn::unlimited_work};
      std::string why;
      auto seed = build_backseed(net, table, native, mode, work, why);
      ASSERT_TRUE(seed) << mode << " " << why;
      const auto& r = seed->region;
      ASSERT_EQ(r.source.sources.size(), 3u);
      EXPECT_TRUE(r.source.sources[0].async_reset);
      EXPECT_EQ(r.state_bits, (std::vector<uint32_t>{1, 0}));
      EXPECT_NE(r.domains[0], r.domains[1]);
      EXPECT_EQ(r.logic.state[0].init, '1');
      EXPECT_EQ(r.logic.state[1].init, '0');
      EXPECT_EQ(seed->literal(r.logic.state[0].d), seed->subject.outputs[0]);
      const std::vector<uint64_t> inputs{tmap::kVar[0], tmap::kVar[1], tmap::kVar[2], tmap::kVar[3], tmap::kVar[4]};
      const uint64_t u = tmap::kVar[0] ^ tmap::kVar[3], v = tmap::kVar[1] & tmap::kVar[4];
      const std::vector<uint64_t> expected{u, ~u, 0, v, ~u, v};
      EXPECT_EQ(tmap::test::simulate(seed->subject, inputs), expected);
      if (std::string_view(mode) == "balanced" || std::string_view(mode) == "clean") {
        auto aig = optimize_aig(*seed, work, why);
        ASSERT_TRUE(aig) << why;
        for (const auto& node : aig->subject.nodes) {
          EXPECT_NE(node.kind, tmap::Subject::Kind::xor2);
        }
        EXPECT_EQ(tmap::test::simulate(aig->subject, inputs), expected);
        auto trial = map(aig->subject, lib, {});
        ASSERT_TRUE(trial.ok) << trial.reason;
        EXPECT_EQ(prove_backseed(net, trial.netlist, lib.cells()), Seed_proof::proven);
        aig->cover = trial.roots;
        EXPECT_TRUE(aig->bind_cover(trial.netlist, lib));
      }
      auto mapped = map(seed->subject, lib, {});
      ASSERT_TRUE(mapped.ok) << mapped.reason;
      EXPECT_EQ(tmap::test::simulate(mapped.netlist, lib.cells(), inputs), expected);
      seed->cover = mapped.roots;
      if (std::string_view(mode) == "native" && !seed->cover.empty()) {
        // Inner peephole gates need a reconstructed function.
        seed->cover.front() = tmap::Map_result::kNoRoot;
      }
      EXPECT_TRUE(seed->bind_cover(mapped.netlist, lib));
      for (uint32_t n = 0; n < seed->subject.nodes.size(); ++n) {
        for (unsigned t = 0; t < 2; ++t) {
          EXPECT_EQ(seed->literal(seed->signal(2 * n + t)), 2 * n + t);
        }
      }
      EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
      std::swap(mapped.netlist.outputs[0], mapped.netlist.outputs[1]);
      EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::different);
    }
  }
  std::string why;
  usyn::Budget none{0}, work{usyn::unlimited_work};
  EXPECT_FALSE(build_backseed(net, table, true, "balanced", none, why));
  EXPECT_FALSE(usyn::import_semantic_region(net, table, synth::State_target::cmos, work).region);
  table.bits[1].latch = j;
  EXPECT_FALSE(build_backseed(net, table, true, "balanced", work, why));
}

// Every stage of a priority chain is read, so every stage is a boundary of the balance and the last one keeps
// the length of the chain. A short chain gets no prefix network and no gate is copied to shorten it.
// An eight-input AND balances to three levels. When one input arrives four levels late, the balance reads it last, so the
// late path crosses one gate and not three, and the function is the same.
TEST(Backseed, LateInputIsReadNearTheOutput) {
  Lnet net;
  auto root = net.add_input("i0");
  for (int i = 1; i < 8; ++i) {
    root = net.add_lut({root, net.add_input("i" + std::to_string(i))}, Lnet::kAnd2);
  }
  net.add_output(root, "y");
  const auto gates_behind = [&](std::span<const uint32_t> late) {
    usyn::Budget work{usyn::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, false, "balanced", work, why, usyn::Chain_prefix::ripple, late);
    EXPECT_TRUE(seed) << why;
    const auto& subject = seed->subject;
    std::vector<int> gates(subject.nodes.size(), -1);  // gates between input 0 and a node, -1 when it is not behind it
    gates[subject.sources[0]] = 0;
    for (uint32_t n = 0; n < subject.nodes.size(); ++n) {
      if (subject.nodes[n].kind != tmap::Subject::Kind::and2) {
        continue;
      }
      for (const auto in : subject.nodes[n].in) {
        if (const auto from = gates[in / 2]; in / 2 < n && from >= 0) {
          gates[n] = std::max(gates[n], from + 1);
        }
      }
    }
    return gates[subject.outputs[0] / 2];
  };
  EXPECT_EQ(gates_behind({}), 3);
  const std::vector<uint32_t> late{4, 0, 0, 0, 0, 0, 0, 0};
  EXPECT_EQ(gates_behind(late), 1);
}

TEST(Backseed, ShortSharedChainKeepsItsGates) {
  Lnet net;
  std::vector<synth::Lid> in;
  for (unsigned i = 0; i < 6; ++i) {
    in.push_back(net.add_input("a" + std::to_string(i)));
  }
  std::vector<synth::Lid> stage{in[0]};
  for (unsigned i = 1; i < 5; ++i) {
    stage.push_back(net.add_lut({stage.back(), in[i]}, Lnet::kAnd2));
  }
  net.add_output(stage.back(), "last");
  for (unsigned i = 1; i < 4; ++i) {
    net.add_output(net.add_lut({stage[i], in[5]}, Lnet::kXor2), "read" + std::to_string(i));
  }
  const synth::Source_state_table table;
  // Gates between the sources and the first output.
  const auto depth = [](const tmap::Subject& g) {
    std::vector<unsigned> level(g.nodes.size());
    for (uint32_t n = 0; n < g.nodes.size(); ++n) {
      if (g.nodes[n].kind == tmap::Subject::Kind::and2 || g.nodes[n].kind == tmap::Subject::Kind::xor2) {
        level[n] = 1 + std::max(level[g.nodes[n].in[0] / 2], level[g.nodes[n].in[1] / 2]);
      }
    }
    return level[g.outputs.front() / 2];
  };
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  for (const auto chains : {usyn::Chain_prefix::ripple, usyn::Chain_prefix::brent}) {
    usyn::Budget work{usyn::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, table, true, "balanced", work, why, chains);
    ASSERT_TRUE(seed) << why;
    auto mapped = map(seed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
    EXPECT_EQ(seed->chains, 0u);
    EXPECT_EQ(depth(seed->subject), 4u);
    EXPECT_EQ(std::ranges::count(seed->subject.nodes, tmap::Subject::Kind::and2, &tmap::Subject::Node::kind), 4);
  }
}

// A long chain read at every stage is a prefix computation: one network serves all its stages, in a logarithmic
// number of levels and about two gates per stage, where the chain as written needs one level per stage.
TEST(Backseed, PrefixNetworkServesAChainReadAtEveryStage) {
  Lnet net;
  std::vector<synth::Lid> in;
  for (unsigned i = 0; i < 17; ++i) {
    in.push_back(net.add_input("a" + std::to_string(i)));
  }
  std::vector<synth::Lid> stage{in[0]};
  for (unsigned i = 1; i < 16; ++i) {
    stage.push_back(net.add_lut({stage.back(), in[i]}, Lnet::kAnd2));
  }
  net.add_output(stage.back(), "last");
  for (unsigned i = 1; i < 15; ++i) {
    net.add_output(net.add_lut({stage[i], in[16]}, Lnet::kXor2), "read" + std::to_string(i));
  }
  const synth::Source_state_table table;
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  for (const auto chains : {usyn::Chain_prefix::ripple, usyn::Chain_prefix::brent, usyn::Chain_prefix::sklansky, usyn::Chain_prefix::kogge}) {
    usyn::Budget work{usyn::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, table, true, "balanced", work, why, chains);
    ASSERT_TRUE(seed) << why;
    const auto& g = seed->subject;
    std::vector<unsigned> level(g.nodes.size());
    unsigned ands = 0;
    for (uint32_t n = 0; n < g.nodes.size(); ++n) {
      if (g.nodes[n].kind == tmap::Subject::Kind::and2 || g.nodes[n].kind == tmap::Subject::Kind::xor2) {
        level[n] = 1 + std::max(level[g.nodes[n].in[0] / 2], level[g.nodes[n].in[1] / 2]);
        ands += g.nodes[n].kind == tmap::Subject::Kind::and2;
      }
    }
    const auto depth = level[g.outputs.front() / 2];
    if (chains == usyn::Chain_prefix::ripple) {
      EXPECT_EQ(seed->chains, 0u);
      EXPECT_EQ(depth, 15u);
      EXPECT_EQ(ands, 15u);
    } else {
      EXPECT_EQ(seed->chains, 1u);
      EXPECT_GT(seed->chain_taps, 4u);
      EXPECT_LE(depth, chains == usyn::Chain_prefix::brent ? 7u : 5u);  // the first stage is a gate of its own
      EXPECT_LE(ands, chains == usyn::Chain_prefix::kogge ? 64u : 32u);
    }
    auto mapped = map(seed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
}
}  // namespace
}  // namespace livehd::bsyn
