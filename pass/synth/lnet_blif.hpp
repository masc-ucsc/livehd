// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <istream>
#include <ostream>
#include <string_view>

#include "lnet.hpp"

namespace livehd::synth {

// The combinational logic of a network as BLIF. The inputs are the inputs of the network and then the output of each
// latch, the outputs are its outputs and then the next state of each latch. Every name is a position in one of those
// tables, because the names of a design can hold characters that BLIF cannot.
void write_blif(const Lnet& net, std::string_view model, std::ostream& out);

// Reads what write_blif() writes: tables that list where they are 1, each after the ones it reads. Registers stay
// inputs and outputs. Throws std::runtime_error for anything else, also for a file that ends early.
Lnet read_blif(std::istream& in);

}  // namespace livehd::synth
