// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "bit_facts.hpp"
#include "hhds/graph.hpp"

// Which bits of a word-level value are only wires: bits of other values, and constants. The next state of a wide record is
// mostly the old state, because one field was written; whoever sees the two words without that sees unrelated bits.
namespace livehd::synth::bit_sources {

// Consecutive bits of a value.
struct Run {
  int lo = 0, width = 0;  // of the value
  hhds::Pin_class from;   // the value they are bits of. Invalid: they are the constant `at`, 0 or 1
  int at = 0;             // the bit of `from` that bit `lo` is
  bool repeat = false;    // the others are that same bit, like the copies of a sign, and not the ones that follow it
  [[nodiscard]] int source(int bit) const { return repeat ? at : at + bit - lo; }
};
using Runs = std::vector<Run>;

// Follows lanes, windows, shifts by a constant, sign extensions, masks with known bits and choices between equal bits. What
// any other cell computes is its own source, and so are the outputs of registers, memories and instances. The object keeps
// what it finds, also after a rewrite, as long as every pin keeps its value.
class Sources {
public:
  explicit Sources(bit_facts::Facts& facts) : facts_(facts) {}

  // The bits [0, width) of the value `pin` drives, lowest first and without a gap. A bit that is no other value's is bit i of
  // `pin` itself.
  [[nodiscard]] Runs of(const hhds::Pin_class& pin, int width);

private:
  [[nodiscard]] Runs window(const hhds::Pin_class& pin, int lo, int hi) const;
  [[nodiscard]] std::optional<Runs> wires(const hhds::Pin_class& pin, int width) const;
  [[nodiscard]] Runs work_out(const hhds::Pin_class& pin);

  bit_facts::Facts& facts_;
  absl::flat_hash_map<hhds::Pin_class, std::optional<Runs>> found_;  // over the declared width; empty while its operands are worked out
  size_t runs_ = 0;
};

}  // namespace livehd::synth::bit_sources
