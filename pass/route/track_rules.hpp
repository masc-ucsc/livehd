// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "inou/lefdef/routing_rules.hpp"

// What the rules of a layer ask of default-width wires that lie on tracks, found by trying pairs of wires on the rule
// oracle. The track router keeps these few distances instead of asking the oracle about every piece it tries: a rule of a
// pair of wires shows up in one of them, or in `broken`.
namespace livehd::routing {
struct Wire_grid {
  std::string layer;
  bool horiz = false;
  int width = 0, pitch = 0;  // of the wires, and between the nearest two tracks
  int spacing = 0;           // the ordinary spacing of the wires
  int shortest = 0;          // the shortest wire the router makes
  int grid = 1;              // manufacturing grid
  int masks = 1;             // neighbouring tracks take turns on this many masks
  int64_t dbu = 1000;
};
struct Track_rules {
  int ends = 0;       // gap between two line ends on one track
  int facing = 0;     // line ends on neighbouring tracks that face each other: this far apart ...
  int overlap = 1;    // ... or past each other by this much
  int step = 0;       // line ends on neighbouring tracks that point the same way: this far apart ...
  bool level = true;  // ... or level
  // Pairs of wires that break a rule wherever their ends are, with the rule. The router makes them all the same.
  std::vector<std::string> broken;
};
// All zero when the oracle has no answer for the layer (Signal_metal_rules::unusable).
Track_rules track_rules(const physical::Signal_metal_rules&, const Wire_grid&);
// The pad of a via that sticks out beside its wire, and metal on the next track: along the wires the two edges that face each
// other are `apart`, or the shapes are beside each other for `overlap` at least.
struct Pad_gap {
  int apart = 0, overlap = 1;
  bool any() const { return apart > 0 || overlap > 1; }
  // Whether [alo, ahi] and [blo, bhi] along two neighbouring tracks are.
  bool ok(int64_t alo, int64_t ahi, int64_t blo, int64_t bhi) const {
    const auto legal = [this](int64_t gap) { return gap >= apart || gap <= -int64_t(overlap); };
    return legal(blo - ahi) && legal(alo - bhi);
  }
};
struct Pad_rules {
  Pad_gap line_end, pad;            // from a pad to the end of a wire, and to another such pad
  std::vector<std::string> broken;  // as in Track_rules, from a pad to metal that is more than one track away
};
constexpr int never_beside = 1 << 28;  // Pad_gap::overlap of a pad that leaves no room for metal on the next track
// `pads` are the pads of the vias of the layer, relative to the via. A wire goes on for `ext` past a via at least.
Pad_rules pad_rules(const physical::Signal_metal_rules&, const Wire_grid&, std::span<const physical::Rect> pads, int ext);
}  // namespace livehd::routing
