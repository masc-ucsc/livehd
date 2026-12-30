// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "design_sizer.hpp"

namespace livehd::tmap {

// The left register takes the function of both original states. The
// right one still has readers of its own. A bijection also covers free
// initial states without introducing or removing a state variable.
bool prove_register_move(const liberty::Dff_cell& cell, uint64_t truth);

struct Register_move {
  size_t trials = 0;
  bool backward = false;
  std::string module, left, right, gate;
  uint64_t truth = 0;
  float before = 0, after = 0;
};

Register_move retime_pipeline(hhds::Graph& top, const timing::fast::Report_inputs& inputs, const Match_library& cells,
                              std::span<const std::vector<liberty::Dff_cell>> ladders, unsigned fanout, bool credit = false);

}  // namespace livehd::tmap
