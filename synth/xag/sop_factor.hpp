// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <compare>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "xag.hpp"

namespace livehd::xag {

// A product: a bit per input that it needs at 1 and at 0. Without bits it is the constant 1.
struct Cube {
  uint16_t ones = 0, zeros = 0;
  bool operator==(const Cube&) const = default;
  auto operator<=>(const Cube&) const = default;
};

// A sum of products of the table that needs every product and every literal in it (Minato and Morreale). Nothing when it
// has more than `max_cubes` products or the work ends.
std::optional<std::vector<Cube>> irredundant_cover(const Truth_table& table, uint32_t max_cubes, Budget& work);

// The cover as gates over `leaves`, factored algebraically: common literals go outside, and a product of two sums is
// built from the sums. The gates of a wide AND or OR come from the ones that are there and `live`, as far as possible.
Xsignal build_factored(Xag& graph, std::span<const Cube> cover, std::span<const Id> leaves, const std::function<bool(Id)>& live);

}  // namespace livehd::xag
