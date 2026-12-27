// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <bit>
#include <functional>
#include <limits>
#include <map>

#include "backwire.hpp"
#include "match_library.hpp"
#include "paired_cells.hpp"
#include "synth/xag/budget.hpp"
#include "synth/xag/truth_table.hpp"

namespace livehd::bsyn {

// The rise and the fall of a signal.
using Edges = std::array<float, 2>;
// Truth is over a common ordered cut. A reusable internal divisor has its
// own function over that cut, never an extra independent variable.
struct Value {
  uint64_t truth;
  float arrival, slew, wire;  // of the later edge
  Path_wire path{};
  Edges arrivals{}, slews{};  // of both, for a path (backpath.hpp)
};
struct Request {
  unsigned variables;
  std::vector<Value> available;
  uint64_t truth;
  float deadline, load;
  unsigned late;
  bool speculate;
  // For wide grouped requests the first 64 rows are in truth. All
  // remaining words are mandatory, with only ordered leaves as sources.
  std::vector<uint64_t> high{};
};
struct Step {
  uint32_t gate;
  std::vector<unsigned> inputs;
  bool operator==(const Step&) const = default;
};
// References name available values followed by new cells, in topological order.
struct Plan {
  std::vector<Step> steps;
  unsigned output = 0;
  float arrival = 0;
  double area = 0;
  std::vector<float> deadlines;
  bool operator==(const Plan&) const = default;
};
std::vector<Plan> solve(const Request& request, const tmap::Match_library& cells, xag::Budget& work, size_t limit);
bool verify(const Request& request, const tmap::Match_library& cells, const Plan& plan);
// The pins of a cell that its function cannot tell apart: the signals on the pins of one group can trade places.
// Per pin, the lowest pin of its group.
using Pin_groups = std::array<uint8_t, tmap::kMaxGatePins>;
Pin_groups pin_groups(const synth::Cell_type& type);

// Positive-phase bindings of a function on up to six leaves: one cell of any width, or two cells where the first
// feeds the second and both may read the same leaves. A binding says which signals go to which group of pins, with
// the signals of a group in ascending order: the order inside a group is the selection's to solve. The index names
// the forms and ranks none of them: what a form is worth depends on the strengths and on its neighbours
// (backpath.hpp). A library with wide cells (AOI22, AO311, a mux) offers them here, to a window that holds the cells
// they absorb.
class Cell_choices {
public:
  explicit Cell_choices(const tmap::Match_library& cells);
  // Every binding of a function that depends on all of its `leaves`, at the smallest strength of its cells. An
  // input below `leaves` is a leaf, `leaves` is the first step. Found on the first request and kept: the span
  // stays valid for the life of the index. Not for concurrent callers.
  std::span<const std::vector<Step>> forms(uint64_t truth, unsigned leaves) const;
  // The one-cell bindings among them, without the search for pairs.
  void singles(uint64_t truth, unsigned leaves, const std::function<void(const Step&)>& take) const {
    for (const auto at : by_mask_[(1u << leaves) - 1]) {
      if (cells_[at].truth == truth) {
        take(cells_[at].step);
      }
    }
  }

private:
  struct Cell {
    Step step;  // on leaves
    uint64_t truth;
    uint8_t mask;  // the leaves it reads
  };
  // A cell that reads leaves and, on one pin, the cell in front (input tmap::kMaxLeaves).
  struct Root {
    Step step;
    uint64_t low, high;  // its function with the cell in front at zero and at one
    uint8_t mask;
  };
  const tmap::Match_library& lib;
  std::vector<Cell> cells_;
  std::vector<Root> roots_;
  std::array<std::vector<uint32_t>, 1u << tmap::kMaxLeaves> by_mask_;  // cells_ by the leaves they read
  mutable std::map<std::pair<uint64_t, unsigned>, std::vector<std::vector<Step>>> bindings;
};

struct Pair_binding {
  std::vector<unsigned> inputs;
  unsigned first;
  unsigned flipped = 0;  // per lane, a bit: the function is the complement of the lane, behind an inverter
  unsigned negated = 0;  // per input of the cell, a bit: it reads the complement of its leaf, from an inverter
  [[nodiscard]] unsigned inverters() const { return static_cast<unsigned>(std::popcount(flipped) + std::popcount(negated)); }
  bool operator==(const Pair_binding&) const = default;
};
// Every binding of the two functions, with inverters where they are needed.
std::vector<Pair_binding> bind_pair(const tmap::Paired_cell& cell, std::array<uint64_t, 2> functions, unsigned leaves, xag::Budget& work);
}  // namespace livehd::bsyn
