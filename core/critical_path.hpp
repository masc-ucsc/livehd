// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cmath>
#include <concepts>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>

// Tolerances, margins and targets of the setup and hold slack are shares of the critical path delay. The same rule then means the same
// at every clock and in every technology. A few picoseconds are nothing at one clock and a tenth of the period at another.
// No dependency: any layer may include it.
namespace livehd::timing {

// How long the slowest setup path takes: the period of the clock that captures it less its slack, which is more than the period when it
// fails. Both in one unit. Without a path (infinite slack) it is the period. Without a period it is `unconstrained`: a caller that knows
// the longest delay gives that, and otherwise the shares are 0 and a decision has no slack to compare anyway.
template <std::floating_point T>
[[nodiscard]] T critical_path_delay(T period, T worst_slack, T unconstrained = 0) {
  if (!std::isfinite(period) || period <= 0) {
    return unconstrained;
  }
  // A path that may take several periods can have more slack than one period, and its delay does not follow from these two numbers.
  return std::isfinite(worst_slack) && worst_slack < period ? period - worst_slack : period;
}

// Options always give a percentage. The placement selector can also hold an already resolved delay internally.
struct Relative_delay {
  double value = 0;
  bool percent = false;

  [[nodiscard]] static constexpr Relative_delay share(double percent) { return {percent, true}; }
  // Finite numbers only. The caller judges the sign.
  [[nodiscard]] static std::optional<Relative_delay> parse(std::string_view text) {
    Relative_delay out = share(0);
    if (text.ends_with('%')) {
      text.remove_suffix(1);
    }
    const std::string number(text);
    char* end = nullptr;
    out.value = std::strtod(number.c_str(), &end);
    // strtod skips leading spaces, which are no part of a number here.
    if (number.find_first_of("+-.0123456789") != 0 || end != number.c_str() + number.size() || !std::isfinite(out.value)) {
      return std::nullopt;
    }
    return out;
  }
  [[nodiscard]] constexpr double ps(double critical_path_ps) const { return percent ? value / 100 * critical_path_ps : value; }
  // As the option gives it: for reports, and for the identity of a saved result.
  [[nodiscard]] std::string str() const { return std::format("{}{}", value, percent ? "%" : ""); }
  friend constexpr bool operator==(const Relative_delay&, const Relative_delay&) = default;
};

}  // namespace livehd::timing
