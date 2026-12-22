// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <map>
#include <memory>
#include <string>

#include "pass/timing/report.hpp"
#include "pass/tmap/design_fanout.hpp"

namespace livehd::ssyn {
namespace fast = timing::fast;
struct Options {
  unsigned windows = 512, slots = 8, inputs = 10, conflicts = 20000, calls = 4096, proposals = 200000;
  unsigned remap = 1;
  unsigned fanout = 0, reset = 0, clock = 0;
  bool choices = true, cones = true, virtual_buffers = false;
  std::string search = "depth";
};
struct Result {
  unsigned windows = 0, commits = 0, calls = 0;
  std::string json;
};
// The delay target of a remap, as a part of the clock period: the rest is
// for the setup time, the wires and the sizing the cover does not see.
inline constexpr double kRemapTarget = 0.8;
struct Score;
// Timing of a mapped design, and the regions its failing paths cross with the
// measured arrival of their late input bits, in inverter delays.
struct Late_regions {
  std::shared_ptr<const Score> score;
  double period = 0;  // zero with several clocks
  double target = 0;  // delay target of a remap in ps, from the longest clock
  std::map<std::string, std::map<std::string, uint32_t>> inputs;
};
Late_regions late_regions(hhds::GraphLibrary& library, const std::string& top, const fast::Report_inputs& in, const tmap::Match_library& cells,
                          const Options& options, double window_percent);
bool prefers(const Late_regions& next, const Late_regions& base);
std::pair<float, float> slack_of(const Late_regions& r);  // worst, total
double area_of(const Late_regions& r);
Result optimize(hhds::GraphLibrary& library, const std::string& top, const fast::Report_inputs& in, const tmap::Match_library& cells, const Options& options);
}  // namespace livehd::ssyn
