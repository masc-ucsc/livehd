// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <functional>
#include <map>
#include <span>
#include <string_view>

#include "physical.hpp"

namespace livehd::physical {
// True when the union of the positive-area input rectangles covers the query.
bool rect_union_covers(const Rect& query, std::span<const Rect> rectangles);

// Exact rectangular geometry in floorplan DBU. This is geometric decoding,
// not a DRC/legal-access verdict. Unsupported or unrepresentable geometry throws.
// Via coordinates are local to the via origin, including DEF ORIGIN/OFFSET and
// the path orientation; callers translate them to the path's current point.
std::vector<Shape> generated_via_geometry(const Generated_via&, const Technology&);
std::vector<Shape> via_geometry(const Technology& tech, const Floorplan& fp, const Route_via& via);
// Decoded vias keyed by via name and orientation, reusable across the nets of one
// floorplan so each placement does not decode and copy its shapes again. Entries
// depend only on the technology, the floorplan DBU and the DEF VIAS; a use with a
// different technology, DBU or VIAS array drops them. The VIAS array is recognized
// by address and size only, so the caller must not change fp.vias at all (in place
// or by assigning another list) while reusing a cache. One cache per thread.
class Route_via_cache {
public:
  Route_via_cache() = default;
  // Entry::metals points into the entry's own shapes: a copy would point into the
  // source cache. Moving keeps the map nodes, so the pointers stay valid.
  Route_via_cache(const Route_via_cache&) = delete;
  Route_via_cache& operator=(const Route_via_cache&) = delete;
  Route_via_cache(Route_via_cache&&) = default;
  Route_via_cache& operator=(Route_via_cache&&) = default;

  struct Entry {
    std::vector<Shape> shapes;
    // The distinct routing-metal layers of the via; metal_count stops at 3.
    std::array<const std::string*, 2> metals{};
    size_t metal_count = 0;
    Rect bounds;
  };
  // Drops every entry unless the cache was last used with the same frame.
  void prepare(const Technology&, const Floorplan&);
  // Decodes on the first use of a via name and orientation; failures are not cached.
  const Entry& get(const Technology&, const Floorplan&, const Route_via&);

private:
  struct Less {
    using is_transparent = void;
    template <class A, class B>
    bool operator()(const A& a, const B& b) const {
      const std::string_view x(a.first), y(b.first);
      return x < y || (x == y && a.second < b.second);
    }
  };
  const Technology* tech_ = nullptr;
  int64_t dbu_ = 0;
  const Via* vias_ = nullptr;
  size_t via_count_ = 0;
  std::map<std::pair<std::string, Orientation>, Entry, Less> entries_;
};
// Visit wires and patches in placed DBU, and each via as a group of oriented local
// shapes plus its placement point. The spans are valid only during the callback.
// A null via_cache decodes the vias of this net only.
void visit_route_pieces(const Technology&, const Floorplan&, const Net&, const std::function<void(const Shape&)>& metal,
                        const std::function<void(std::span<const Shape>, const Route_point&)>& via, bool special = false,
                        const Route_width_rules* trial_rules = nullptr, Route_via_cache* via_cache = nullptr);
// Trial rules supplement installed rules without modifying the frame. A conflicting
// definition is rejected, even if the route does not reference it.
// Stream in the same order as route_geometry without retaining a whole net's
// decoded shapes. Visitor exceptions propagate; the caller owns any partial state.
void visit_route_geometry(const Technology&, const Floorplan&, const Net&, const std::function<void(const Shape&)>&, bool special = false,
                          const Route_width_rules* trial_rules = nullptr, Route_via_cache* via_cache = nullptr);
std::vector<Shape> route_geometry(const Technology& tech, const Floorplan& fp, const Net& net, bool special = false,
                                  const Route_width_rules* trial_rules = nullptr, Route_via_cache* via_cache = nullptr);
// Opt-in exact set union for one net/ownership group; does not change route decoding.
// On known H/V routing layers, merge only equal transverse intervals whose
// preferred-axis intervals overlap or touch. No tolerance, widening or gap filling.
// Cuts and unknown/undirected layers remain separate, including duplicate shapes.
// Output is maximal under this merge rule and sorted by (layer, xl, yl, xh, yh).
// Nonfinite, empty or inverted rectangles throw; this is not a DRC verdict.
std::vector<Shape> coalesce_route_metal(const Technology&, std::span<const Shape>);
// Ordinary-net path inverses of route_geometry: a flush (zero-extension) wire on
// the centerline of an integral rectangle, and one via placed from a lower layer.
Route_path         flush_wire_path(const Shape& metal, bool horizontal, std::string taper_rule = {});
Route_path         via_path(const std::string& lower_layer, int64_t x, int64_t y, const std::string& via);
}  // namespace livehd::physical
