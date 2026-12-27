// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <string>
#include <string_view>

#include "design_prepare.hpp"
#include "match_library.hpp"
#include "pass_partition.hpp"
#include "region_qor.hpp"
#include "tmap.hpp"

namespace livehd::ware {

// An arithmetic stage identified by both functions over the same physical pins.
// Lane order, output phases and pin spellings belong to the library.
struct Stage {
  const tmap::Paired_cell* cell = nullptr;
  unsigned sum = 0;
  bool invert_sum = false, invert_carry = false;
  bool discrete = false;  // compose a full adder from half adders or single-output gates
};
Stage find_stage(std::span<const tmap::Paired_cell> cells, unsigned inputs);

struct Register_file {
  int rows = 0, bits = 0, reads = 0, writes = 0, address = 0, lanes = 0;
  bool reset = false, async = false;
  std::vector<bool> initial, sync, read_enable, forward;
  std::vector<std::vector<int>> enable;
  std::string recipe;
  double budget = 0;
};

// The source attribute ::[synth.ware.direct=...] on one operation or memory: "auto", "false", "smallest", "fastest",
// or empty when absent. The attribute wins over the run-wide option and the plan.
std::string direct_pin(const hhds::Node_class& node);

// Which implementation each operation gets, as "key=recipe,...". The key of an operation is the name its instance has
// in the mapped hierarchy, "@module" when the operation is a whole module (a register file, a one-operator module),
// "memory" for every other register file and "*" for every operation left. "large_memory" overrides `logic` for a register
// file of at least kLargeBits with at most kLargePorts ports: the generated bank is the better one there, so a plan that
// carries the entry never hands such a file to the mapper. Recipes of an operator, smallest first:
//   smallest  the smallest generated circuit (an operator: ripple; the default)
//   ripple    paired cells with a ripple carry
//   carryN    paired cells in groups of N bits (1 to 64), each group's carry from a lookahead tree. A sum of two operands counts
//             its groups from the top, so the lowest one can be shorter
//   cska, cska_variable, csla   carry skip and carry select
//   brent, han_carlson, ladner_fischer, sklansky, kogge_stone   prefix schedules
//   auto      minimize area within the delay budget
//   fastest   minimize estimated delay across generated candidates
//   fastest2, fastest3   the best candidate of the second and third fastest read structure of a register file. The estimate
//             ranks structures within about ten percent, so a caller that times whole covers can try the runners-up.
//             Any other operation reads them as fastest.
//   logic     no generator: the mapper covers the operation with the logic around it
// Register files compete on the same objectives with their own read and storage templates.
class Plan {
  std::map<std::string, std::string, std::less<>> choice;

public:
  static constexpr std::string_view kRipple = "ripple", kLogic = "logic", kCarry = "carry", kMemory = "memory", kLargeMemory = "large_memory",
                                    kSmallest = "smallest", kFastest = "fastest", kSecond = "fastest2", kThird = "fastest3";
  static constexpr int kLargeBits = 256, kLargePorts = 3;
  Plan() = default;
  // Throws std::invalid_argument on a malformed entry.
  explicit Plan(std::string_view text);
  // The entry of `key`, else of its family, else of "*".
  [[nodiscard]] std::string_view recipe(std::string_view key, std::string_view family = "*") const;
  // The entry of exactly this key, empty without one.
  [[nodiscard]] std::string_view entry(std::string_view key) const;
  // Bits per lookahead group, 0 for a ripple carry (also `smallest`); `fastest` is one-bit groups.
  static unsigned group(std::string_view recipe);
  // The unjoined source color of an operation, before extraction changes the partition.
  static std::string region_key(std::string_view definition, int color);
};

// One mapping invocation owns the claims. A declined request leaves the generic
// lowering intact. A claimed memory must be consumed before the design escapes.
class Generator {
  std::shared_ptr<const tmap::Match_library> tech;
  std::optional<liberty::Dff_cell> flop;
  std::array<std::optional<liberty::Dff_cell>, 2> reset_flops;
  std::optional<liberty::Icg_cell> icg;
  const synth::Tmap_options* options = nullptr;
  Stage half, full;
  bool products;
  Plan plan;
  std::map<std::string, Register_file> memories;
  // What extraction recorded on the module, else the plan's entry for it.
  std::string recipe_of(const partition::Region_body& region) const;

public:
  Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult, Plan choices = {},
            const liberty::Dff_selection* cells = nullptr, const synth::Tmap_options* mapping = nullptr);
  // Screen a single constant sum against a passing native implementation.
  bool competitive_sum(const hhds::Node_class& node, const synth::Ware_environment& env, double area, double window_ps) const;
  void extract(synth::Prepared_design& design) const;
  // `memory` is the specialized node the module holds; `source` the original one, which carries the source attributes.
  bool claim(std::string_view name, const hhds::Node_class& memory, const hhds::Node_class& source);
  bool build(const partition::Region_body& region, std::vector<synth::Region_qor>& report);
  // Specialization may leave unused source definitions outside the
  // partitioner's reachable order. Only live modules need implementations.
  std::string unbound(hhds::GraphLibrary& output) const;
};
}  // namespace livehd::ware
