// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "query.hpp"

namespace lhd {

// Accounting of the formal contracts in one `lhd formal verify` run
// (docs pyrope/16-formal_contracts): which proofs rest on a promise nobody kept,
// and the sign-off decision.

// The promise of a closed unit that `p`, a fact taken from its wall, rests on.
enum class Wall_fact { none, proven, open, missing };
[[nodiscard]] Wall_fact wall_fact(const livehd::lec::Verify_result& r, const livehd::lec::Prop_result& p);

// Names the goals of closed units that are not proven while a caller uses them.
void print_conditional(const livehd::lec::Verify_result& r);

// Goals proven in Lean, with the axioms to report for each.
using Lean_proofs = std::map<const livehd::lec::Prop_result*, std::vector<std::string>>;

// `--set formal.signoff=true`: every goal is proven, or waived by name in
// `waivers`; what the result rests on is one list, on stdout and in
// `json_path`. Returns why the run is not signed off, empty when it is.
// `consistency`, when given, lists each difference between the routes that run
// the exported unit (`formal.consistency`, lhd_formal_replay.hpp), and
// `consistency_run` says what was run: a difference leaves the sign-off open.
[[nodiscard]] std::string sign_off(const livehd::lec::Verify_result& r, std::string_view top, const std::string& waivers, const std::string& json_path,
                                   const Lean_proofs& lean, const std::vector<std::string>* consistency = nullptr, const std::string& consistency_run = {});

}  // namespace lhd
