// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <pthread.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace livehd::placement {
using Steiner_location = std::pair<int64_t, int64_t>;
struct Steiner_topology {
  std::vector<Steiner_location> locations;
  std::vector<size_t> terminals;  // Input order, including coincident pins.
  std::vector<std::pair<size_t, size_t>> edges;
};
// Loads FLUTE's compiled-in lookup tables once per process.
void initialize_flute_tables();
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
// The same tree written into `out`, reusing its storage, for callers that build many trees.
void timing_steiner_topology(const std::vector<Steiner_location>& pins, size_t driver, Steiner_topology& out);
// Buffer planning uses rounded placement coordinates and retains terminal order and duplicate pins.
using Point = std::pair<double, double>;
struct Steiner_tree {
  std::vector<Point> points;
  std::vector<std::pair<unsigned, unsigned>> edges;
  std::vector<unsigned> terminals;
};
Steiner_tree steiner_tree(const std::vector<Point>& points);

namespace detail {
// Internal empty-rectangle visibility graph, in deterministic sweep order.
// Locations must be distinct; used by the timing tree and its regression checks.
// The lists are built once and then only read, so they live in one flat array
// (location n owns data[offsets[n], offsets[n + 1])) whose storage a caller can reuse.
struct Timing_neighbors {
  std::vector<uint32_t> offsets;  // one more entry than locations
  std::vector<uint32_t> data;
  size_t size() const { return offsets.empty() ? 0 : offsets.size() - 1; }
  std::span<const uint32_t> operator[](size_t n) const { return {data.data() + offsets[n], data.data() + offsets[n + 1]}; }
};
void timing_neighbors(const std::vector<Steiner_location>& locations, Timing_neighbors& out);
Timing_neighbors timing_neighbors(const std::vector<Steiner_location>& locations);

// One T per thread, made on first use and freed when its thread ends: working storage a function reuses from call to
// call. Deliberately not a C++ thread_local: absl starts each thread's hash-table seeds at the address of a thread_local
// of its own, so a thread_local added ahead of it in the binary moves that address, reorders absl hash tables elsewhere
// and changes placement results.
template <class T>
T& thread_scratch() {
  static const pthread_key_t key = [] {
    pthread_key_t made;
    if (pthread_key_create(&made, [](void* storage) { delete static_cast<T*>(storage); }) != 0) {
      throw std::runtime_error("cannot create per-thread scratch storage");
    }
    return made;
  }();
  auto* storage = static_cast<T*>(pthread_getspecific(key));
  if (storage == nullptr) {
    storage = new T();
    if (pthread_setspecific(key, storage) != 0) {
      delete storage;
      throw std::runtime_error("cannot set per-thread scratch storage");
    }
  }
  return *storage;
}
}  // namespace detail
}  // namespace livehd::placement
