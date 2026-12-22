// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <vector>

#include "ssyn.hpp"
namespace livehd::ssyn {
using Truth = std::string;  // one byte per row, least significant input first
using Pins = std::vector<unsigned>;
constexpr unsigned none = ~0u;

struct Master {
  std::string name;
  std::vector<std::string> inputs, outputs;
  std::vector<Truth> table;
  double area;
  unsigned gate = none;
  std::vector<std::pair<unsigned, unsigned>> swaps;
  Pins strengths;
  bool is_buffer() const { return inputs.size() == 1 && table.size() == 1 && table[0][0] == 0 && table[0][1] == 1; }
};
struct Library {
  explicit Library(const tmap::Match_library&);
  const tmap::Match_library& cells;
  std::vector<Master> types;
  std::map<std::string, unsigned> index;
  Pins choices;
  unsigned width = 0;
};
struct Step {
  unsigned type;
  Pins pins;
  bool operator==(const Step&) const = default;
};
struct Plan {
  std::vector<Step> steps;
  Pins outputs;
  bool operator==(const Plan&) const = default;
};
struct Port {
  float arrival = 0, slew = 0, load = 0, required = std::numeric_limits<float>::infinity();
  unsigned readers = 0, driver = none;
};
struct Window {
  std::string module;
  std::vector<std::string> names;
  Plan original;
  std::vector<Port> inputs, outputs;
  std::vector<Truth> truth;
  std::vector<Pins> occurrences;
  double area = 0;
  std::string root;
  unsigned sharing_limit = 0, shared = 0;
  float slack = 0;
  unsigned depth = 0, logic_depth = 0, repair_depth = 0;
  unsigned count() const { return inputs.size(); }
  // Number inputs first, then constants 0 and 1, then two lanes per slot.
  unsigned net(unsigned slot, unsigned lane = 0) const { return count() + 2 + 2 * slot + lane; }
};
constexpr unsigned simulation_limit = 12;
std::vector<Truth> simulate(const Library&, const Window&, const Plan&, std::span<const uint32_t> rows);
std::vector<Truth> exhaustive(const Library&, const Window&, const Plan&);
using Covered = std::set<std::pair<std::string, std::string>>;
// Picks windows on one bound design. The structure is read once. Slacks and
// boundary times are read from the engine at every call, with the trials it
// has kept. Those trials must only touch windows of earlier calls.
class Selector {
  struct State;
  std::unique_ptr<State> state;

public:
  Selector(fast::Synth_timing&, const Library&, const Options&, const Covered& covered);
  ~Selector();
  Selector(const Selector&) = delete;
  Selector& operator=(const Selector&) = delete;
  // At most opt.windows disjoint windows. With cones, never a cell of an
  // earlier call. Otherwise start over and pass by the first `skip`.
  std::vector<Window> next(const Options& opt, unsigned skip);
};
// Named instances per definition of one graph copy, kept over its installs.
using Instances = std::map<std::string, std::map<std::string, hhds::Node_class, std::less<>>>;
bool install(hhds::GraphLibrary&, const Library&, const Window&, const Plan&, unsigned revision, Covered& inserted, Instances& instances);

struct Proposal {
  std::vector<Pins> groups;
  Pins outputs;
  std::string kind;
  bool swap_lanes = false;
};
std::optional<Proposal> fixed_cuts(const Window&, const Library&, unsigned);
std::vector<Proposal> propose(const Window&, const Library&, const Options&, unsigned& work);
struct Candidate {
  Plan plan;
  std::string stage;
};
class Encoder;
struct Search {
  std::shared_ptr<Encoder> encoder;
  std::set<Pins> seen;
  bool inconclusive = false;
  unsigned refine_budget = 0, first_depth = 0;
  Pins models_by_depth;
  double sat_ms = 0;
  std::vector<Candidate> candidates;
  unsigned bindings = 0, rejected = 0, limited = 0, rows = 0, solves = 0, free_calls = 0;
  bool infeasible = false, no_cover = false;
  double first_ms = 0, elapsed_ms = 0;
};
void refine(Search&, const Window&, const Library&, const Plan&, const Pins&);
Search solve(const Window&, const Library&, const Options&);
}  // namespace livehd::ssyn
