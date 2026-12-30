// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "hhds/graph.hpp"

// Bit-level facts about word-level values, used where a boundary would
// otherwise hide them: pass.specialize carries them across instance boundaries
// for every flow (compile, sim, synth), and synthesis across its colors, a
// lowered memory and an extracted ware shifter. The parent knows that part of
// an input is provably constant, the body on the other side does not.
// (Namespace kept from its first home in pass/synth.)
namespace livehd::synth::bit_facts {

// Which bits of a value are provably 0 and which are provably 1 (never both).
struct Known {
  std::vector<bool> zero, one;
};

// What the structure of a graph says about the bits of its values: constants, bitwise cells, windows, lanes, shifts by one of a
// few amounts, the arms a select can reach, the low bits of sums and products, comparisons that a known bit decides. It reads
// through instance outputs into their definitions. Registers and memories are unknown, and so is every shape that is not
// listed: a miss costs a fold, nothing else. The value is the integer that the readers of the pin see, so an unsigned one is 0
// above its width and a negative one is 1 there.
//
// Both polarities come from one walk, because the bits of a Xor, a Not or a sum need both.
//
// The object keeps what it finds, for the next question. The graphs may not change meanwhile.
class Facts {
public:
  Facts() = default;
  // For the values of a definition as one instance of it sees them: the inputs are what `instance` drives them with.
  explicit Facts(const hhds::Node_class& instance);

  // The bits [0, width) of the value `pin` drives. One question looks into a bounded number of pins.
  [[nodiscard]] Known known(const hhds::Pin_class& pin, int width);

private:
  using Pins = std::vector<hhds::Pin_class>;
  Known value(const hhds::Pin_class& pin, int width);
  Known remembered(const hhds::Pin_class& pin, int width);
  Known compute(const hhds::Pin_class& pin, int width);
  Known bitwise(Ntype_op op, const Pins& in, int width);
  Known product(const Pins& in, int width);
  Known equal(const Pins& in, int width);
  Known one_of(const hhds::Pin_class& select, const Pins& arms, int width);
  Known shift(const hhds::Pin_class& a, const hhds::Pin_class& b, int width, bool left);
  Known instance_output(const hhds::Pin_class& pin, int width);

  // The instances the walk is inside of, outermost first, each with a number for the whole path to it. Two paths to one
  // definition are two sets of facts, because its inputs differ.
  struct Step {
    hhds::Node_class instance;
    uint32_t id;
  };
  std::vector<Step> path_;
  uint32_t paths_ = 0;
  // Pins of two graphs can compare equal, and outside of all instances the graph may be any.
  using Key = std::tuple<uint32_t, const hhds::Graph*, hhds::Pin_class>;
  [[nodiscard]] Key key_of(const hhds::Pin_class& pin) const { return {path_.empty() ? 0U : path_.back().id, pin.get_graph(), pin}; }
  absl::flat_hash_map<std::tuple<uint32_t, const hhds::Graph*, hhds::Node_class>, uint32_t> path_of_;  // the path outside, the instance
  absl::flat_hash_map<Key, Known> memo_;
  absl::flat_hash_set<Key> active_;  // being worked out: to meet one again is a combinational loop
  int budget_ = 0, depth_ = 0;
  bool cut_ = false;  // a limit or a loop hid something: the result holds, but another question may find more
};

// One question. Its zeros alone, or both polarities.
[[nodiscard]] std::vector<bool> known_zero_bits(const hhds::Pin_class& pin, int width);
[[nodiscard]] Known known_bits(const hhds::Pin_class& pin, int width);

// As above, for a `pin` inside a definition that every node of `instances` (Sub nodes in the parents) instantiates:
// an input of the definition reads what each instance drives it with, and a bit is known zero only when it is at
// every instance. With no instances the definition's inputs are unknown (the plain query).
[[nodiscard]] std::vector<bool> known_zero_bits(const hhds::Pin_class& pin, int width, const std::vector<hhds::Node_class>& instances);

// `driver` with its known bits spelled out: `(driver & keep) | ones`, where keep clears every known bit; the plain
// constant when every bit is known. `known` must be `known_bits(driver, w)` for the declared width w of the driver.
[[nodiscard]] hhds::Pin_class known_pin(hhds::Graph& g, const hhds::Pin_class& driver, const Known& known);

// `driver & mask` as a new And cell in `g`, where bit i of the constant mask is `keep[i]`, for every bit i of the declared
// width; stamped with the width and sign of `driver`. Every kept bit equals the driver's; each cleared bit reads 0, so the
// mapper's bit-level dead-logic drop removes whatever only fed it. The highest bit of a signed driver stands for all above it.
// `color` (>= 0) puts the cell in that synthesis region, so it is mapped together with the logic it feeds.
[[nodiscard]] hhds::Pin_class mask_pin(hhds::Graph& g, const hhds::Pin_class& driver, const std::vector<bool>& keep, int color = -1);

// The text of `keep` as a hex string, for a module descriptor.
[[nodiscard]] std::string mask_text(const std::vector<bool>& keep);

}  // namespace livehd::synth::bit_facts
