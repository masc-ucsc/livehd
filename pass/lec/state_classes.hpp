// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cvc5/cvc5.h>

#include <cstddef>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"

namespace livehd::lec {
// A register that may hold the value of another one all the time.
struct State_member {
  std::string key;
  cvc5::Term state;  // the symbol of its current value
  cvc5::Term next;
  bool paired;  // the other design has it too
  size_t cls;   // registers of different classes are never equal; 0..n-1
};

// Splits the classes until the next states of the members of one class are the same term when every state symbol is read as its class (at
// most `max_rounds` times; every caller proves the result). Linear in the terms per round.
void refine_state_classes(std::vector<State_member>& members, int max_rounds = 32);

// key of each member that is not paired -> key of the first paired one of its final class
absl::flat_hash_map<std::string, std::string> state_partners(std::vector<State_member> members);
}  // namespace livehd::lec
