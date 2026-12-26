// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <functional>

#include "hhds/graph.hpp"
#include "lnet.hpp"

namespace livehd::synth {

// What the logic of a network costs: its area times its delay.
using Unknown_pricer = std::function<double(const Lnet&)>;
// The number of two-input gates times their depth.
[[nodiscard]] double gate_price(const Lnet& net);

struct Unknown_choice_stats {
  uint64_t nets = 0;     // shared nets resolved
  uint64_t zero = 0;     // ? = 0
  uint64_t data = 0;     // ? = the data of one writer
  uint64_t mux = 0;      // ? = the data that a priority mux of the writers picks
  uint64_t inverse = 0;  // the complement of the side that is 1 where a writer drives a 0
};

// Resolves the nets with several writers, `value ^ (u & ?)`, where u marks the bits that no writer drives or that two
// drive apart. One choice serves the whole net, so all its readers see the same bits. The net becomes the cheapest of
//   - the value alone (? = 0),
//   - the data of one writer,
//   - a priority mux of up to four writers,
//   - the complement of what u compares the value with, or of an operand of u.
// All but the first need a proof that they equal the value wherever u is 0: each bit is evaluated for all values of the
// at most 16 enables and data bits it reads. Without one, or when an Xor of more than eight values reads the net, the
// net takes ? = 0. Every other ? of the graph stays.
//
// `price` gets a network with one output per bit of the net, for the low 64 bits. Of equal prices the fewer inputs win,
// then the value alone.
Unknown_choice_stats choose_unknown_nets(hhds::Graph& graph, const Unknown_pricer& price = gate_price);

}  // namespace livehd::synth
