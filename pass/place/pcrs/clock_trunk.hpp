// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include "pass/place/pcrs/clock_ways.hpp"

namespace livehd::pcrs {
// An input at the end of a clock trunk: that of a leaf buffer.
struct Trunk_pin {
  struct Size {
    double cap_ff = 0;
    double max_slew_ps = 0;             // 0: it has no limit
    double delay_ps = 0, area_um2 = 0;  // from the pin on, and what this size takes
    bool operator==(const Size&) const = default;
  };
  double x_um = 0, y_um = 0;
  double weight = 1;          // what the arrival counts against that of the others
  std::vector<Size> sizes{};  // one of them has to be chosen
  bool operator==(const Trunk_pin&) const = default;
};
struct Trunk_model {
  std::span<const Clock_driver> drivers;
  std::array<double, 4> rc{};                      // horizontal R,C and vertical R,C per micron
  size_t fanout = 0;                               // the most inputs that a stage may drive
  double max_slew_ps = 0;                          // the largest transition a stage may deliver, besides the limits of the library; 0: none
  double area_price = 0;                           // what a square micron of buffers costs, in ps at a pin of weight 1
  double reference_slew_ps = 0, slew_gain = 0;     // what each ps of a transition above the reference adds to the delay behind an input
  std::function<double(double x, double y)> room;  // the largest Clock_driver::side_um that has room at a place
  // What drives the trunk, what else it has to drive, and how many inputs it may drive without a stage beside it.
  Clock_driver source{};
  double source_ff = 0;
  size_t source_inputs = 0;
  std::span<const Clock_source::Size> source_sizes{};  // the cells that can take its place, each at its price and that of the area it adds
};
struct Trunk_stage {
  size_t driver = 0, place = 0;  // the place is one of the ways
  std::vector<size_t> pins{};    // what it drives: pins of the trunk
  std::vector<size_t> stages{};  // and stages, all of them before this one
};
struct Trunk {
  std::vector<Trunk_stage> stages{};
  std::vector<size_t> pins{}, roots{};  // the pins and stages that the source drives itself
  std::vector<size_t> sizes{};          // of each pin
  std::optional<size_t> source_size{};  // the one that takes the place of the source
  double cost = 0;                      // the sum below
};
// The stages of a trunk on the given ways. Their number, places and drivers and the sizes of the pins and of the source are chosen
// together, for the least sum of all arrivals times their weights, and of the area at its price. Where ways meet, a branch, or several of
// them together, get a stage of their own when the leaves behind the other ones gain more than they lose. The wires count with their Elmore
// delay (L. van Ginneken, ISCAS 1990), the drivers at their reference transition, and every input with what the transition at the farthest
// one of its net adds to that. Nothing when no legal trunk reaches all the pins. A source that is too weak for any stage beside it still
// gets one, and the caller has to help it.
std::optional<Trunk> plan_trunk(std::span<const Clock_place> ways, std::span<const Trunk_pin> pins, const Trunk_model& model);
}  // namespace livehd::pcrs
