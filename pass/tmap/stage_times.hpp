// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

#include "match_library.hpp"
#include "pass/timing/engine.hpp"

// A net with other buffers, wires and loads than it has. Those who plan repeaters and trees look at many ways to build one before
// the timer sees the best of them.
namespace livehd::tmap {

// The rising and the falling edge of a signal in one place: when it comes and how long it takes, ps.
struct Edges {
  std::array<float, 2> at{}, slew{};
  [[nodiscard]] float latest() const { return std::max(at[0], at[1]); }
  [[nodiscard]] float slowest() const { return std::max(slew[0], slew[1]); }
};

// A buffer of the library.
struct Strength {
  uint32_t gate = 0;                   // in the Match_library
  uint32_t type = 0, in = 0, out = 0;  // in the timing netlist
  float cap = 0, area = 0;             // of the input, fF, and um2
  float max_load = 0, max_slew = 0;
};
// Those that the library has a delay for, in the order of Match_library::sizes().
std::vector<Strength> buffer_strengths(const timing::fast::Cell_types& types, const Match_library& cells);

// How an edge passes a wire and a buffer.
class Stage_times {
public:
  explicit Stage_times(const timing::fast::Cell_types& types) : types_(types), wire_(types.slew_measure(0)) {}
  [[nodiscard]] Edges along(Edges e, float tau_ps) const;
  [[nodiscard]] Edges through(const Strength& s, const Edges& in, float load_ff) const;

private:
  const timing::fast::Cell_types& types_;
  timing::fast::Wire_response wire_;
};

// The driver of a net, with another load than it has now. The arc that sets each edge now goes on to do so.
class Net_driver {
public:
  Net_driver(const timing::fast::Engine& engine, const timing::fast::Netlist& netlist, uint32_t pin);
  [[nodiscard]] float max_load() const { return max_load_; }
  // ps of delay per fF, around this load.
  [[nodiscard]] float drive(float load_ff) const { return (with(1.5F * load_ff).latest() - with(load_ff).latest()) / (.5F * load_ff); }
  [[nodiscard]] Edges with(float load_ff) const;

private:
  struct Limiting {
    uint32_t delay = timing::fast::no_index, out = timing::fast::no_index;
    float slew = 0, now = 0;
  };
  const timing::fast::Engine& engine_;
  const timing::fast::Cell_types& types_;
  uint32_t cell_;
  bool port_;
  float load_, max_load_;
  Edges now_;
  std::array<Limiting, 2> arcs_{};
};

// The load of a pin, fF, and what the library allows there.
float pin_load(const timing::fast::Engine& engine, const timing::fast::Netlist& netlist, uint32_t pin);
float pin_max_slew(const timing::fast::Netlist& netlist, uint32_t pin);
// Whether the driver of a net has too much of a load, or an edge at one of its readers is too slow.
bool beyond_limits(const timing::fast::Engine& engine, const timing::fast::Netlist& netlist, uint32_t net);

}  // namespace livehd::tmap
