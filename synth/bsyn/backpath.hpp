// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>
#include <span>
#include <vector>

#include "backrequest.hpp"

namespace livehd::bsyn {
// Joint choice of cells and drive strengths along one traced path.
//
// A stage is a driver cell of the path, launch first. A window replaces up to three consecutive stages, and the side
// cells it takes in with them, with one of its forms at any drive strength. What a form is worth depends on its neighbours: the cell in front slows down with
// the capacitance the form puts on it, and the form slows down with the load the cells behind present. So a form is
// never ranked alone at the loads of the moment. Every stage keeps each solution that no other one beats in arrival
// at both ends of the load range its reader can present, in output slew and in area. The path is chosen at its last
// stage, where the load is known.
struct Path_leaf {
  Edges arrival{}, slew{};                // at its driver, at the present load
  float wire = 0;                         // ps to the window
  float load = 0;                         // fF on its net now
  float own = 0;                          // fF of that load on the pins of cells the window retires
  float slope = 0;                        // ps its driver loses per fF added
  unsigned room = ~0u;                    // pins the window may put on its net: the fanout limit, not a preference
};
struct Path_window {
  unsigned first = 0, last = 0;  // the stages it covers
  int from = -1;                 // the leaf that stage first - 1 drives. Required when first > 0.
  std::vector<Path_leaf> leaves;
  // Pin bindings over the leaves. An input below the leaf count is a leaf, the others are earlier steps in order
  // (Cell_choices::forms). The last step is the root. The strengths of the steps are chosen here.
  std::span<const std::vector<Step>> forms;
  // The cell of a one-stage window as it is: inputs are leaves. Every stage needs one.
  std::vector<Step> kept;
  bool sized = true;     // false: `kept` stays as it is (a distribution buffer)
  double retired = 0;    // area of the cells that go away with the window
  float load = 0;        // fF on the root output now
  unsigned readers = 0;  // of the root output: a strength whose Liberty limit is below it is no candidate
};
struct Path_choice {
  unsigned window = 0;      // index of the window in the span given to select_path
  std::vector<Step> steps;  // an input below the leaf count is a leaf, the others earlier steps in order
};
// The windows that change. Area is relative to the present cells.
struct Path_plan {
  std::vector<Path_choice> choices;
  float arrival = 0;
  double area = 0;
};
struct Path_selection {
  float arrival = 0;             // of the present cells, in the same model
  std::vector<Path_plan> plans;  // no plan beats another in both arrival and area. Fastest first.
  // One window changed behind the present cells: the fastest few that are no larger, down to what the model cannot
  // tell from the present cell. They let the timer judge a change by itself when a whole plan does not pass.
  std::vector<Path_plan> singles;
  uint64_t candidates = 0;  // sized forms priced
  uint64_t passed = 0;      // sized forms that lost already on a bound of their price
  unsigned thinned = 0;     // stages whose solutions were merged within a tolerance
  bool complete = true;     // false: the work ran out and `plans` is empty
};
// The table points one library has been read at. Shared by the selections of one thread, it saves the paths of a
// design from reading them again.
class Path_arcs;
std::shared_ptr<Path_arcs> path_arcs(const tmap::Match_library& cells);
// What area and delay are worth to the design: the change of area x delay^exponent, in area. A path stands for the design.
struct Path_price {
  double area = 0, delay = 0, exponent = 0;
  explicit operator bool() const { return area > 0 && delay > 0 && exponent > 0; }
  // The cost of `more` area and of a path that arrives `later`. Negative where the change pays.
  double operator()(double more, double later) const;
};
// Stages are numbered from zero without gaps and every stage is the last one of a window with `kept`.
// At most `limit` plans. None is slower or larger than the present cells unless `exchange` has a price: then a plan may be
// slower or larger where the whole step it makes pays. A path with time to `spare` may lose that much for nothing, and
// pays nothing to be faster. So only forms smaller than what they replace take part.
// `check` prices the forms passed over too, and throws std::logic_error if a bound is above a price or if one of them would have
// changed the selection. LHD_BSYN_CHECK=1 asks every call for it.
Path_selection select_path(std::span<const Path_window> windows, const tmap::Match_library& cells, xag::Budget& work, size_t limit = 4,
                           Path_arcs* arcs = nullptr, const Path_price& exchange = {}, float spare = 0, bool check = false);
}  // namespace livehd::bsyn
