// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace livehd::placement {
using Steiner_location = std::pair<int64_t, int64_t>;
struct Steiner_topology {
  std::vector<Steiner_location>          locations;
  std::vector<size_t>                    terminals;  // Input order, including coincident pins.
  std::vector<std::pair<size_t, size_t>> edges;
};
// Loads FLUTE's compiled-in lookup tables once per process.
void             initialize_flute_tables();
// Geometric FLUTE topology in integer DBU, before track snapping/obstacle
// avoidance. Edges can require a bend. Does not constitute legal metal.
// Up to 1000 distinct locations; invalid/out-of-range input throws.
Steiner_topology steiner_topology(const std::vector<Steiner_location>& pins);
// Driver-aware placement RC tree. Prim-Dijkstra trades shared wire length for
// source-to-sink distance (alpha 0.3), then shares overlapping adjacent edges.
// The geometric router above remains independent of this timing estimate.
// Same coordinate bounds as steiner_topology; driver indexes the input pins.
// Large pathological inputs throw length_error at a work bound, allowing the
// caller to use a spatially partitioned approximation.
Steiner_topology timing_steiner_topology(const std::vector<Steiner_location>& pins, size_t driver);
// Buffer planning uses rounded placement coordinates and retains terminal order and duplicate pins.
using Point = std::pair<double, double>;
struct Steiner_tree {
  std::vector<Point>                         points;
  std::vector<std::pair<unsigned, unsigned>> edges;
  std::vector<unsigned>                      terminals;
};
Steiner_tree steiner_tree(const std::vector<Point>& points);

namespace detail {
// Internal empty-rectangle visibility graph, in deterministic sweep order.
// Locations must be distinct; used by the timing tree and its regression checks.
std::vector<std::vector<size_t>> timing_neighbors(const std::vector<Steiner_location>& locations);
}  // namespace detail
}  // namespace livehd::placement
