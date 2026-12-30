// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <span>
#include <string>
#include <vector>
namespace livehd::placement {
// A constant input. x and y are the place of its pin: in the frame of `block` when it is the pin of a macro, otherwise in the core.
struct Constant_input {
  std::string block;
  double x = 0, y = 0;
  std::string pin;     // orders the pins at one place, as those of a block without pin shapes are
  bool placed = true;  // false: nothing is known about its place
};
// Which inputs share one tie cell, as indices into `inputs`. The inputs of one block, or of the core, that lie in the same `window` by
// `window` square share one, up to `most` of them. An input without a place has its own. The squares are fixed, so one input more or less
// changes only the groups of its own square, and the order of the inputs changes none: a group starts with its lowest, leftmost input.
std::vector<std::vector<size_t>> share_tie_cells(std::span<const Constant_input> inputs, double window, size_t most);
}  // namespace livehd::placement
