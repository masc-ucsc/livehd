// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "gate_view.hpp"
#include "hhds/graph.hpp"
#include "liberty_dff.hpp"

namespace livehd::bsyn {

// What an edited module keeps of the netlist that the last run finished.
//
// The mapper gives most cells of an edited module the same form again, but sizing, trees and the cell rounds have improved them
// since. Three netlists of the module tell which: `mapped`, as the mapper left it in the last run, `finished`, what that run made
// of it, and `now`, as the mapper leaves it this time.
//
// Nets of `mapped` and `now` are paired by the cells around them. `finished` may still have the net of `mapped`, so each pair names
// two nets that could be one. That is only a guess. The logic of `finished` behind such a net is taken when it computes, from the
// nearest nets of other pairs, what `now` computes from them, for every input pattern. All other logic stays as it is `now`. So the
// module keeps its function whatever the guesses are.
struct Kept_logic {
  size_t kept = 0, fresh = 0;                  // cells taken from `finished`, and combinational ones of `now` that stay
  std::set<std::string, std::less<>> settled;  // the kept cells that no fresh one is near
  bool exceeds_area = false;                   // the candidate needs a full search
};

// Changes `now`, a module of `library`. The strengths of a register are one ladder of `registers`. None: `now` is as it was.
std::optional<Kept_logic> keep_logic(hhds::GraphLibrary& library, hhds::Graph& now, hhds::Graph& mapped, hhds::Graph& finished,
                                     const Cell_functions& functions, std::span<const std::vector<liberty::Dff_cell>> registers = {});

}  // namespace livehd::bsyn
