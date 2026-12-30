// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

#include "hhds/graph.hpp"

namespace livehd::synth {
// Source sites of the instances of one ware module, by module name. A ware
// module is shared by every operation of the same shape, so its body has no
// single source line; the instances in the parents do. Tuning reports use these
// to say WHERE a learned choice would be pinned. Informational only (it never
// changes a result); filled by build_ware_modules, one entry per distinct line.
std::vector<hhds::Source_span> ware_sites(std::string_view module);

// A direct mapper can request only the arithmetic operators it can bind,
// including small sums below the generic exploration threshold. The recipe is part
// of the module's identity: equal shapes with equal recipes share one module. The
// instance name identifies the operation in the mapped hierarchy.
struct Direct_ware {
  std::string recipe, instance;
  bool source = false;  // the recipe takes the source policies of the operation into account: they do not keep it in place
  bool asked = false;   // by the operation's own ::[synth.ware.direct]: also when it only computes the amount of a word select
};
using Direct_arithmetic = std::function<std::optional<Direct_ware>(const hhds::Node_class&)>;
// The recipe build_ware_modules recorded on a module, empty without one.
std::string ware_recipe(const hhds::Graph& module);
// Move each large operator (adders, multipliers, dividers, wide comparisons and runtime shifts, or what `direct` accepts)
// into a module of its own, specialized by all operand/result widths and signs.
// Constants and source section options belong to the specialization as well.
// What computes the amount of a word select (`index*scale + bias`) stays in place for
// that select, which only then shows which bits it reads or writes. Its other readers get the module.
// The section COLOR is part of the identity only for a color with its own
// options (an embedded coloring_info region_opts entry, or one listed in
// `option_colors` -- the CLI region_opts keys): color numbers shift when an
// edit adds or removes a region, and naming every width specialization after
// one would rename the callee of every unrelated instance.
//
// A shifter's data operand whose parent
// provably drives some bits with 0 (a lane placed by a constant left shift, a
// value narrower than the port) is cleared on those bits INSIDE the module, so
// the mapper sees the constants the module boundary would otherwise hide (only when at
// least an eighth of the operand's bits are provably 0). The
// cleared-bit pattern is part of the module's identity.
std::vector<std::shared_ptr<hhds::Graph>> build_ware_modules(const std::vector<std::shared_ptr<hhds::Graph>>& graphs, const std::set<int>& option_colors = {},
                                                             const Direct_arithmetic& direct = {});
}  // namespace livehd::synth
