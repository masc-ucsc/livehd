// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "inou/lefdef/routing_connectivity.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
struct Route_rc_pin {
  std::string pin, layer;  // physical label instance:pin and access metal
  int64_t x = 0, y = 0;
};
// Extract a connected resistor tree from actual Manhattan DEF trace extents.
// Splits at wire intersections, via origins and validated physical pin accesses;
// deduplicates collinear overlapping traces and identical via placements.
// Centered RECT landing patches follow their layer's preferred direction.
// Collinear metal is unioned and split at width changes; R scales inversely
// with width and effective C scales with width relative to nominal metal.
// This area-equivalent C approximation is not width/coupling extraction.
// Each wire uses its own layer R/C, distributed as a pi section. This uses
// characterized effective ground capacitance, not coupling extraction. Via
// capacitance is not modeled. A cut-layer override wins over LEF via resistance.
// Missing characterization, multi-cut/generated vias, non-centerline contacts,
// and opens fail explicitly. A metal loop is reduced to its minimum-resistance spanning tree (the parallel path's
// conductance is dropped, capacitance kept); `loops_broken` counts the edges dropped.
// The routed metal centerlines of every net of a floorplan, per line (layer, horizontal, cross coordinate in DBU): spans
// sorted by their low end, with the index of their net in Floorplan::nets. The input of the coupling-aware wire
// capacitance: with Route_technology_rc::coupling_ff_um and these tracks, a wire's capacitance per micron is its layer's
// ground part plus the coupling part times the occupied fraction of its two adjacent tracks (0 to 2). On ASAP7 the
// constant layer C of the platform file is 0.87 to 1.36 times RCX's on routed nets (dense sha3 to sparse liteeth); the
// occupancy model is within 3% on six designs.
struct Route_tracks {
  struct Line {
    std::vector<std::tuple<int64_t, int64_t, uint32_t>> spans;  // lo, hi, net index
    int64_t longest = 0;
  };
  std::map<std::tuple<std::string, bool, int64_t>, Line> lines;
  // The DEF TRACKS step per (layer, horizontal lines): the smallest gap between the layer's track coordinates on that
  // axis (horizontal lines sit on Y tracks), as the router takes it. The adjacent line of a wire is this far away.
  std::map<std::pair<std::string, bool>, int64_t> step;
  // The distance in DBU to the adjacent line: the DEF track step, else the LEF PITCH of the layer (0: unknown layer).
  int64_t adjacent(const physical::Technology&, int64_t dbu, const std::string& layer, bool horizontal) const;
};
Route_tracks route_tracks(const physical::Technology&, const physical::Floorplan&);
// Just the track steps for extractors that already index their wire spans.
Route_tracks route_track_steps(const physical::Floorplan&);
// Optional detailed extraction. Keep the node ids of the unioned, split metal and
// parallel resistors omitted from the timing tree. Charge only ground C here.
struct Route_geometry {
  struct Span {
    std::string layer;
    bool horizontal;
    int64_t cross, lo, hi;
    unsigned from, to;
    double width = 0;  // DBU
  };
  std::vector<Span> spans;
  bool include_pads = false;
  std::vector<Span> exposed_pads;
  std::vector<physical::Rc_edge> parallel;
};
physical::Rc_net routed_rc(const physical::Technology&, const physical::Floorplan&, const physical::Net&, const std::string& driver,
                           const std::vector<Route_rc_pin>&, const Route_technology_rc&, const physical::Route_components* = nullptr,
                           size_t* loops_broken = nullptr, const Route_tracks* tracks = nullptr, Route_geometry* geometry = nullptr);
// The coupling capacitance between pairs of routed nets (synth.route.timing_si, crosstalk): for each pair of nets whose
// metal runs on adjacent tracks of a layer the coupling profile characterizes, that layer's coupling_ff_um times their
// parallel overlap in um. It is the coupling part routed_rc already adds to each of the two nets as ground capacitance
// (a fixed Miller factor of 1, nominal width); the timer rescales it per net with the switching windows of the pair
// (pass/timing/si.hpp). A net's spans on one line are unioned first. Pairs sorted by (a, b), a < b, Floorplan::nets
// indices.
struct Route_coupling {
  uint32_t a = 0, b = 0;
  double cap_ff = 0;
};
std::vector<Route_coupling> route_couplings(const physical::Technology&, const physical::Floorplan&, const Route_tracks&, const Wire_coupling&);
// Pin landings read back from the routed wires, for a net the router reported no landing for (a jog or stub between the
// pin and its via): per connection, a via landing or a centerline point strictly inside one of the pin's shapes on that
// layer. A connection with no such point throws; DEF PIN terminals are endpoints like cell pins.
std::vector<Route_rc_pin> derive_route_pins(const physical::Technology&, const physical::Floorplan&, const physical::Net&,
                                            const physical::Route_components* = nullptr);
}  // namespace livehd::placement
