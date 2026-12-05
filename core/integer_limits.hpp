// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

namespace livehd {

// Elaborating a width builds and serializes its bounds, so check this limit
// before materializing the type.
inline constexpr unsigned kMaxIntTypeWidth = 1U << 20;

}  // namespace livehd
