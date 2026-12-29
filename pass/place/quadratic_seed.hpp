// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <span>

#include "dreamplace/native/placement.hpp"

namespace livehd::placement {
// Bound-to-bound wirelength relaxation on movable standard cells before global placement. With move_macros the
// movable (not legalization-fixed) macros join the relaxation; otherwise every macro is an anchor. Fixed nodes and
// terminals never move; macro overlap and halos are left to the macro legalizer. A positive clock_cohesion also
// relaxes the masked (pre-CTS clock/reset distribution) nets of at most clock_cohesion_pins pins with that net weight,
// not divided by the degree, so a gated register bank and its clock gate stay together instead of each flop following
// its own data pin; global placement still ignores those nets. The critical pin pairs of design.pin_timing pull on each
// other as they do in global placement, on top of their nets.
inline constexpr int quadratic_seed_cohesion_pins = 64;
// A nonempty anchors mask has one entry per movable node. Hold marked
// coordinates only for this initialization, leaving GP mobility unchanged.
void quadratic_seed(DreamPlace::native::Design& design, unsigned rounds, bool move_macros = false, double clock_cohesion = 0,
                    std::span<const std::uint8_t> anchors = {});
}  // namespace livehd::placement
