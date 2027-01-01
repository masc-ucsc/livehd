// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace livehd::placement {
// The free area of a frame with fixed macros in it. The macros do not overlap; one may reach out of a box.
struct Free_area {
  using Box = std::array<double, 4>;  // xl, yl, xh, yh in DBU
  using Point = std::array<double, 2>;
  std::vector<Box> obstacles;

  double inside(const Box& box) const;
  Point center(const Box& box) const;
  // How far from the low side of `axis` (from its high side with `high`) the box holds `wanted` free area.
  double reach(const Box& box, int axis, double wanted, bool high = false) const;
};

struct Cut_object {
  double area = 0;                   // room that the object needs
  double load = 0;                   // what the homes divide evenly
  uint64_t bytes = 0;                // bounded per home
  std::array<double, 2> position{};  // first guess
  bool color = true;                 // supplies an independent color for the requested split
  bool macro = false;                // footprint may be large even when the worker load is small
};
struct Cut_net {
  std::vector<int> objects;
  std::optional<Free_area::Box> fixed{};  // bounding box of the ends that do not move
};
struct Cut_home {
  Free_area::Box box{};  // not on the placement lattice
  std::vector<int> objects;
};
// Cut the core into `homes` parts (fewer when there are not enough objects), neighbors next to each other. Every cut goes
// across the longer side of its part and divides the load evenly within a tolerance. Inside that window the objects take the
// side with the shortest wires, each seen at the middle of the free area of its side. `capacity` bounds the bytes of a
// home, 0 is no bound; a home of one larger object exceeds it.
std::vector<Cut_home> cut_core(const Free_area::Box& core, const Free_area& free, int homes, uint64_t capacity, std::vector<Cut_object> objects,
                               const std::vector<Cut_net>& nets);
}  // namespace livehd::placement
