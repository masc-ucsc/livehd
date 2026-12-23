// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <charconv>
#include <optional>
#include <string>
#include <string_view>

#include "debug_env.hpp"

namespace livehd::synth {

// Developer comparisons of decoder lowerings. An explicit zero includes every width.
template <debug::Env_name Name>
inline std::optional<unsigned> decoder_threshold() {
  const auto* raw = debug::env<Name>();
  if (!raw) {
    return {};
  }
  const auto* end = raw + std::string_view(raw).size();
  unsigned value = 0;
  const auto [ptr, error] = std::from_chars(raw, end, value);
  if (error != std::errc{} || ptr != end) {
    return {};
  }
  return value;
}

inline std::string decoder_recipe() {
  std::string recipe;
  if (auto width = decoder_threshold<"LHD_DEC">()) {
    recipe += "|dec=" + std::to_string(*width);
  }
  if (auto width = decoder_threshold<"LHD_SHD">()) {
    recipe += "|shd=" + std::to_string(*width);
  }
  return recipe;
}

}  // namespace livehd::synth
