// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <string>
#include <string_view>

#include "design_prepare.hpp"
#include "match_library.hpp"
#include "pass_partition.hpp"
#include "region_qor.hpp"

namespace livehd::ware {

// An arithmetic stage identified by both functions over the same physical pins.
// Lane order, output phases and pin spellings belong to the library.
struct Stage {
  const tmap::Paired_cell* cell = nullptr;
  unsigned sum = 0;
  bool invert_sum = false, invert_carry = false;
};
Stage find_stage(std::span<const tmap::Paired_cell> cells, unsigned inputs);

struct Register_file {
  int rows, bits, reads;
  bool fast = false;  // the fastest circuit (`fastest`), else the smallest
};

// The source attribute ::[synth.ware.direct=...] on one operation or memory: "false", "smallest", "fastest", or empty
// when absent or auto. The attribute wins over the run-wide option and the plan.
std::string direct_pin(const hhds::Node_class& node);

// Which implementation each operation gets, as "key=recipe,...". The key of an operation is the name its instance has
// in the mapped hierarchy, "@module" when the operation is a whole module (a register file, a one-operator module),
// "memory" for every other register file and "*" for every operation left. Recipes of an operator, smallest first:
//   smallest  the smallest generated circuit (an operator: ripple; the default)
//   ripple    paired cells with a ripple carry
//   carryN    paired cells in groups of N bits (1 to 16), each group's carry from a lookahead tree
//   fastest   the fastest generated circuit (an operator: carry1)
//   logic     no generator: the mapper covers the operation with the logic around it
// A register file is generated unless its recipe is logic: fastest builds its fastest circuit, any other its smallest.
class Plan {
  std::map<std::string, std::string, std::less<>> choice;

public:
  static constexpr std::string_view kRipple = "ripple", kLogic = "logic", kCarry = "carry", kMemory = "memory", kSmallest = "smallest", kFastest = "fastest";
  Plan() = default;
  // Throws std::invalid_argument on a malformed entry.
  explicit Plan(std::string_view text);
  // The entry of `key`, else of its family, else of "*".
  [[nodiscard]] std::string_view recipe(std::string_view key, std::string_view family = "*") const;
  // Bits per lookahead group, 0 for a ripple carry (also `smallest`); `fastest` is one-bit groups.
  static unsigned group(std::string_view recipe);
};

// One mapping invocation owns the claims. A declined request leaves the generic
// lowering intact. A claimed memory must be consumed before the design escapes.
class Generator {
  std::shared_ptr<const tmap::Match_library> tech;
  std::optional<liberty::Dff_cell> flop;
  Stage half, full;
  bool products;
  Plan plan;
  std::map<std::string, Register_file> memories;
  // What extraction recorded on the module, else the plan's entry for it.
  std::string recipe_of(const partition::Region_body& region) const;

public:
  Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult, Plan choices = {});
  void extract(synth::Prepared_design& design) const;
  // Keep an eligible operation intact on the USYN logical round trip.
  bool defer(const partition::Region_body& region) const;
  // `memory` is the specialized node the module holds; `source` the original one, which carries the source attributes.
  bool claim(std::string_view name, const hhds::Node_class& memory, const hhds::Node_class& source);
  bool build(const partition::Region_body& region, std::vector<synth::Region_qor>& report);
  bool pending() const { return !memories.empty(); }
};
}  // namespace livehd::ware
