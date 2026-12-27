// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "hhds/graph.hpp"
#include "query.hpp"

namespace lhd {

// One unit for Lean: the design with each property as an output, and each closed
// child (or module with no source) as free inputs.
struct Lean_goals {
  struct Item {
    std::string port;
    std::string name;  // `kind.name`, or the place of a plain assertion
    std::string loc;
    std::string instance;
    bool assume = false;
  };
  std::vector<Item> items;
  std::string reset;  // input, empty when no register has one
  bool reset_low = false;
  std::shared_ptr<hhds::GraphLibrary> library;
  std::shared_ptr<hhds::Graph> graph;
};

[[nodiscard]] Lean_goals lower_lean_goals(const std::shared_ptr<hhds::Graph>& top);

// The result of a goal -> its name in Lean.
using Lean_names = std::map<const livehd::lec::Prop_result*, std::string>;

// The output of the lowered unit that carries each goal of `r`.
[[nodiscard]] std::map<const livehd::lec::Prop_result*, std::string> lean_goal_ports(const Lean_goals& goals, const livehd::lec::Verify_result& r);

// `<base>_Goals.lean` beside the exported model: one statement per goal, over
// the runs of the model from reset. Returns its path.
std::string write_lean_goals(const Lean_goals& goals, const livehd::lec::Verify_result& r, const std::string& unit, const std::string& dir, int reset_cycles,
                             Lean_names& names);

// Runs `lean` on the exported files and on `proofs`, a Lean file with a theorem of
// the same name for each goal it closes. Returns those goals, with the axioms
// each proof uses beyond the ones of Lean itself.
[[nodiscard]] std::map<const livehd::lec::Prop_result*, std::vector<std::string>> check_lean_proofs(const Lean_names& names, const std::string& unit,
                                                                                                    const std::string& dir, const std::string& proofs,
                                                                                                    const std::string& scratch);

}  // namespace lhd
