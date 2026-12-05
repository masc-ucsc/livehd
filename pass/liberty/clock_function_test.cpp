// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "clock_function.hpp"

#include <string>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::liberty {
namespace {

bool eval(const Function_tree& tree, uint64_t pins) {
  std::vector<bool> value(tree.nodes.size(), false);
  for (uint32_t id = 0; id <= tree.root; ++id) {  // an operand precedes its reader
    const auto& node = tree.nodes[id];
    switch (node.op) {
      case Function_node::Op::zero: value[id] = false; break;
      case Function_node::Op::one : value[id] = true; break;
      case Function_node::Op::pin : value[id] = (pins >> node.a) & 1U; break;
      case Function_node::Op::inv : value[id] = !value[node.a]; break;
      case Function_node::Op::and2: value[id] = value[node.a] && value[node.b]; break;
      case Function_node::Op::or2 : value[id] = value[node.a] || value[node.b]; break;
      case Function_node::Op::xor2: value[id] = value[node.a] != value[node.b]; break;
    }
  }
  return value[tree.root];
}

TEST(FunctionTree, AgreesWithTheTruthTableOnEverySyntaxForm) {
  const std::vector<std::string> pins{"A", "B", "C", "D1", "S_n", "E"};
  for (const std::string function : {"A",
                                     "!A",
                                     "A'",
                                     "0",
                                     "1",
                                     "A*B",
                                     "A B",
                                     "A&B",
                                     "A+B",
                                     "A|B",
                                     "A^B",
                                     "A^B*C",
                                     "!(A*B)+C",
                                     "(A B)+(C D1)",
                                     "!((A*B)+(C*D1)+E)",
                                     "(A*!S_n)+(B*S_n)",
                                     "A^B^C",
                                     "((A^B)^C)'",
                                     "!A !B",
                                     "~A + (B ^ 1)",
                                     "(A+B)'*(C+D1)'",
                                     "A*0+E"}) {
    const auto truth = function_truth(function, pins);
    const auto tree  = function_tree(function, pins);
    ASSERT_TRUE(truth) << function;
    ASSERT_TRUE(tree) << function;
    ASSERT_LT(tree->root, tree->nodes.size());
    for (uint64_t x = 0; x < 64; ++x) {
      ASSERT_EQ(eval(*tree, x), bool((*truth >> x) & 1U)) << function << " at " << x;
    }
  }
}

TEST(FunctionTree, HasNoInputLimitAndRejectsWhatItCannotRead) {
  // AOI333: nine inputs, past what a 64-bit table holds.
  const std::vector<std::string> pins{"A1", "A2", "A3", "B1", "B2", "B3", "C1", "C2", "C3"};
  const std::string              aoi = "!((A1*A2*A3)+(B1*B2*B3)+(C1*C2*C3))";
  EXPECT_FALSE(function_truth(aoi, pins));
  const auto tree = function_tree(aoi, pins);
  ASSERT_TRUE(tree);
  for (uint64_t x = 0; x < 512; ++x) {
    const bool want = !(((x & 7U) == 7U) || (((x >> 3U) & 7U) == 7U) || (((x >> 6U) & 7U) == 7U));
    ASSERT_EQ(eval(*tree, x), want) << x;
  }
  EXPECT_FALSE(function_tree("A1*Z", pins));    // a pin the cell does not have
  EXPECT_FALSE(function_tree("(A1*A2", pins));  // unfinished
  EXPECT_FALSE(function_tree("", pins));
  EXPECT_FALSE(function_tree("A1 ? A2 : A3", pins));
}

}  // namespace
}  // namespace livehd::liberty
