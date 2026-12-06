// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace livehd::sim {
// Execute one DUT instance's serialized simulation-only initial program.
// Replay suppresses display output. Assertions and fatal errors still propagate.
void run_sv_initial(std::string_view program, const std::vector<std::string>& tokens, std::set<std::string>& consumed, bool quiet);
}  // namespace livehd::sim
