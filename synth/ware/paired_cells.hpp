// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "liberty_dff.hpp"
#include "pass/liberty/timing_model.hpp"

namespace livehd::tmap {

// A two-output combinational master. Each lane records precisely the physical pins that affect that result.
enum class Lane_kind { buffer, inverter, nand2, nor2, general };
struct Lane {
  std::string output;
  Lane_kind kind;
  std::vector<unsigned> pins;
  double max_fanout = 0;
  uint64_t truth = 0;  // physical input order, including pins used only by the companion
  bool fits(size_t count) const { return max_fanout <= 0 || count <= max_fanout; }
};
struct Paired_cell {
  std::string name;
  double area;
  std::vector<std::string> inputs;
  std::array<Lane, 2> lanes;
};
std::vector<Paired_cell> paired_cells(const std::string& text, const liberty::timing::Library* timing, bool general = false);

std::shared_ptr<hhds::GraphIO> declare_pair(hhds::GraphLibrary& library, const Paired_cell& pair);

struct Pair_stats {
  unsigned candidates = 0, buffers = 0, logic = 0;
  double saved = 0;
  bool reverted = false;
  std::string_view lost;   // what was worse with the pairs then: setup, hold, electrical or unsupported
  float wns = 0, tns = 0;  // with the pairs, also when they were reverted
  double design_area = 0;
};

struct Pair_options {
  bool timing = true;
  bool buffers = true;
  bool logic = true;
  unsigned max_fanout = 0;
  std::function<bool(const Paired_cell&)> available;
};
}  // namespace livehd::tmap
