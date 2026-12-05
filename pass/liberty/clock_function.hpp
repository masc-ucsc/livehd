// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::liberty {
std::optional<uint64_t> function_truth(std::string_view function, const std::vector<std::string>& inputs);
// The function as an expression tree, for a cell of any number of inputs (function_truth stops at six). An operand
// precedes its reader. Nodes that `root` does not reach may be present. Unknown syntax and absent pins give nothing.
struct Function_node {
  enum class Op : uint8_t { zero, one, pin, inv, and2, or2, xor2 };
  Op       op = Op::zero;
  uint32_t a = 0, b = 0;  // pin: `a` is the input's index. inv: node `a`. and2, or2, xor2: nodes `a` and `b`.
};
struct Function_tree {
  std::vector<Function_node> nodes;
  uint32_t                   root = 0;
};
std::optional<Function_tree> function_tree(std::string_view function, const std::vector<std::string>& inputs);
// At levels[i] on every declared input, the output equals active_output. All other rows give its complement.
struct Clock_gate_form {
  std::vector<bool> levels;
  bool              active_output;
};
std::optional<Clock_gate_form> clock_gate_form(std::string_view function, const std::vector<std::string>& inputs);
}  // namespace livehd::liberty
