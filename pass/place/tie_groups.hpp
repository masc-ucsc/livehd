// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <span>
#include <string>
#include <vector>
namespace livehd::placement {
// A constant input. Only the pin of a macro names its `block`; x and y are then the pin's place in the macro's own frame.
struct Constant_input {
  std::string block;
  double x = 0, y = 0;
  std::string pin;  // orders the pins at one place, as those of a block without pin shapes are
};
// Which inputs share one tie cell, as indices into `inputs`. The inputs of one block that lie in the same `window` by `window` square
// share one, up to `most` of them. Every other input has its own. The squares are fixed to the block, so one input more or less changes
// only the groups of its own square, and the order of the inputs changes none: a group starts with its lowest, leftmost input.
std::vector<std::vector<size_t>> share_tie_cells(std::span<const Constant_input> inputs, double window, size_t most);
}  // namespace livehd::placement
