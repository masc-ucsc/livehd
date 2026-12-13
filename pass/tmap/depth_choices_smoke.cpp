// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "depth_choices.hpp"
#include "gtest/gtest.h"
#include "test_library.hpp"

namespace livehd::tmap {
namespace {
TEST(DepthChoices, WideVerifiedWindow) {
  // Eight independent bits exercise all four words, including the high
  // cofactors. The complement on the seventh input must survive expansion.
  Subject g;
  std::array<uint32_t, 8> a;
  for (auto& input : a) {
    input = g.add_source();
  }
  auto y = g.add_and(a[0], a[1]);
  for (unsigned i = 2; i < a.size(); ++i) {
    y = g.add_and(y, a[i] ^ (i == 6));
  }
  g.outputs = {y, y ^ 1U};
  const auto lib = test::library_of(test::rich_library());
  Map_options opts;
  opts.depth_max = 1;
  opts.choices.limit = 32;
  opts.choices.credits = 2000000;
  size_t largest = 0;
  opts.choices.build = [&](const auto& truth, auto inputs, auto& work) {
    largest = std::max(largest, inputs.size());
    return usyn::depth_choices(truth, inputs, work);
  };
  const auto result = map(g, lib, opts);
  ASSERT_TRUE(result.ok);
  EXPECT_EQ(largest, 8U);
  EXPECT_GT(result.stats.alternatives, 0U);
  for (unsigned block = 0; block < 4; ++block) {
    std::vector<uint64_t> inputs{kVar[0], kVar[1], kVar[2], kVar[3], kVar[4], kVar[5], block & 1U ? ~uint64_t{0} : 0, block & 2U ? ~uint64_t{0} : 0};
    EXPECT_EQ(test::simulate(result.netlist, lib.cells(), inputs), test::simulate(g, inputs));
  }
}

TEST(DepthChoices, LateSelectAndMixedPhases) {
  const auto lib = test::library_of(test::rich_library());
  for (unsigned example = 0; example < 4; ++example) {
    Subject g;
    const auto s = g.add_source(), a = g.add_source(), b = g.add_source(), c = g.add_source(), d = g.add_source();
    const auto root = example == 0   ? g.add_xor(g.add_or(g.add_and(s, a), b), c)
                      : example == 1 ? g.add_and(g.add_mux(s, a, b), g.add_mux(s, c, d))
                      : example == 2 ? g.add_xor(s, g.add_xor(a, b))
                                     : g.add_mux(b, g.add_and(a, s), g.add_and(c, d));
    g.outputs = {root, root ^ 1U};
    g.latches = 1;
    for (unsigned late = 0; late < 5; ++late) {
      Map_options opts;
      opts.depth_max = 24;
      opts.target = 4;
      opts.arrival.assign(5, 0);
      opts.arrival[late] = 10;
      const auto base = map(g, lib, opts);
      ASSERT_TRUE(base.ok);
      opts.choices = {usyn::depth_choices, 1, 1000000, 32};
      auto result = map(g, lib, opts);
      ASSERT_TRUE(result.ok) << result.reason;
      const std::vector<uint64_t> inputs{kVar[0], kVar[1], kVar[2], kVar[3], kVar[4]};
      EXPECT_EQ(test::simulate(result.netlist, lib.cells(), inputs), test::simulate(g, inputs));
      EXPECT_LE(result.stats.choice_work, opts.choices.credits);
      if (late == 0 && example <= 1) {
        EXPECT_GT(result.stats.alternatives, 0U);
        EXPECT_TRUE(result.stats.choices_selected) << example;
        EXPECT_LT(result.stats.delay, base.stats.delay) << example;
        auto tight = opts;
        tight.depth_max = 3;
        const auto constrained = map(g, lib, tight);
        ASSERT_TRUE(constrained.ok);
        EXPECT_LE(constrained.stats.depth, 3U);
        EXPECT_EQ(test::simulate(constrained.netlist, lib.cells(), inputs), test::simulate(g, inputs));
      }
      opts.choices.credits = 0;
      auto refused = map(g, lib, opts);
      EXPECT_EQ(refused.stats.windows, 0U);
      EXPECT_EQ(refused.stats.delay, base.stats.delay);
    }
  }
}
TEST(DepthChoices, RejectMismatchedTruthAndPreserveOriginal) {
  Subject g;
  auto a = g.add_source(), b = g.add_source(), c = g.add_source();
  g.outputs = {g.add_and(a, g.add_and(b, c))};
  Map_options options;
  options.depth_max = 1;
  options.choices.limit = 4;
  options.choices.credits = 10000;
  options.choices.build = [](const synth::Cut_choices::Truth&, std::span<const float>, uint64_t&) {
    synth::Lnet wrong;
    auto x = wrong.add_input("a"), y = wrong.add_input("b");
    wrong.add_input("c");
    wrong.add_output(wrong.add_lut({x, y}, synth::Lnet::kXor2), "y");
    return wrong;
  };
  const auto lib = test::library_of(test::rich_library());
  const auto result = map(g, lib, options);
  ASSERT_TRUE(result.ok);
  EXPECT_GT(result.stats.windows, 0U);
  EXPECT_EQ(result.stats.alternatives, 0U);
  const std::vector<uint64_t> inputs{kVar[0], kVar[1], kVar[2]};
  EXPECT_EQ(test::simulate(result.netlist, lib.cells(), inputs), test::simulate(g, inputs));
}
}  // namespace
}  // namespace livehd::tmap
