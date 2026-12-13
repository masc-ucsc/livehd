// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "lnet.hpp"

namespace livehd::usyn {
std::optional<synth::Lnet> depth_choices(const synth::Cut_choices::Truth& truth, std::span<const float> arrivals, uint64_t& credits);
}
