// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <limits>
#include <map>

#include "backwire.hpp"
#include "match_library.hpp"
#include "paired_cells.hpp"
#include "unate.hpp"

namespace livehd::bsyn {

// Truth is over a common ordered cut. A reusable internal divisor has its
// own function over that cut, never an extra independent variable.
struct Value {
  uint64_t truth;
  float arrival, slew, wire;
  Path_wire path{};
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
std::vector<Plan> solve(const Request& request, const tmap::Match_library& cells, usyn::Budget& work, size_t limit);
bool verify(const Request& request, const tmap::Match_library& cells, const Plan& plan);
// Positive-phase bindings on up to three leaves. The two cells may share leaves. The index names the forms and
// ranks none of them: what a form is worth depends on the strengths and on its neighbours (backpath.hpp).
class Cell_choices {
  const tmap::Match_library& lib;
  std::map<uint64_t, std::vector<std::vector<Step>>> bindings;

public:
  Cell_choices(const tmap::Match_library& cells, usyn::Budget& work);
  // Every binding of a function, at the smallest strength of its cells. An input below 3 is a leaf, 3 the first step.
  std::span<const std::vector<Step>> forms(uint64_t truth) const;
};

struct Pair_binding {
  std::vector<unsigned> inputs;
  unsigned first;
};
std::vector<Pair_binding> bind_pair(const tmap::Paired_cell& cell, std::array<uint64_t, 2> functions, unsigned leaves, usyn::Budget& work);
}  // namespace livehd::bsyn
