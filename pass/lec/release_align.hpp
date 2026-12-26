// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <vector>

#include "hhds/graph.hpp"

// The release pairs (graph/release_pair.hpp) of two designs under comparison. A drive mask pairs through its value port:
// `q_oe` on one side and `q__drive` on the other are one mask when both belong to `q`. A side that has the port but no
// mask always drives it (an output), or does not test it (an input).
namespace livehd::lec {

// One port a side needs so that both sides declare the same masks.
struct Release_edit {
  std::string value;
  std::string drive;  // the mask this side has under another name; "" = it has none
  std::string name;   // the name both sides use
  int width = 1;
  bool input = false;
};

struct Release_alignment {
  std::vector<Release_edit> ref, impl;
  [[nodiscard]] bool empty() const { return ref.empty() && impl.empty(); }
};

[[nodiscard]] Release_alignment align_release_pairs(const hhds::Graph& ref, const hhds::Graph& impl);

// Renames the masks of `top`, and adds the missing ones: all ones for an output, a free input that nothing reads for an
// input. `top` must be a private copy.
void apply_release_edits(hhds::Graph& top, const std::vector<Release_edit>& edits);

// The outputs whose missing mask counts as all ones, for the verdict detail ("" when there is none).
[[nodiscard]] std::string release_alignment_note(const Release_alignment& alignment);

}  // namespace livehd::lec
