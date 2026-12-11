// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Opt-in techniques of the native mapper that pass.usyn does not carry in synth::Tmap_options yet: `lhd synth` sets
// them (synth.tmap_fanout_cost, synth.tmap_peephole) before it maps, and the `native` technology-mapping provider reads
// them for every region it maps. Both are off unless set. The cone providers of placement never read them.
namespace livehd::tmap {

struct Native_options {
  bool fanout_cost = false;  // Map_options::fanout_cost at the cap of synth.max_fanout
  bool peephole = false;     // Map_options::peephole
};

void set_native_options(const Native_options& options);
[[nodiscard]] Native_options native_options();

}  // namespace livehd::tmap
