// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backseed.hpp"

#include <array>
#include <format>
#include <random>

#include "and_rewrite.hpp"
#include "backchoice.hpp"
#include "gtest/gtest.h"
#include "pass/tmap/test_library.hpp"
#include "truth.hpp"

namespace livehd::bsyn {
namespace {
using synth::Lnet;

xag::Residual_result rewrite(const xag::Xag& graph, std::span<const xag::Xsignal> outputs, xag::Budget& work) {
  return xag::rewrite_ands(graph, outputs, {}, work);
}

TEST(Backseed, LateSelectSharesBothCofactorsAcrossInvertedOutputs) {
  Lnet net;
  auto value = net.add_input("late");
  for (int i = 0; i < 5; ++i) {
    const auto side = net.add_input(std::format("x{}", i));
    value = net.add_lut({value, side}, i % 2 ? Lnet::kOr2 : Lnet::kAnd2);
  }
  net.add_output(value, "y");
  net.add_output(net.add_lut({value}, Lnet::kNot), "yn");
  xag::Budget work{xag::unlimited_work};
  std::string why;
  const std::array<uint32_t, 6> late{20};
  auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, late, false, true);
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
    xag::Budget work{xag::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, {}, true);
    ASSERT_TRUE(seed) << why;
    EXPECT_EQ(seed->subject.nodes.size(), 8u);  // constant, four inputs, three shared gates
    auto mapped = map(seed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
}

TEST(Backseed, WordParitiesShareNestedReductions) {
  Lnet net;
  const auto a = net.add_input("a"), b = net.add_input("b"), c = net.add_input("c"), d = net.add_input("d");
  // The three parities have no common subexpression as written.
  const auto parity = [&](auto x, auto y) { return net.add_lut({x, y}, Lnet::kXor2); };
  net.add_output(parity(a, b), "ab");
  net.add_output(net.add_lut({parity(a, parity(b, c))}, Lnet::kNot), "nabc");
  net.add_output(parity(parity(a, c), parity(b, d)), "abcd");
  xag::Budget work{xag::unlimited_work};
  std::string why;
  const auto word = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::brent, {}, false, false, true);
  ASSERT_TRUE(word) << why;
  EXPECT_EQ(word->subject.nodes.size(), 8u);
  const auto lib = tmap::test::library_of(tmap::test::rich_library());
  const auto mapped = map(word->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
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
    xag::Budget work{xag::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, {}, true);
    ASSERT_TRUE(seed) << why;
    // Six inputs, constant, two shared enabled controls, two gates per update and one mask.
    EXPECT_LE(seed->subject.nodes.size(), 14u);
    const std::vector<uint64_t> inputs{tmap::kVar[0], tmap::kVar[1], tmap::kVar[2], tmap::kVar[3], tmap::kVar[4], tmap::kVar[5]};
    const auto enabled = invert ? ~inputs[0] : inputs[0];
    auto expected = [&](uint64_t q) { return (enabled & ((q | inputs[1]) & ~inputs[2])) | (~enabled & q); };
    EXPECT_EQ(tmap::test::simulate(seed->subject, inputs), (std::vector<uint64_t>{expected(inputs[4]), ~(inputs[3] & expected(inputs[5]))}));
  }
}

// Bit i of a priority chain with two orders: the masked and the plain requests are summed behind one select.
TEST(Backseed, AWordFormSavesGatesAndKeepsItsFunctions) {
  Lnet net;
  std::vector<uint32_t> request, mask;
  for (int i = 0; i < 6; ++i) {
    request.push_back(net.add_input("r" + std::to_string(i)));
    mask.push_back(net.add_input("m" + std::to_string(i)));
  }
  for (int i = 1; i < 6; ++i) {
    uint32_t any = Lnet::kNone;
    for (int k = 0; k < i; ++k) {
      const auto j = i % 2 ? k : i - 1 - k;
      const auto blocked = net.add_lut({mask[j], net.add_lut({mask[i]}, Lnet::kNot)}, Lnet::kAnd2);
      const auto term = net.add_lut({request[j], net.add_lut({blocked}, Lnet::kNot)}, Lnet::kAnd2);
      any = any == Lnet::kNone ? term : net.add_lut({any, term}, Lnet::kOr2);
    }
    net.add_output(any, "y" + std::to_string(i));
  }
  xag::Budget work{xag::unlimited_work};
  std::string why;
  const auto plain = build_backseed(net, {}, true, "balanced", work, why);
  ASSERT_TRUE(plain) << why;
  EXPECT_GT(plain->word_saved, 0U);
  const auto word = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, {}, false, false, true);
  ASSERT_TRUE(word) << why;
  EXPECT_LT(word->subject.nodes.size(), plain->subject.nodes.size());
  const auto lib = tmap::test::library_of(tmap::test::rich_library());
  const auto mapped = map(word->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
}

TEST(Backseed, BindingsKeepTheFormOfTheRegion) {
  Backseed seed;
  seed.structure = "0123456789abcdef";
  seed.cached_nodes = 3;
  seed.form = 37;
  for (const bool tight : {true, false}) {
    seed.tight = tight;
    const auto back = Backseed::restore(seed.bindings());
    ASSERT_TRUE(back);
    EXPECT_EQ(back->form, 37U);
    EXPECT_EQ(back->tight, tight);
    EXPECT_EQ(back->structure, seed.structure);
  }
  EXPECT_FALSE(Backseed::restore("binding1 0123456789abcdef 3 0"));
}

TEST(Cone_plan, OtherRegionsKeepTheirRequests) {
  auto measured = std::make_shared<synth::Cone_plan>();
  measured->regions["a"].target = 10;
  measured->regions["b"].target = 20;
  synth::Cone_plan available;
  available.rest = measured;
  available.register_file = true;
  synth::Cone_plan round;
  round.rest = measured;
  round.regions["b"].target = 5;
  ASSERT_NE(round.find("a"), nullptr);
  EXPECT_FLOAT_EQ(round.find("a")->target, 10);
  EXPECT_FLOAT_EQ(round.find("b")->target, 5);
  EXPECT_EQ(round.find("c"), nullptr);
  // A new cover of the whole design starts from the same requests.
  const auto recipe = synth::Cone_plan::with_rest(available);
  EXPECT_TRUE(recipe->regions.empty());
  EXPECT_TRUE(recipe->register_file);
  EXPECT_FLOAT_EQ(recipe->find("b")->target, 20);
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
  xag::Budget work{xag::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, {}, true);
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
  xag::Budget work{xag::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, {}, true);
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
  xag::Budget work{xag::unlimited_work};
  const std::array<uint32_t, 8> late{10};
  std::string why;
  auto seed = build_backseed(net, {}, true, "balanced", work, why, xag::Chain_prefix::ripple, late);
  ASSERT_TRUE(seed) << why;
  const auto old = seed->subject.nodes.size();
  xag::Budget none{0};
  EXPECT_FALSE(mix_topologies(*seed, none, why));
  auto aig = mix_topologies(*seed, work, why);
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

// The 64 assignments of at most six inputs, per node.
std::vector<uint64_t> values_of(const xag::Xag& graph) {
  std::vector<uint64_t> value(graph.size());
  for (uint32_t id = 1; id < graph.size(); ++id) {
    const auto& n = graph.node(id);
    if (n.kind == xag::Xag::Kind::source) {
      value[id] = tmap::kVar[n.source_index];
      continue;
    }
    const auto a = value[n.inputs[0].id] ^ (n.inputs[0].inverted ? ~uint64_t{0} : 0);
    const auto b = value[n.inputs[1].id] ^ (n.inputs[1].inverted ? ~uint64_t{0} : 0);
    value[id] = n.kind == xag::Xag::Kind::and_gate ? a & b : a ^ b;
  }
  return value;
}
uint64_t value_of(const std::vector<uint64_t>& values, xag::Xsignal x) { return values[x.id] ^ (x.inverted ? ~uint64_t{0} : 0); }
size_t count_of(const xag::Xag& graph, xag::Xag::Kind kind) {
  size_t n = 0;
  for (uint32_t id = 1; id < graph.size(); ++id) {
    n += graph.node(id).kind == kind ? 1 : 0;
  }
  return n;
}
// The roots keep their functions, and a choice is an earlier node with the function of its representative.
void expect_sound(const xag::Xag& base, std::span<const xag::Xsignal> roots, const Choice_graph& both) {
  const auto before = values_of(base), after = values_of(both.graph);
  ASSERT_EQ(both.roots.size(), roots.size());
  for (size_t i = 0; i < roots.size(); ++i) {
    EXPECT_EQ(value_of(after, both.roots[i]), value_of(before, roots[i])) << i;
  }
  for (const auto& [rep, member] : both.choices) {
    EXPECT_LT(member.id, rep.id);
    EXPECT_EQ(value_of(after, member), value_of(after, rep));
  }
}

TEST(Backchoice, AReassociatedProductIsAChoiceAndItsReadersAreShared) {
  xag::Xag chain, tree;
  std::vector<xag::Xsignal> x, y;
  for (int i = 0; i < 6; ++i) {
    x.push_back(chain.input(std::format("x{}", i)));
    y.push_back(tree.input(std::format("x{}", i)));
  }
  auto p = x[0];
  for (int i = 1; i < 5; ++i) {
    p = chain.land(p, x[i]);
  }
  const auto q = tree.land(tree.land(y[0], y[1]), tree.land(y[2], tree.land(y[3], y[4])));
  const std::array roots{chain.lxor(p, x[5]), ~p};
  const std::array other{tree.lxor(q, y[5]), ~q};
  xag::Budget work{xag::unlimited_work};
  const auto both = choice_graph(chain, roots, tree, other, work);
  ASSERT_TRUE(both);
  expect_sound(chain, roots, *both);
  // The product has its two structures, on one shared first AND. The XOR that reads it is one node.
  EXPECT_EQ(both->merged, 1u);
  EXPECT_EQ(both->cycles, 0u);
  EXPECT_EQ(both->choices.size(), 1u);
  EXPECT_EQ(count_of(both->graph, xag::Xag::Kind::xor_gate), 1u);
  EXPECT_EQ(count_of(both->graph, xag::Xag::Kind::and_gate), 4u + 3u);
}

TEST(Backchoice, EqualTablesAreFoundBelowLeavesThatDependOnEachOther) {
  xag::Xag xag, aig;
  std::vector<xag::Xsignal> x, y;
  for (int i = 0; i < 4; ++i) {
    x.push_back(xag.input(std::format("x{}", i)));
    y.push_back(aig.input(std::format("x{}", i)));
  }
  // A majority with a parity, and as three products: over the shared first product and the inputs the two tables
  // differ, since that product is no free variable.
  const auto parity = xag.lor(xag.land(x[0], x[1]), xag.land(x[2], xag.lxor(x[0], x[1])));
  const auto products = aig.lor(aig.lor(aig.land(y[0], y[1]), aig.land(y[0], y[2])), aig.land(y[1], y[2]));
  const std::array roots{xag.land(parity, x[3])};
  const std::array other{aig.land(products, y[3])};
  xag::Budget work{xag::unlimited_work};
  const auto both = choice_graph(xag, roots, aig, other, work);
  ASSERT_TRUE(both);
  expect_sound(xag, roots, *both);
  EXPECT_EQ(both->merged, 1u);
  EXPECT_EQ(both->choices.size(), 1u);
  EXPECT_EQ(count_of(both->graph, xag::Xag::Kind::xor_gate), 1u);
  // Nothing is added above the majority: its reader is the same node in both.
  EXPECT_EQ(both->graph.node(both->roots[0].id).kind, xag::Xag::Kind::and_gate);
  EXPECT_EQ(both->choices[0].first.id, std::max(both->graph.node(both->roots[0].id).inputs[0].id, both->graph.node(both->roots[0].id).inputs[1].id));
}

TEST(Backchoice, RandomRestructuredGraphsStaySound) {
  size_t merged = 0, choices = 0;
  for (uint64_t seed = 1; seed <= 40; ++seed) {
    std::mt19937_64 rng(seed);
    xag::Xag base, other;
    std::vector<xag::Xsignal> x, y;
    for (int i = 0; i < 6; ++i) {
      x.push_back(base.input(std::format("x{}", i)));
      y.push_back(other.input(std::format("x{}", i)));
    }
    // The other graph has no XOR node and associates a product of products the other way.
    for (int i = 0; i < 60; ++i) {
      const auto pick = [&] {
        const auto at = x.size() - 1 - rng() % std::min<size_t>(x.size(), 10);
        return std::pair{at, bool(rng() & 1U)};
      };
      const auto [a, na] = pick();
      const auto [b, nb] = pick();
      const auto xa = na ? ~x[a] : x[a], xb = nb ? ~x[b] : x[b];
      const auto ya = na ? ~y[a] : y[a], yb = nb ? ~y[b] : y[b];
      if (rng() % 4 == 0) {
        x.push_back(base.lxor(xa, xb));
        y.push_back(other.lor(other.land(ya, ~yb), other.land(~ya, yb)));
        continue;
      }
      x.push_back(base.land(xa, xb));
      const auto& n = other.node(ya.id);
      if (!ya.inverted && n.kind == xag::Xag::Kind::and_gate) {
        y.push_back(other.land(n.inputs[0], other.land(n.inputs[1], yb)));
      } else {
        y.push_back(other.land(yb, ya));
      }
    }
    const std::vector<xag::Xsignal> roots(x.end() - 5, x.end()), other_roots(y.end() - 5, y.end());
    xag::Budget work{xag::unlimited_work};
    const auto both = choice_graph(base, roots, other, other_roots, work);
    ASSERT_TRUE(both) << seed;
    expect_sound(base, roots, *both);
    merged += both->merged;
    choices += both->choices.size();
  }
  EXPECT_GT(merged, 40u);
  EXPECT_GT(choices, 40u);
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
  xag::Budget work{xag::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "native", work, why);
  ASSERT_TRUE(seed) << why;
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  auto mixed = mix_topologies(*seed, work, why);
  ASSERT_TRUE(mixed) << why;
  // Both implementations of the two real cones are in one graph. The original root names the other as its choice.
  EXPECT_EQ(mixed->aig_roots, 2u);
  EXPECT_EQ(mixed->subject.choices.size(), 2u);
  const auto& logic = mixed->region.logic;
  EXPECT_EQ(logic.graph.node(logic.outputs[0].signal.id).kind, xag::Xag::Kind::xor_gate);
  EXPECT_EQ(logic.graph.node(logic.outputs[1].signal.id).level, 7u);
  const auto chain = map(seed->subject, lib, {});
  auto mapped = map(mixed->subject, lib, {});
  ASSERT_TRUE(chain.ok && mapped.ok) << mapped.reason;
  // The parity keeps its XOR cell and the reduction takes the balanced tree.
  EXPECT_LT(mapped.stats.depth, chain.stats.depth);
  // With the depth of the chain as the target, the alternative costs no area.
  tmap::Map_options relaxed;
  relaxed.target = chain.stats.delay;
  const auto small = map(mixed->subject, lib, relaxed);
  ASSERT_TRUE(small.ok) << small.reason;
  EXPECT_LE(small.stats.area, chain.stats.area);
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  mixed->cover = mapped.roots;
  EXPECT_TRUE(mixed->bind_cover(mapped.netlist, lib));
}

TEST(Backseed, MixedKeepsTheParityCell) {
  Lnet net;
  const auto a = net.add_input("a");
  const auto b = net.add_input("b");
  net.add_output(net.add_lut({a, b}, Lnet::kXor2), "parity");
  xag::Budget work{xag::unlimited_work};
  std::string why;
  auto seed = build_backseed(net, {}, true, "native", work, why);
  ASSERT_TRUE(seed) << why;
  // The three ANDs of the expansion are no choice next to the XOR node.
  auto mixed = mix_topologies(*seed, work, why);
  ASSERT_TRUE(mixed) << why;
  EXPECT_EQ(mixed->aig_roots, 0u);
  EXPECT_EQ(mixed->subject.nodes.size(), seed->subject.nodes.size());
  auto lib = tmap::test::library_of(tmap::test::rich_library());
  const auto mapped = map(mixed->subject, lib, {});
  ASSERT_TRUE(mapped.ok) << mapped.reason;
  EXPECT_EQ(mapped.stats.gates, 1u);
  EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
}

// The same product of two sums, written as four products: the original structure stays a choice only in the mixed graph.
TEST(Backseed, RewrittenAndsReplaceTheOriginal) {
  Lnet net;
  const auto a = net.add_input("a"), b = net.add_input("b"), c = net.add_input("c"), d = net.add_input("d");
  const auto both = [&](uint32_t x, uint32_t y) { return net.add_lut({x, y}, Lnet::kAnd2); };
  const auto either = [&](uint32_t x, uint32_t y) { return net.add_lut({x, y}, Lnet::kOr2); };
  net.add_output(either(either(both(a, c), both(a, d)), either(both(b, c), both(b, d))), "z");
  xag::Budget work{xag::unlimited_work}, none{0};
  std::string why;
  const auto seed = build_backseed(net, {}, true, "native", work, why);
  ASSERT_TRUE(seed) << why;
  const auto gates = [](const Backseed& s) { return count_of(s.region.logic.graph, xag::Xag::Kind::and_gate); };
  EXPECT_EQ(gates(*seed), 7u);
  const auto alone = and_topology(*seed, work, why, rewrite), mixed = mix_topologies(*seed, work, why, rewrite);
  ASSERT_TRUE(alone && mixed) << why;
  EXPECT_EQ(gates(*alone), 3u);
  EXPECT_TRUE(alone->subject.choices.empty());
  EXPECT_EQ(gates(*mixed), 10u);
  EXPECT_EQ(mixed->aig_roots, 1u);
  EXPECT_FALSE(and_topology(*seed, none, why, rewrite));
  const auto lib = tmap::test::library_of(tmap::test::rich_library());
  for (const auto* candidate : {alone.get(), mixed.get()}) {
    const auto mapped = map(candidate->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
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
    for (const auto mode : {"native", "balanced", "clean"}) {
      xag::Budget work{xag::unlimited_work};
      std::string why;
      auto seed = build_backseed(net, table, native, mode, work, why);
      ASSERT_TRUE(seed) << mode << " " << why;
      const auto& r = seed->region;
      ASSERT_EQ(r.source.sources.size(), 3u);
      EXPECT_TRUE(r.source.sources[0].async_reset);
      EXPECT_EQ(r.state_bits, (std::vector<uint32_t>{1, 0}));
      EXPECT_EQ(r.logic.state[0].init, '1');
      EXPECT_EQ(r.logic.state[1].init, '0');
      EXPECT_EQ(seed->literal(r.logic.state[0].d), seed->subject.outputs[0]);
      const std::vector<uint64_t> inputs{tmap::kVar[0], tmap::kVar[1], tmap::kVar[2], tmap::kVar[3], tmap::kVar[4]};
      const uint64_t u = tmap::kVar[0] ^ tmap::kVar[3], v = tmap::kVar[1] & tmap::kVar[4];
      const std::vector<uint64_t> expected{u, ~u, 0, v, ~u, v};
      EXPECT_EQ(tmap::test::simulate(seed->subject, inputs), expected);
      if (std::string_view(mode) == "balanced" || std::string_view(mode) == "clean") {
        for (auto& aig : {mix_topologies(*seed, work, why), mix_topologies(*seed, work, why, rewrite), and_topology(*seed, work, why, rewrite)}) {
          ASSERT_TRUE(aig) << why;
          EXPECT_EQ(tmap::test::simulate(aig->subject, inputs), expected);
          auto trial = map(aig->subject, lib, {});
          ASSERT_TRUE(trial.ok) << trial.reason;
          EXPECT_EQ(prove_backseed(net, trial.netlist, lib.cells()), Seed_proof::proven);
          aig->cover = trial.roots;
          EXPECT_TRUE(aig->bind_cover(trial.netlist, lib));
        }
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
  xag::Budget none{0}, work{xag::unlimited_work};
  EXPECT_FALSE(build_backseed(net, table, true, "balanced", none, why));
  EXPECT_FALSE(build_backseed(net, table, true, "raw", work, why));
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
    xag::Budget work{xag::unlimited_work};
    std::string why;
    auto seed = build_backseed(net, {}, false, "balanced", work, why, xag::Chain_prefix::ripple, late);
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
  for (const auto chains : {xag::Chain_prefix::ripple, xag::Chain_prefix::brent}) {
    xag::Budget work{xag::unlimited_work};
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
  for (const auto chains : {xag::Chain_prefix::ripple, xag::Chain_prefix::brent, xag::Chain_prefix::sklansky, xag::Chain_prefix::kogge}) {
    xag::Budget work{xag::unlimited_work};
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
    if (chains == xag::Chain_prefix::ripple) {
      EXPECT_EQ(seed->chains, 0u);
      EXPECT_EQ(depth, 15u);
      EXPECT_EQ(ands, 15u);
    } else {
      EXPECT_EQ(seed->chains, 1u);
      EXPECT_GT(seed->chain_taps, 4u);
      EXPECT_LE(depth, chains == xag::Chain_prefix::brent ? 7u : 5u);  // the first stage is a gate of its own
      EXPECT_LE(ands, chains == xag::Chain_prefix::kogge ? 64u : 32u);
    }
    auto mapped = map(seed->subject, lib, {});
    ASSERT_TRUE(mapped.ok) << mapped.reason;
    EXPECT_EQ(prove_backseed(net, mapped.netlist, lib.cells()), Seed_proof::proven);
  }
}
}  // namespace
}  // namespace livehd::bsyn
