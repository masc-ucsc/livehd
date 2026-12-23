// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <functional>
#include <map>
#include <string_view>

#include "lnast_ranges.hpp"

namespace upass {

// Recognize the front end's [index, index + constant) test slice.
std::optional<unsigned> indexed_test_width(const Lnast& ln, Lnast_nid stmt, Lnast_nid lo, Lnast_nid hi);

struct Test_ranges {
  std::map<std::string_view, Bounded_integer, std::less<>> storage;
  std::map<std::string_view, Lnast_nid, std::less<>> unbounded_carries;
};

// DUT bindings supply ranges for operations whose types are resolved from the
// prepared design. The analysis itself only reads LNAST and integer ranges.
using Bound_test_operand = std::function<std::optional<Bounded_integer>(Lnast_nid)>;
Test_ranges analyze_test_ranges(const Lnast& ln, const Bound_test_operand& external_range);

}  // namespace upass
