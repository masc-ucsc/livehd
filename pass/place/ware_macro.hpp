// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "dreamplace/native/placement.hpp"

namespace livehd::placement::place_impl {
// Seed the joint macro legalizer with nonoverlapping rows. Preserve the GP
// coordinates if the layout, obstacles or individual boxes prevent a fit.
bool seed_macro_rows(DreamPlace::native::Design& frame);

// The movable prefix contains temporary WARE blocks only, each with zero halo.
// Retain all fixed anchors. On failure preserve the input for full legalization.
bool clear_ware_overlaps(DreamPlace::native::Design& frame);
}  // namespace livehd::placement::place_impl
