// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Track-interval detailed router.
//
// Every signal wire is a standard-width interval on a unidirectional track. Every via is a technology default via at a track crossing.
// The router checks each interval and its cuts as it adds them.
//   R1 same track: two pieces touch (same net, merged) or keep the end-to-end spacing;
//   R2 adjacent tracks: opposite-facing ends may not sit diagonally with a gap in [0, corner spacing);
//   R3 every piece has the minimum length;
//   R4 cuts of one cut layer keep the Euclidean cut spacing.
// A wire is legal when it is inserted, so the router never negotiates over shorts.
#include "route.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/container/inlined_vector.h"
#include "inou/lefdef/cell_edge_rules.hpp"
#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/index_union_find.hpp"
#include "inou/lefdef/physical.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/routing_rules.hpp"
#include "inou/lefdef/via_checks.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/place/gcell_hints.hpp"
#include "pass/place/gcell_ledger.hpp"
#include "pass/place/sat_solver.hpp"
#include "pass/place/steiner_topology.hpp"
#include "pass/place/technology_rc.hpp"
#include "pass/route/route_identity.hpp"
#include "pass/route/route_tech.hpp"
#include "pass/route/row_seats.hpp"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

namespace ph = livehd::physical;

namespace {
using livehd::routing::max_routed_layers;

double now_s() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}
double cpu_s() { return double(std::clock()) / CLOCKS_PER_SEC; }

// Values keyed by search-state id. A chip has far more states than one search reaches, so the table holds only what
// was touched since the last clear(). The entries lie in blocks in the order they came, and a slot has only the number
// of its entry: more than half of the slots are empty, and a wide search reaches tens of millions of states.
template <typename V>
struct Id_map {
  struct E {
    int64_t id = 0;
    V v{};
  };
  static constexpr int first_bits = 12, block_bits = 12;
  std::vector<std::vector<E>> blocks;
  std::vector<uint64_t> slots = std::vector<uint64_t>(size_t(1) << first_bits);  // from the top: generation (16 bits), part of the id (16), entry (32)
  int bits = first_bits;                                                         // the slots in use
  uint64_t gen = 1;
  size_t live = 0;
  const E& entry(size_t i) const { return blocks[i >> block_bits][i & ((size_t(1) << block_bits) - 1)]; }
  E& entry(size_t i) { return const_cast<E&>(static_cast<const Id_map*>(this)->entry(i)); }
  void clear() {
    bits = first_bits;  // few slots stay in cache, however many the search before this one needed
    live = 0;
    empty_slots();
  }
  void empty_slots() {
    if (++gen >> 16 != 0) {
      std::ranges::fill(slots, 0);
      gen = 1;
    }
  }
  static uint64_t hash(int64_t id) { return uint64_t(id >> 3) * 0x9E3779B97F4A7C15ull; }
  uint64_t tag(int64_t id) const { return gen << 16 | ((hash(id) >> 16) & 0xFFF8) | uint64_t(id & 7); }
  // The slot of `id` and its entry; when it is absent, the empty slot where it belongs.
  std::pair<size_t, const E*> probe(int64_t id) const {
    const uint64_t want = tag(id);
    // Neighbouring stops of a track share a run of slots: a search walks along tracks, so its probes stay in cache.
    for (size_t i = (size_t(hash(id) >> (64 - bits)) & ~size_t(7)) | size_t(id & 7);; i = (i + 1) & ((size_t(1) << bits) - 1)) {
      if (slots[i] >> 32 == want) {
        if (const E& x = entry(uint32_t(slots[i])); x.id == id) {
          return {i, &x};
        }
      } else if (slots[i] >> 48 != gen) {
        return {i, nullptr};
      }
    }
  }
  const V* find(int64_t id) const {
    if (live == 0) {
      return nullptr;
    }
    const E* x = probe(id).second;
    return x ? &x->v : nullptr;
  }
  V* find(int64_t id) { return const_cast<V*>(static_cast<const Id_map*>(this)->find(id)); }
  bool has(int64_t id) const {
    const V* p = find(id);
    return p && *p;
  }
  V& at(int64_t id, uint32_t* index = nullptr) {  // the entry of `id`, added with a default value when absent
    if ((live + 1) * 2 > size_t(1) << bits) {
      grow();
    }
    const auto [i, x] = probe(id);
    if (index) {
      // The slot changes when the table grows. The block index stays
      // valid until clear(), including across a rehash.
      *index = uint32_t(x ? slots[i] : live);
    }
    if (x) {
      return const_cast<V&>(x->v);
    }
    if (live == blocks.size() << block_bits) {
      blocks.emplace_back(size_t(1) << block_bits);
    }
    slots[i] = tag(id) << 32 | live;
    E& added = entry(live++);
    added = {id, V{}};
    return added.v;
  }
  void grow() {
    ++bits;
    empty_slots();
    if (slots.size() < size_t(1) << bits) {
      slots = std::vector<uint64_t>();  // before the larger ones: the entries tell all there is to know
      slots.resize(size_t(1) << bits);
    }
    for (size_t k = 0; k < live; ++k) {
      const int64_t id = entry(k).id;
      slots[probe(id).first] = tag(id) << 32 | k;
    }
  }
};

// A search's own table: every search clears it before use, so a copy of the router (keep-best, SAT snapshots) does
// not carry it. A wide search grows it to gigabytes, which each copy would otherwise duplicate.
template <typename V>
struct Scratch_map : Id_map<V> {
  Scratch_map() = default;
  Scratch_map(const Scratch_map&) : Id_map<V>() {}
  Scratch_map(Scratch_map&&) noexcept = default;
  Scratch_map& operator=(const Scratch_map& other) {
    if (this != &other) {
      this->clear();  // keeps its own storage
    }
    return *this;
  }
  Scratch_map& operator=(Scratch_map&&) noexcept = default;
  ~Scratch_map() = default;
};

struct Seg {
  int lo, hi, net;  // net >= 0: signal id, -1: obstacle
};
struct Track {
  std::vector<Seg> s;                      // sorted by lo, disjoint
  mutable std::vector<Seg> pin_clearance;  // inclusive forbidden coordinates for wires of other nets
  mutable bool pin_clearance_sorted = true;
  int max_pin_span = 0;
  // Actual ends of fixed block pins on the neighbouring tracks. The
  // obstacle intervals can merge with other metal or spacing reservations.
  struct Block_pin {
    int lo, hi, across, reach;
  };
  std::vector<Block_pin> block_pins;
};
struct Cut {
  int xl, yl, xh, yh, net;
  int as_wide = INT32_MAX;  // the spacing rules read it as no wider than this (Router::obs_width)
  int width() const { return std::min({xh - xl, yh - yl, as_wide}); }
};
// The cuts or pads of one spatial bin: most bins hold one or two, kept in the map's node (the router copies whole
// maps of them for its undo points).
using Cut_bin = absl::InlinedVector<Cut, 2>;
struct Layer {
  std::string name;
  bool horiz = false;
  int w = 0, e2e = 0, cs = 0, minlen = 0, ext = 0, pitch = 0, wide_clear = 0;
  int overlap = 1, step = 0;  // line ends on neighbouring tracks (Tech_layer)
  bool level = true;
  int spacing = 0;  // between default-width wires
  // The shortest piece that carries a via down, or a via up: the pad of the via counts toward the minimum area, so
  // such a piece may be shorter than a bare wire.
  int minlen_dn = 0, minlen_up = 0;
  int die_lo = INT32_MIN / 2, die_hi = INT32_MAX / 2;  // the die along the wires
  int64_t min_area = 0;
  int64_t polygon_area = 0;                    // Tech_layer::polygon_area
  bool whole_minlen = false;                   // Tech_layer::whole_minlen
  int jut = 0;                                 // Tech_layer::jut
  std::vector<std::pair<int, int>> end_bands;  // Tech_layer::end_bands
  // R2 between line ends on neighbouring tracks: `gap` apart and facing each other (negative: past each other) ...
  bool facing_ok(int64_t gap) const { return gap >= cs || gap <= -overlap; }
  // ... or pointing the same way, one `apart` farther than the other.
  bool step_ok(int64_t apart) const { return apart == 0 ? level : std::abs(apart) >= step; }
  int bump = 0;  // how far the widest via pad sticks out beside a wire of this layer
  bool row_pins = false;                                        // a row pin can take a via between this layer's tracks
  livehd::routing::Pad_gap pad_end, pad_pad;                    // such pads against line ends and pads of the next track (Tech_layer)
  std::function<bool(const ph::Rect&, const ph::Rect&)> legal;  // ... and against fixed metal; may be empty
  // When a via pad extends into the spacing of a neighbouring track, the via needs that track clear over the pad's width.
  bool wide_pad = false;
  // Some via on this layer is legal only without a neighbour wire beside its cut (Tech_cut::keeps_neighbours_away).
  bool via_keep = false;
  // LEF58_RECTONLY: no metal across the tracks (a port jog) on this layer.
  bool rect_only = false;
  // Spacing kept from metal at least this wide, from the LEF width table; empty when the LEF has none.
  std::vector<std::pair<int, int>> width_spacing;
  // The width table by parallel run length, when the spacing depends on the run (Tech_layer::prl_len); else empty.
  std::vector<int> prl_len;
  std::vector<std::pair<int, std::vector<int>>> prl_rows;
  double cost = 1.0;
  livehd::placement::Layer_rc wire_rc;
  bool upper = false;  // a lower routed layer serves the same direction
  std::vector<int> tc;       // track coordinate, perpendicular to the wires
  std::vector<int> stops;    // along coordinates where a via may sit
  // Add the track and stop offsets to get the global tile without coordinate division in the search.
  std::vector<int> track_gcell, stop_gcell, stop_gcell_lo, stop_gcell_hi;
  std::vector<int> stop_up;  // stop index -> track index in the layer above, or -1
  std::vector<int> stop_dn;
  std::vector<int> tk_up;  // track index -> index of tc[t] in stops of the layer above
  std::vector<int> tk_dn;
  std::vector<Track> tr;
  // Long wires whose neighbouring tracks have lower priority. Separate from
  // metal and hard keep-outs so every legal pin access remains available.
  std::vector<std::vector<Seg>> protected_runs;
  int64_t base = 0;
};
struct Cut_layer : livehd::routing::Tech_cut {
  double resistance = -1;
  int cross_reach = 0;  // how far a cut of the layer below can be and still be bound by `below`
  std::unordered_map<uint64_t, Cut_bin> buckets{};
};
uint64_t bkey(int bx, int by) { return (uint64_t(uint32_t(bx)) << 32) | uint32_t(by); }

struct Cand {
  int L = 0, t = 0, s = 0;  // state on the first routing layer the pin reaches
  int x = 0, y = 0;
  bool v1 = false;  // needs a V1 from the M1 pin
  int stub = -1;    // selected macro-pin extension, if this access needs one
  int cut = -1;     // cut layer of the via at (x, y) that joins the pin to this state; 0 with v1
  // A pin with one track to land on, between pins in the same position, cannot always go up from that track. With a
  // jog the via stays on the pin's track and a short piece of first-layer metal across the tracks takes the net to
  // the exit track, where the state is: track t is the via's track plus `jog`.
  int jog = 0;
};
struct Pin {
  int comp = -1;  // component index, -1 for a terminal
  std::string name, lef;
  size_t port = 0;
  int cx = 0, cy = 0;
  std::vector<Cand> cands;
  int used = -1;  // chosen candidate once connected
  bool conn = false, extra_access = false, crowded = false;
};
struct Via_rec {
  int cl, x, y;
};
// What a net is to the output that drives it.
struct Drive {
  double ohm = 0;      // the resistance that charges its wires; 0: not known
  double load_ff = 0;  // about what it charges, pins and wires
};
struct Net {
  std::string name;
  std::vector<Pin> pins;
  Drive drive;
  bool skip = false, routed = false, failed = false, clock = false, reset_last = false;
  bool selected = false;  // belongs to the current routing run, including its retries
  bool held = false;      // the clock stage: a pending net that is not routed (its pins are kept)
  bool spaced = false;    // a nondefault rule asks for an empty track on each side
  bool adopted_signal = false;  // partial recovery may reconnect this signal on a settled placement
  int64_t expanded = 0;   // search expansions spent on the net, over every attempt
  int calls = 0;
  std::vector<Via_rec> vias;
  int bbox_hp = 0;
  int fail_pin = -1;
  int fail_other = -1;    // the tree-side pin the failed one was aiming at
  int fail_cell = -1;     // the cell that found no site (fail_why "no-site")
  int trapped_port = -1;  // a port the last attempt found walled in, if any
  std::vector<Cut> bars;  // pin jogs in use: first-layer metal across the tracks
  std::string fail_why;
  int detour_fails = 0;                 // attempts of this net that ended on the detour bound (opt.detour_waive_after)
  bool guide_failed = false;            // its last repair search inside its guide failed: the next ones may leave the guide
  std::vector<int> fail_pocket_owners;  // routed nets bounding the failed pin's pocket
  int rips = 0;
  double slack = 1e30;
  bool gr_on = false;
  bool victim = false;  // ripped while routed by a repair: it owes the design a route
  int victim_calls = 0;
  // recovery 2 (opt.hopeless_repeats): the same pin failing for the same reason round after round; past the limit
  // the net is hopeless and stops ripping other nets (a case no move or rip-up fixes must not cost the run its time)
  int same_fails = 0;
  std::string fail_sig;
  bool hopeless = false;
  // The phase whose route the net holds (Routed_by). An adopted route retains the
  // original DEF paths until replaced. The wire ledger counts its length at write_def.
  int8_t routed_by = -1;
  int64_t wire_dbu = 0;
};
// The phase that routed a net, for the wire ledger: pass 0 at its first call or a later one, the retry passes
// (recovery 1), the transactions (recovery 2 with route.atomic), the rip-up queue after them, and nets adopted with
// their wires from the frame (the clock stage).
enum Routed_by : int8_t { rb_pass0_first = 0, rb_pass0_retry, rb_retry, rb_txn, rb_ripup, rb_adopted, rb_count };
inline constexpr const char* routed_by_name[rb_count] = {"pass0_first", "pass0_retry", "retry", "txn", "ripup", "adopted"};

using livehd::routing::Settings;
using livehd::routing::Watchdog_error;

// A stop at a port edge is enough for a straight wire but cannot anchor the full width of a jog.
// Prefer a grid point with half a wire on each side. Preserve access to narrower terminals.
int64_t terminal_stop(int lo, int hi, int width, int grid) {
  const auto snap = [grid](int64_t c) { return c + (grid - c % grid) % grid; };
  const int64_t inside = snap(int64_t(lo) + width / 2);
  return inside <= int64_t(hi) - width / 2 ? inside : snap(lo);
}

struct Router {
  ph::Technology tech;
  ph::Floorplan fp;
  std::optional<ph::Signal_metal_rules> row_pin_rules;
  // What a landing of the pin via has to have around its cut: all that the LEF asks; all but the overhang beside the cut of an
  // enclosure about line ends, waived as for a wire of default width; or no more than its own pad.
  enum class Pin_landing { legal, end_overhang, covered };
  // The answers of the first two, by the place of the via in the cell: cells repeat, and so do the tracks over them.
  using Landing_answers = std::array<std::unordered_map<uint64_t, bool>, 2>;
  std::map<std::tuple<livehd::Name, livehd::Name, size_t, ph::Orientation>, Landing_answers> landing_answers;
  // Where a wire or a via meets a pin that has metal on a routed layer, relative to the cell: by the two layers and by the tracks and
  // stops over the pin, which repeat as well.
  using Pin_places = std::map<std::vector<int>, std::vector<std::pair<int, int>>>;
  std::map<std::tuple<livehd::Name, livehd::Name, size_t, ph::Orientation>, Pin_places> pin_places;
  std::vector<Layer> L;       // routed layers, bottom up
  std::vector<Cut_layer> CL;  // CL[k] joins L[k-1] (the pin layer for k == 0) and L[k]
  // Technology, read from the LEF and the frame (route_tech.hpp). Nothing below names a layer, a via or a size.
  int first_signal = 0, signal_end = max_routed_layers;  // [first_signal, signal_end) permits through wires
  std::string pin_layer;           // standard-cell pins are on it; it is not routed
  int site = 0, row_h = 0;         // placement site width and row height
  int own_margin = 240;            // how far around a cell its own obstacle pieces can lie
  int pin_step = 18;               // spacing of the positions a pin via may take along the first layer
  int esc_min0 = 0, esc_min1 = 0;  // shortest reserved piece on the first two layers (it carries a via pad)
  bool any_bump = false;           // some layer's via pads are wider than its wire
  bool esc_pad_only = false;       // landing pads suffice except where nearby pins compete for access
  bool pin_one_track = false;      // the pin shapes run along the first layer: one landing track a pin
  bool esc_trace = false;          // explain why a cell's pins found no joint way up
  int esc_win = 108;               // reach along the first layer of a pin's reserved way up
  int grid = 1;                    // manufacturing grid
  int bucket = 256;                // spatial index bin, scaled with the routing pitch in setup
  // The tunings given in database units (via cost, window margin, search budgets, escape windows) were set on a
  // first routing layer with 36 units between tracks. They scale with that pitch.
  double unit = 1.0;
  bool tunings_scaled = false;
  int u(int v) const { return int(std::lround(v * unit)); }
  int on_grid(int v) const { return (v + grid - 1) / grid * grid; }
  bool routed_metal(const std::string& layer) const { return std::ranges::find(L, layer, &Layer::name) != L.end(); }
  // Metal or cut above the pin layer: what a cell owns there is an obstacle or a strap, never a pin landing.
  std::vector<livehd::routing::Verify_finding> verify_found;  // the last verify's findings, for Outcome::verify_findings
  bool above_pins(const std::string& layer) const { return routed_metal(layer) || std::ranges::find(CL, layer, &Cut_layer::name) != CL.end(); }
  // Spacing a default wire keeps from metal of this width.
  int wide_spacing(const Layer& ly, int width) const {
    if (width <= ly.w) {
      return ly.spacing;
    }
    if (ly.width_spacing.empty()) {
      return ly.wide_clear;
    }
    int s = ly.spacing;
    for (const auto& [from, spacing] : ly.width_spacing) {
      if (width >= from) {
        s = std::max(s, spacing);
      }
    }
    return s;
  }
  // Spacing from metal of this width when the two shapes run in parallel over `prl` (the overlap of their projections;
  // 0 or less for shapes that only face corner to corner). The entry of the widest row and longest column not above
  // them (a run equal to a column's length takes that column: the stricter reading). Without a run-length table it is
  // wide_spacing().
  int prl_spacing(const Layer& ly, int width, int prl) const {
    if (ly.prl_len.empty()) {
      return wide_spacing(ly, width);
    }
    size_t r = 0, c = 0;
    while (r + 1 < ly.prl_rows.size() && width >= ly.prl_rows[r + 1].first) {
      ++r;
    }
    while (c + 1 < ly.prl_len.size() && prl >= ly.prl_len[c + 1]) {
      ++c;
    }
    return std::max(width <= ly.w ? ly.spacing : 0, ly.prl_rows[r].second[c]);
  }
  // What the LEF asks between two shapes, the wider one of this width: the ordinary spacing or the entry of the width
  // tables. Unlike wide_spacing() it never adds the margin the search keeps when the LEF has no table.
  static int64_t rule_spacing_max(const Layer& ly) {
    int64_t most = ly.spacing;
    for (const auto& [width, space] : ly.width_spacing) {
      most = std::max<int64_t>(most, space);
    }
    return most;
  }
  int64_t rule_spacing(const Layer& ly, int64_t width, int64_t prl) const {
    int64_t need = ly.spacing;
    if (!ly.prl_len.empty()) {
      return std::max<int64_t>(need, prl_spacing(ly, int(std::min<int64_t>(width, INT32_MAX)), int(prl)));
    }
    for (const auto& [from, space] : ly.width_spacing) {
      if (from > 0 && width >= from) {
        need = std::max<int64_t>(need, space);
      }
    }
    return need;
  }
  // The longest parallel run a shape `gap` away from metal of this width may have: runs shorter than the result keep
  // the spacing, INT32_MAX when every run does, 0 when none does.
  int prl_run_max(const Layer& ly, int width, int gap) const {
    if (ly.prl_len.empty()) {
      return gap >= wide_spacing(ly, width) ? INT32_MAX : 0;
    }
    for (size_t c = 0; c < ly.prl_len.size(); ++c) {
      if (prl_spacing(ly, width, ly.prl_len[c]) > gap) {
        return c == 0 ? 0 : ly.prl_len[c];
      }
    }
    return INT32_MAX;
  }
  // How far a via pad on layer l reaches along its track past the end of the wire it sits on (the wire runs ext past
  // the via's centre): what a run-length window has to leave for the pads at its ends.
  int pad_overhang(int l) const {
    int most = 0;
    const auto along = [&](const ph::Rect& r) { return int(L[l].horiz ? std::max(-r.xl, r.xh) : std::max(-r.yl, r.yh)); };
    if (size_t(l) < CL.size()) {
      most = std::max(most, along(CL[l].upper_pad));
    }
    if (size_t(l + 1) < CL.size()) {
      most = std::max(most, along(CL[l + 1].lower_pad));
    }
    return std::max(0, most - L[l].ext);
  }
  std::vector<Net> nets;
  Routed_by route_phase = rb_pass0_first;  // the wire ledger's phase a net routed now is counted in
  Settings opt;
  double signal_pitch_um = 0;
  int64_t nstates = 0;
  struct Node {
    float g = std::numeric_limits<float>::infinity();
    int entry = 0;       // along coordinate where the path came onto this track
    int fl = 0, fh = 0;  // free stretch of the track around the state
    int64_t parent = -1;
    int track = 0;
    uint8_t layer = 0;
    bool improved = false;
    bool closed = false;  // its moves along the track were expanded (re-expansion count, opt.search_closed)
  };
  Scratch_map<Node> node;                         // states the running search reached
  Id_map<uint8_t> mark, ban;                      // tree states of the net being routed; states a rejected commit ruled out
  Scratch_map<uint8_t> pocket_seen, pocket_goal;  // bounded BFS tables for walled-in pocket detection
  Id_map<uint8_t> sat_allow;                 // sat_window_repair: the states a net may use
  bool sat_allow_on = false;
  std::unordered_map<int64_t, float> sat_pen;  // sat_window_repair: pitches per state, for diversity
  int64_t expansions = 0, search_budget = 0;
  int64_t search_reopen = 0, search_reopen_tiny = 0;  // arrivals that replaced a kept one (by < 1)
  int64_t search_reexpand = 0;                        // pops of a state whose track moves were expanded before
  // opt.guide_heur: per gcell of the bound net's mask, the distance (DBU) along the mask's gcells to the aim's gcell less
  // two gcells; read by the heuristic while guide_on
  std::vector<float> guide_dist;
  bool guide_on = false;
  static bool can_cut(const Net& n) { return n.routed && !n.clock && !n.skip && !n.held && n.routed_by != rb_adopted; }  // signal wires of this run
  // A pin reservation can rip every incident net, including a clock
  // shared by many other cells. Keep the adopted clock at its fixed
  // sinks, just as the cell and pocket searches do.
  bool can_rip_for_access(int ni) const {
    const auto& n = nets[ni];
    return !n.skip && !(n.clock && n.routed_by == rb_adopted && opt.flop_reach == 0);
  }
  bool in_parts = false;                            // a repair in parts is at work: a net may have metal without being routed
  bool leave_open = false;                          // route_net goes on past a pin it cannot connect, and keeps the rest
  bool over_plan = false;                           // the net may take more tracks of a tile edge than its plan has
  static constexpr float part_cross = 8;            // pitches a stop on another net's wire costs
  static constexpr double part_greed = 1.5;         // the bound of a search through others, which knows nothing of that cost
  static constexpr int64_t part_budget = 8000000;   // expansions one repair in parts may spend at most (part_end)
  static constexpr int64_t plan_tiles = 6;          // tiles visited in the plan that cost the time of one expansion
  std::unordered_map<int64_t, float> part_history;  // per state: how often a repair in parts took it from its net
  const char* search_failure = "";
  double time_ok = 0, time_fail = 0, anchor_slack = -1e30;
  bool leftovers = false;
  double space_slack = -1e30;
  double soft_slack = -1e30;
  double crit_slack = -1e30;
  int64_t exp_ok = 0, exp_fail = 0;
  // statistics
  std::map<std::string, int64_t> stat;

  // ---------- geometry helpers ----------
  static int find(const std::vector<int>& v, int c) {
    auto it = std::lower_bound(v.begin(), v.end(), c);
    return it != v.end() && *it == c ? int(it - v.begin()) : -1;
  }
  int64_t sid(int l, int t, int s) const { return L[l].base + int64_t(t) * int64_t(L[l].stops.size()) + s; }
  int node_stop(int64_t key, const Node& n) const {
    const auto& layer = L[n.layer];
    return int((key & id_mask) - layer.base - int64_t(n.track) * int64_t(layer.stops.size()));
  }
  void unsid(int64_t id, int& l, int& t, int& s) const {
    l = int(L.size()) - 1;
    while (id < L[l].base) {
      --l;
    }
    id -= L[l].base;
    t = int(id / int64_t(L[l].stops.size()));
    s = int(id % int64_t(L[l].stops.size()));
  }
  void xy(int l, int t, int s, int& x, int& y) const {
    if (L[l].horiz) {
      x = L[l].stops[s];
      y = L[l].tc[t];
    } else {
      x = L[l].tc[t];
      y = L[l].stops[s];
    }
  }
  // Pin escapes use coordinates along and across the first routed layer. Swap the chip axes when its tracks cross the rows.
  // The same swap converts back to chip coordinates.
  int f0x(int x, int y) const { return L[0].horiz ? x : y; }
  int f0y(int x, int y) const { return L[0].horiz ? y : x; }

  // Range of centre coordinates around `a` where a piece of `net` keeps R1 against other owners.
  // During a move probe the wires of the nets on the probed cell do not count: they would be ripped with the move.
  std::vector<uint32_t> probe_skip;
  // Pin guard (opt.pin_guard): where the unrouted pins of other nets land on the two lowest routed layers, per track,
  // sorted along it. A landing's weight is 1 / the free landings of its pin when the table was built.
  struct Landing {
    int along, net;
    float w;
    bool fixed_pin = false;
  };
  std::array<std::vector<std::vector<Landing>>, 2> land;
  bool relax_all = false, dry_run = false;         // negotiated rip-up (opt.negotiate)
  int neg_pass = 1;                                // the final pass the negotiation runs in
  std::unordered_map<int64_t, float> neg_history;  // per state: how often a repair ripped its owner
  // The rippable net whose wire covers position a of track t on layer l, or -1.
  int crossed_owner(int l, int t, int a, int ni) const {
    const auto& T = L[l].tr[t].s;
    auto it = std::upper_bound(T.begin(), T.end(), a, [](int v, const Seg& sg) { return v < sg.lo; });
    if (it == T.begin()) {
      return -1;
    }
    --it;
    if (it->hi < a || it->net < 0 || it->net == ni || size_t(it->net) >= rippable.size() || !rippable[it->net]) {
      return -1;
    }
    return it->net;
  }
  struct Own {
    int net, l, t, lo, hi, pin;
  };
  std::vector<std::vector<Own>> own;  // per net: metal a pin or terminal brings along
  std::vector<char> rippable;        // per net, while relax_all
  std::set<int> dry_victims;         // nets the dry path crossed
  std::vector<int64_t> dry_crossed;  // the states where it crossed them
  uint32_t probe_tag = 0;
  bool probing = false;
  // Spacing kept beside a critical wire: a keep-out piece on the neighbouring track, owned by that net.
  // Pin-escape corridors on shared-track cells use `pin_keep_base` so adjacent tracks also keep R2 corner clearance.
  static constexpr int keep_base = -100000000;
  static constexpr int pin_keep_base = -500000000;
  static int keep_of(int net) { return keep_base - net; }
  static int pin_keep_of(int net) { return pin_keep_base - net; }
  static bool is_pin_keep(int owner) { return owner <= pin_keep_base; }
  static bool is_keep(int owner) { return owner <= keep_base; }
  static bool own_keep(int owner, int net) { return net >= 0 && (owner == keep_of(net) || owner == pin_keep_of(net)); }
  static int owner_net(int owner) { return is_pin_keep(owner) ? pin_keep_base - owner : (is_keep(owner) ? keep_base - owner : owner); }
  // Who holds a piece, for the failure explanations: a net, a keep-out of a net, a cell's own metal or fixed metal.
  std::string owner_label(int owner) const {
    if (owner >= 0) {
      return nets[owner].name;
    }
    if (is_keep(owner)) {
      return std::string(is_pin_keep(owner) ? "PINKEEP:" : "KEEP:") + nets[owner_net(owner)].name;
    }
    if (owner <= -10 && size_t(-10 - owner) < fp.components.size()) {
      return "CELL:" + fp.components[-10 - owner].name.str();
    }
    return "OBS";
  }
  bool skipped(int owner) const {
    if (relax_all) {  // a dry route for negotiated rip-up: every net that may be ripped is left out
      const int n = owner_net(owner);
      return n >= 0 && size_t(n) < rippable.size() && rippable[n];
    }
    if (!probing) {
      return false;
    }
    const int n = owner_net(owner);
    return n >= 0 && size_t(n) < probe_skip.size() && probe_skip[n] == probe_tag;
  }
  void clip_pin_clearance(const Track& track, int net, int a, int ext, int& fl, int& fh) const {
    auto& pins = track.pin_clearance;
    if (pins.empty()) {
      return;
    }
    if (!track.pin_clearance_sorted) {
      std::sort(pins.begin(), pins.end(), [](const Seg& lhs, const Seg& rhs) { return lhs.lo < rhs.lo; });
      track.pin_clearance_sorted = true;
    }
    auto next = std::upper_bound(pins.begin(), pins.end(), a + ext, [](int v, const Seg& s) { return v < s.lo; });
    for (auto it = next; it != pins.end() && it->lo - ext <= fh; ++it) {
      if (it->net != net) {
        fh = it->lo - ext - 1;
        break;
      }
    }
    while (next != pins.begin()) {
      const auto& pin = *--next;
      if (pin.lo + track.max_pin_span + ext < fl) {
        break;
      }
      if (pin.net == net) {
        continue;
      }
      fl = std::max(fl, pin.hi + ext + 1);
      if (fl > a) {
        break;
      }
    }
  }
  bool free_range(int l, int t, int net, int a, int& fl, int& fh) const {
    const auto& track = L[l].tr[t];
    const auto& T = track.s;
    const int m = L[l].e2e + L[l].ext;
    fl = -(1 << 28);
    fh = 1 << 28;
    auto it = std::upper_bound(T.begin(), T.end(), a, [](int v, const Seg& s) { return v < s.lo; });
    for (auto r = it; r != T.end(); ++r) {
      if (r->net != net && !skipped(r->net) && !own_keep(r->net, net)) {
        fh = r->lo - m;
        break;
      }
    }
    for (auto l2 = it; l2 != T.begin();) {
      --l2;
      if (l2->net != net && !skipped(l2->net) && !own_keep(l2->net, net)) {
        fl = l2->hi + m;
        break;
      }
    }
    clip_pin_clearance(track, net, a, L[l].ext, fl, fh);
    return fl <= a && a <= fh;
  }
  bool own_at(int l, int t, int net, int a) const {
    const auto& T = L[l].tr[t].s;
    auto it = std::upper_bound(T.begin(), T.end(), a, [](int v, const Seg& s) { return v < s.lo; });
    if (it == T.begin()) {
      return false;
    }
    --it;
    return it->net == net && it->hi >= a;
  }
  bool cut_ok(int k, int x, int y, int net, bool* already_owned = nullptr) const {
    const auto& c = CL[k];
    const int xl = x - c.hx, xh = x + c.hx, yl = y - c.hy, yh = y + c.hy;
    const int r = c.space;
    for (int bx = (xl - r) / bucket; bx <= (xh + r) / bucket; ++bx) {
      for (int by = (yl - r) / bucket; by <= (yh + r) / bucket; ++by) {
        auto it = c.buckets.find(bkey(bx, by));
        if (it == c.buckets.end()) {
          continue;
        }
        for (const auto& o : it->second) {
          if (o.net == net && o.xl == xl && o.yl == yl && o.xh == xh && o.yh == yh) {
            if (already_owned) {
              *already_owned = true;
            }
            continue;
          }
          if (own_keep(o.net, net) || skipped(o.net)) {
            continue;
          }
          const int64_t dx = std::max({0, o.xl - xh, xl - o.xh});
          const int64_t dy = std::max({0, o.yl - yh, yl - o.yh});
          if (dx * dx + dy * dy < int64_t(r) * r) {
            return false;
          }
        }
      }
    }
    return pads_clear(k, x, y, net) && (!c.keeps_neighbours_away() || via_keep_clear(k, x, y)) && (!cross_cuts || cross_cuts_clear(k, x, y, net));
  }
  // Inter-layer cut spacing (Tech_cut::below): the cut of a via of cut layer k at (x, y) against the cuts of the cut
  // layer under it, and of the one over it when that layer has the rule. A cut of the same net is one the net owns,
  // holds for a pin, or is placing right now. `lower_only` looks down only, so a pair is seen once.
  bool cross_cuts = false;  // some cut layer has such a rule
  // The same rule between two vias of one net that are not placed yet: two vias of a path, or a via and a pin's.
  bool own_cross_clash(int k1, int x1, int y1, int k2, int x2, int y2) const {
    if (std::abs(k1 - k2) != 1) {
      return false;
    }
    const auto& rule = CL[std::max(k1, k2)].below;
    const auto &a = CL[k1], &b = CL[k2];
    return !rule.empty() && rule.violated({x1 - a.hx, y1 - a.hy, x1 + a.hx, y1 + a.hy}, {x2 - b.hx, y2 - b.hy, x2 + b.hx, y2 + b.hy}, true);
  }
  bool cross_cuts_clear(int k, int x, int y, int net, bool lower_only = false) const {
    const auto& c = CL[k];
    const ph::Cut_cross_spacing::Box mine{x - c.hx, y - c.hy, x + c.hx, y + c.hy};
    for (const int other : {k - 1, k + 1}) {
      if (other < 0 || other >= int(CL.size()) || (lower_only && other > k)) {
        continue;
      }
      const auto& ruled = CL[std::max(k, other)];
      if (ruled.below.empty()) {
        continue;
      }
      const int r = ruled.cross_reach;
      const auto& theirs = CL[other].buckets;
      for (int bx = (x - c.hx - r) / bucket - 1; bx <= (x + c.hx + r) / bucket + 1; ++bx) {
        for (int by = (y - c.hy - r) / bucket - 1; by <= (y + c.hy + r) / bucket + 1; ++by) {
          const auto it = theirs.find(bkey(bx, by));
          if (it == theirs.end()) {
            continue;
          }
          for (const auto& o : it->second) {
            if (skipped(o.net)) {
              continue;
            }
            const bool one_net = o.net == provisional || owner_net(o.net) == net;
            if (ruled.below.violated(mine, {o.xl, o.yl, o.xh, o.yh}, one_net)) {
              return false;
            }
          }
        }
      }
    }
    return true;
  }
  // LEF58_ENCLOSURE PARALLEL. A via whose metal is short of a PARALLEL enclosure is legal while no other wire of that
  // metal is in the window the rule watches (Tech_cut::*_keep_*): on another track, with an edge nearer than
  // keep_across to the via centre, and reaching into keep_along of it along the track. Wires of the via's own net
  // count: the rule looks at metal, not at nets. Blockages count as the metal they stand for.
  // With `owners`, nothing is judged: the nets whose wires are in the window are collected (for rip-up).
  bool via_keep_clear(int k, int x, int y, std::set<int>* owners = nullptr) const {
    const auto& c = CL[k];
    for (const bool upper : {true, false}) {
      const int l = upper ? k : k - 1;
      const int across = upper ? c.upper_keep_across : c.lower_keep_across, along = upper ? c.upper_keep_along : c.lower_keep_along;
      if (across <= 0 || l < 0 || l >= int(L.size())) {
        continue;
      }
      const auto& ly = L[l];
      const int centre = ly.horiz ? y : x, at = ly.horiz ? x : y;
      const int half = ly.w / 2 + ly.bump;  // a via pad on the other track is metal too
      auto b = std::upper_bound(ly.tc.begin(), ly.tc.end(), centre - across - half);
      for (; b != ly.tc.end() && *b < centre + across + half; ++b) {
        if (*b == centre) {
          continue;  // the via's own track
        }
        const auto& segs = ly.tr[b - ly.tc.begin()].s;
        auto it = std::lower_bound(segs.begin(), segs.end(), at - along, [](const Seg& seg, int lo) { return seg.hi < lo; });
        for (; it != segs.end() && it->lo <= at + along; ++it) {
          if (owners) {
            if (it->net >= 0) {
              owners->insert(it->net);
            }
          } else if (!is_keep(it->net) && !skipped(it->net)) {  // a reserved gap is not metal
            return false;
          }
        }
      }
    }
    return true;
  }
  // The other direction: metal from lo to hi on track t of layer l against the vias that need the window beside
  // their cut empty. A via on this very track is the wire's own or is kept apart by the interval rules.
  // With `owners`, the nets of those vias are collected instead.
  bool wire_clear_of_via_keeps(int l, int t, int lo, int hi, std::set<int>* owners = nullptr) const {
    const auto& ly = L[l];
    const int c = ly.tc[t];
    for (const int k : {l, l + 1}) {  // vias that come up to this layer, and vias that leave it upward
      if (k >= int(CL.size())) {
        continue;
      }
      const auto& cl = CL[k];
      const int across = k == l ? cl.upper_keep_across : cl.lower_keep_across, along = k == l ? cl.upper_keep_along : cl.lower_keep_along;
      if (across <= 0) {
        continue;
      }
      const int half = ly.w / 2 + ly.bump;
      const int side = across + half + std::max(cl.hx, cl.hy), ends = along + std::max(cl.hx, cl.hy);
      const int xl = ly.horiz ? lo - ends : c - side, xh = ly.horiz ? hi + ends : c + side;
      const int yl = ly.horiz ? c - side : lo - ends, yh = ly.horiz ? c + side : hi + ends;
      for (int bx = xl / bucket - 1; bx <= xh / bucket + 1; ++bx) {
        for (int by = yl / bucket - 1; by <= yh / bucket + 1; ++by) {
          const auto it = cl.buckets.find(bkey(bx, by));
          if (it == cl.buckets.end()) {
            continue;
          }
          for (const auto& o : it->second) {
            if (owners ? o.net < 0 : (o.net < 0 && o.net != provisional) || skipped(o.net)) {
              continue;  // a cut shape of a cell or a blockage is not one of the router's vias
            }
            const int ox = (o.xl + o.xh) / 2, oy = (o.yl + o.yh) / 2;
            const int centre = ly.horiz ? oy : ox, at = ly.horiz ? ox : oy;
            if (centre != c && std::abs(centre - c) - half < across && lo <= at + along && hi >= at - along) {
              if (!owners) {
                return false;
              }
              owners->insert(o.net);
            }
          }
        }
      }
    }
    return true;
  }
  // R5. Two via pads wider than their wires can violate spacing on neighbouring tracks even when each pad clears a wire.
  // Track those pads on their metal layer and enforce spacing between nets.
  std::vector<std::unordered_map<uint64_t, Cut_bin>> pads;           // wide pads and off-track metal, per routed layer
  static constexpr int provisional = -9;                             // owner of the vias of a path while it is being committed
  static constexpr int row_rail = -3;                                // owner of the supply rails of the rows: legal beside the metal of any cell
  static constexpr int frame_wire = -2;                              // owner of the wires that are in the frame already: supply and nets routed before
  static constexpr int worker_fence = -4;                            // stop interval with no physical line ends
  // A fixed obstacle can overlap a worker exclusion on the same
  // track. Only the ends of the union exposed by real metal can
  // force an extension on an adjacent track. Keep this in the owner
  // code so ordinary track segments need no extra storage.
  static constexpr int worker_fence_lo = -5, worker_fence_hi = -6;
  static bool virtual_lo(int owner) { return owner == worker_fence || owner == worker_fence_lo; }
  static bool virtual_hi(int owner) { return owner == worker_fence || owner == worker_fence_hi; }
  static bool is_wire(int owner) { return owner >= 0 || owner == frame_wire; }
  static bool is_cell_owner(int owner) { return owner <= -10 && owner > -100000000; }
  // The pad of a via of cut layer k at (x, y) on routed layer l, which is k (above the cut) or k - 1 (below it).
  Cut pad_rect(int k, int l, int x, int y, int net) const {
    const auto& r = l == k ? CL[k].upper_pad : CL[k].lower_pad;
    return {x + int(r.xl), y + int(r.yl), x + int(r.xh), y + int(r.yh), net};
  }
  // For the failure explanation: what a via of cut layer k at (x, y) is too close to.
  std::string cut_why(int k, int x, int y, int net) const {
    const auto& c = CL[k];
    const auto near = [&](const Cut& o, const Cut& p, int64_t r, bool same) {
      const int64_t dx = std::max({0, o.xl - p.xh, p.xl - o.xh}), dy = std::max({0, o.yl - p.yh, p.yl - o.yh});
      return (!same || dx > 0 || dy > 0) && dx * dx + dy * dy < r * r;
    };
    const auto label = [&](const Cut& o) {
      return (o.net == provisional ? std::string("own path") : owner_label(o.net)) + " " + std::to_string(o.xl) + "," + std::to_string(o.yl) + ".."
             + std::to_string(o.xh) + "," + std::to_string(o.yh);
    };
    const Cut me{x - c.hx, y - c.hy, x + c.hx, y + c.hy, net};
    for (const auto& [key, v] : c.buckets) {
      for (const auto& o : v) {
        if (!(o.net == net && o.xl == me.xl && o.yl == me.yl) && !own_keep(o.net, net) && near(o, me, c.space, false)) {
          return "cut " + label(o);
        }
      }
    }
    for (int l : {k, k - 1}) {
      if (l < 0 || L[l].bump == 0) {
        continue;
      }
      const auto p = pad_rect(k, l, x, y, net);
      for (const auto& [key, v] : pads[l]) {
        for (const auto& o : v) {
          const bool same = o.net == net || o.net == provisional;
          if (!own_keep(o.net, net) && near(o, p, same ? L[l].spacing : wide_spacing(L[l], o.width()), same)) {
            return L[l].name + " pad " + label(o);
          }
        }
      }
      if (!pad_corners_clear(l, p, L[l].horiz ? y : x)) {
        return L[l].name + " pad beside a line end or a pad on the next track";
      }
    }
    return "nothing";
  }
  // Two vias of one net: do their pads on a shared layer face each other across a gap below the spacing?
  bool pads_notch(int k1, int x1, int y1, int k2, int x2, int y2) const {
    if (!any_bump || std::abs(k1 - k2) > 1) {
      return false;
    }
    for (int l : {k1, k1 - 1}) {
      if (l < 0 || L[l].bump == 0 || (l != k2 && l != k2 - 1)) {
        continue;
      }
      const auto a = pad_rect(k1, l, x1, y1, 0), b = pad_rect(k2, l, x2, y2, 0);
      const int64_t dx = std::max({0, a.xl - b.xh, b.xl - a.xh}), dy = std::max({0, a.yl - b.yh, b.yl - a.yh});
      if ((dx > 0 || dy > 0) && dx * dx + dy * dy < int64_t(L[l].spacing) * L[l].spacing) {
        return true;
      }
    }
    return false;
  }
  bool pads_clear(int k, int x, int y, int net) const {
    for (int l : {k, k - 1}) {
      if (l >= 0 && L[l].bump > 0 && (!rect_clear(l, pad_rect(k, l, x, y, net), net) || !pad_corners_clear(l, pad_rect(k, l, x, y, net), L[l].horiz ? y : x))) {
        return false;
      }
      if (l >= 0 && l < int(L.size()) && L[l].wide_pad && !pad_clear_of_wires(l, pad_rect(k, l, x, y, net), net, L[l].horiz ? y : x)) {
        return false;
      }
    }
    return true;
  }
  // The pads of vias on track u that stick out beside its wire and reach into [from, to] along it: their owner and extent.
  template <typename Visit>
  void pads_on_track(int l, int u, int from, int to, const Visit& visit) const {
    const auto& ly = L[l];
    const int lo = ly.tc[u] - ly.w / 2, hi = ly.tc[u] + ly.w / 2;
    for (int a = from / bucket; a <= to / bucket; ++a) {
      for (int b = lo / bucket; b <= hi / bucket; ++b) {
        const auto it = pads[l].find(ly.horiz ? bkey(a, b) : bkey(b, a));
        if (it == pads[l].end()) {
          continue;
        }
        for (const auto& o : it->second) {
          const auto [plo, phi, alo, ahi] = ly.horiz ? std::array{o.yl, o.yh, o.xl, o.xh} : std::array{o.xl, o.xh, o.yl, o.yh};
          if ((is_wire(o.net) || o.net == provisional) && plo <= lo && phi >= hi && phi - plo > ly.w && alo <= to && ahi >= from) {
            visit(o.net, alo, ahi);
          }
        }
      }
    }
  }
  // A via pad p, wider than its wire on the track at `centre`, against the line ends and the pads on the tracks beside it, and
  // against the corners of fixed metal. The spacing between their sides is checked elsewhere.
  bool pad_corners_clear(int l, const Cut& p, int centre) const {
    const auto& ly = L[l];
    if (!ly.legal || (ly.horiz ? p.yh - p.yl : p.xh - p.xl) <= ly.w) {
      return true;
    }
    const auto [alo, ahi] = ly.horiz ? std::array{p.xl, p.xh} : std::array{p.yl, p.yh};
    const int t = find(ly.tc, centre);
    bool clear = true;
    for (const int u : {t - 1, t + 1}) {
      if (t < 0 || !adjacent(l, t, u)) {
        continue;
      }
      const auto& segs = ly.tr[u].s;
      auto it = std::lower_bound(segs.begin(), segs.end(), alo - ly.pad_end.apart, [](const Seg& seg, int lo) { return seg.hi < lo; });
      for (; clear && it != segs.end() && it->lo <= ahi + ly.pad_end.apart; ++it) {
        clear = !is_wire(it->net) || skipped(it->net) || ly.pad_end.ok(alo, ahi, it->lo, it->hi);
      }
      pads_on_track(l, u, alo - ly.pad_pad.apart, ahi + ly.pad_pad.apart,
                    [&](int net, int olo, int ohi) { clear = clear && (skipped(net) || ly.pad_pad.ok(alo, ahi, olo, ohi)); });
    }
    const int reach = std::max(ly.pad_end.apart, ly.pad_pad.apart);
    const ph::Rect pad{double(p.xl), double(p.yl), double(p.xh), double(p.yh)};
    for (int bx = (p.xl - reach) / bucket; clear && bx <= (p.xh + reach) / bucket; ++bx) {
      for (int by = (p.yl - reach) / bucket; clear && by <= (p.yh + reach) / bucket; ++by) {
        if (const auto it = pads[l].find(bkey(bx, by)); it != pads[l].end()) {
          clear = std::ranges::all_of(it->second, [&](const Cut& o) {
            const bool diagonal = (o.xl > p.xh || o.xh < p.xl) && (o.yl > p.yh || o.yh < p.yl);
            return o.net >= 0 || o.net == provisional || is_keep(o.net) || !diagonal || ly.legal(pad, {double(o.xl), double(o.yl), double(o.xh), double(o.yh)});
          });
        }
      }
    }
    return clear;
  }
  // A pad on a wide_pad layer against the wires of other nets, fixed metal and supply on the tracks beside it. The pad
  // is wide metal: it keeps the spacing the width table gives for its width. Only the via's own track (centre) is left
  // to the interval rules; any other track the pad reaches across is checked.
  bool pad_clear_of_wires(int l, const Cut& p, int net, int centre) const {
    const auto& ly = L[l];
    const int plo = ly.horiz ? p.yl : p.xl, phi = ly.horiz ? p.yh : p.xh;  // across the tracks
    const int alo = ly.horiz ? p.xl : p.yl, ahi = ly.horiz ? p.xh : p.yh;  // along them
    const int s = wide_spacing(ly, std::min(phi - plo, ahi - alo));
    const int reach = std::max(s, ly.spacing);  // either the wide-pad rule or a same-net notch
    auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - s - ly.w / 2);
    for (; b != ly.tc.end() && *b <= phi + s + ly.w / 2; ++b) {
      const int c = *b;
      if (c == centre) {
        continue;  // the via's own track: the interval rules handle it
      }
      const int gap_across = std::max(plo - (c + ly.w / 2), (c - ly.w / 2) - phi);
      const auto& segs = ly.tr[b - ly.tc.begin()].s;
      // Track intervals are disjoint and sorted. Both ends of a long wire must participate in this query.
      auto it = std::lower_bound(segs.begin(), segs.end(), int64_t(alo) - reach, [](const Seg& seg, int64_t lo) { return seg.hi < lo; });
      for (; it != segs.end() && it->lo <= int64_t(ahi) + reach; ++it) {
        const auto& sg = *it;
        if (own_keep(sg.net, net) || skipped(sg.net)) {
          continue;
        }
        const int gap_along = std::max(alo - sg.hi, sg.lo - ahi);
        const int64_t dx = std::max(0, gap_across), dy = std::max(0, gap_along);
        if (sg.net == net) {
          // Touching metal on the same net merges. A smaller-than-spacing gap between these shapes forms a notch.
          if ((dx > 0 || dy > 0) && dx * dx + dy * dy < int64_t(ly.spacing) * ly.spacing) {
            return false;
          }
          continue;
        }
        if (dx * dx + dy * dy < int64_t(s) * s) {
          return false;
        }
      }
    }
    return true;
  }
  // Wire metal from lo to hi on track t of a wide_pad layer against the pads of other nets' vias and the off-track
  // fixed and supply metal (net < 0) beside it, each at the spacing its width asks for.
  bool wire_clear_of_pads(int l, int t, int lo, int hi, int net) const {
    const auto& ly = L[l];
    const int c = ly.tc[t];
    const Cut w = ly.horiz ? Cut{lo, c - ly.w / 2, hi, c + ly.w / 2, net} : Cut{c - ly.w / 2, lo, c + ly.w / 2, hi, net};
    const int reach = std::max(ly.spacing, ly.wide_clear);
    for (int bx = (w.xl - reach) / bucket; bx <= (w.xh + reach) / bucket; ++bx) {
      for (int by = (w.yl - reach) / bucket; by <= (w.yh + reach) / bucket; ++by) {
        const auto it = pads[l].find(bkey(bx, by));
        if (it == pads[l].end()) {
          continue;
        }
        for (const auto& o : it->second) {
          if (own_keep(o.net, net) || skipped(o.net)) {
            continue;
          }
          const int pc = ly.horiz ? (o.yl + o.yh) / 2 : (o.xl + o.xh) / 2;
          if (o.net >= 0 && pc == c) {
            continue;  // a pad on this very track: the interval rules handle it
          }
          const int64_t dx = std::max({0, o.xl - w.xh, w.xl - o.xh});
          const int64_t dy = std::max({0, o.yl - w.yh, w.yl - o.yh});
          if (o.net == net || o.net == provisional) {  // its own pad: one shape when touching, a notch when apart
            if ((dx > 0 || dy > 0) && dx * dx + dy * dy < int64_t(ly.spacing) * ly.spacing) {
              return false;
            }
            continue;
          }
          const int64_t s = wide_spacing(ly, o.width());
          if (dx * dx + dy * dy < s * s) {
            return false;
          }
        }
      }
    }
    return true;
  }
  // The piece of first-layer metal a jogged pin access adds between the via's track and the state's track.
  Cut jog_bar(const Cand& c, int net) const {
    const auto& ly = L[0];
    const int to = ly.tc[c.t], from = ly.horiz ? c.y : c.x, at = ly.horiz ? c.x : c.y;
    const int lo = std::min(from, to), hi = std::max(from, to);
    return ly.horiz ? Cut{at - ly.w / 2, lo, at + ly.w / 2, hi, net} : Cut{lo, at - ly.w / 2, hi, at + ly.w / 2, net};
  }
  // Half of the via pad along the first layer: the stretch of the via's track a jogged access holds.
  int jog_pad_half() const {
    const auto& r = CL[0].upper_pad;
    return int(L[0].horiz ? std::max(-r.xl, r.xh) : std::max(-r.yl, r.yh));
  }
  bool jog_notch(const Cand& c, int cut, int x, int y) const {
    if (!c.jog || cut != 1 || !L[0].bump) {
      return false;
    }
    const auto a = jog_bar(c, 0), b = pad_rect(cut, 0, x, y, 0);
    const int64_t dx = std::max({0, a.xl - b.xh, b.xl - a.xh}), dy = std::max({0, a.yl - b.yh, b.yl - a.yh});
    return (dx || dy) && dx * dx + dy * dy < int64_t(L[0].spacing) * L[0].spacing;
  }
  bool jog_ok(int ni, const Cand& c) const {
    // The pad is shorter than a wire end past a via: free_range() keeps the latter's distance.
    const int at = L[0].horiz ? c.x : c.y;
    const auto clear = [&](int t, int half) {
      int fl, fh;
      free_range(0, t, ni, at, fl, fh);
      const int slack = L[0].ext - half;
      return at >= fl - slack && at <= fh + slack;
    };
    return clear(c.t - c.jog, jog_pad_half()) && (std::abs(c.jog) < 2 || clear(c.t - c.jog / 2, L[0].w / 2)) && rect_clear(0, jog_bar(c, ni), ni);
  }
  // Metal of `net` on routed layer l that is not a wire on a track (a via pad, a jog): does it keep its distance?
  bool rect_clear(int l, const Cut& p, int net) const {
    {
      const int reach = std::max(L[l].spacing, L[l].wide_clear);
      for (int bx = (p.xl - reach) / bucket; bx <= (p.xh + reach) / bucket; ++bx) {
        for (int by = (p.yl - reach) / bucket; by <= (p.yh + reach) / bucket; ++by) {
          const auto it = pads[l].find(bkey(bx, by));
          if (it == pads[l].end()) {
            continue;
          }
          for (const auto& o : it->second) {
            if (own_keep(o.net, net) || skipped(o.net)) {
              continue;
            }
            const int64_t dx = std::max({0, o.xl - p.xh, p.xl - o.xh});
            const int64_t dy = std::max({0, o.yl - p.yh, p.yl - o.yh});
            if (o.net == net || o.net == provisional) {
              // Pads of one net (a path being committed holds its own vias provisionally) may touch or overlap. Apart
              // but closer than the spacing, the parts beside the wire face each other across a notch.
              if ((dx > 0 || dy > 0) && dx * dx + dy * dy < int64_t(L[l].spacing) * L[l].spacing) {
                return false;
              }
              continue;
            }
            const int64_t r = wide_spacing(L[l], o.width());  // fixed metal can be wide
            if (dx * dx + dy * dy < r * r) {
              return false;
            }
          }
        }
      }
    }
    return true;
  }
  void pad_metal(int l, const Cut& p, bool add) {
    for (int bx = p.xl / bucket; bx <= p.xh / bucket; ++bx) {
      for (int by = p.yl / bucket; by <= p.yh / bucket; ++by) {
        auto& v = pads[l][bkey(bx, by)];
        if (add) {
          v.push_back(p);
          continue;
        }
        for (size_t i = 0; i < v.size(); ++i) {
          if (v[i].net == p.net && v[i].xl == p.xl && v[i].yl == p.yl && v[i].xh == p.xh && v[i].yh == p.yh) {
            v[i] = v.back();
            v.pop_back();
            break;
          }
        }
      }
    }
  }
  void pads_edit(int k, int x, int y, int net, bool add) {
    for (int l : {k, k - 1}) {
      if (l >= 0 && L[l].bump > 0) {
        pad_metal(l, pad_rect(k, l, x, y, net), add);
      }
    }
  }
  void add_cut_rect(int k, int xl, int yl, int xh, int yh, int net) {
    auto& c = CL[k];
    for (int bx = xl / bucket; bx <= xh / bucket; ++bx) {
      for (int by = yl / bucket; by <= yh / bucket; ++by) {
        c.buckets[bkey(bx, by)].push_back({xl, yl, xh, yh, net});
      }
    }
  }
  void add_cut(int k, int x, int y, int net) {
    add_cut_rect(k, x - CL[k].hx, y - CL[k].hy, x + CL[k].hx, y + CL[k].hy, net);
    pads_edit(k, x, y, net, true);
  }
  void del_cut(int k, int x, int y, int net) {
    pads_edit(k, x, y, net, false);
    auto& c = CL[k];
    const int xl = x - c.hx, xh = x + c.hx, yl = y - c.hy, yh = y + c.hy;
    for (int bx = xl / bucket; bx <= xh / bucket; ++bx) {
      for (int by = yl / bucket; by <= yh / bucket; ++by) {
        auto& v = c.buckets[bkey(bx, by)];
        for (size_t i = 0; i < v.size(); ++i) {
          if (v[i].net == net && v[i].xl == xl && v[i].yl == yl) {
            v[i] = v.back();
            v.pop_back();
            break;
          }
        }
      }
    }
  }

  // ---------- obstacles ----------
  void block(int l, int t, int lo, int hi, int net) {
    auto& T = L[l].tr[t].s;
    auto it = std::lower_bound(T.begin(), T.end(), lo, [](const Seg& s, int v) { return s.hi < v; });
    auto e = it;
    while (e != T.end() && e->lo <= hi) {
      if (e->net != net) {
        for (int owner : {e->net, net}) {  // a cell whose shape fused with something else stays where it is
          if (owner <= -10) {
            pinned.insert(-10 - owner);
          }
        }
        const bool fence_lo = (lo > e->lo || virtual_lo(net)) && (lo < e->lo || virtual_lo(e->net));
        const bool fence_hi = (hi < e->hi || virtual_hi(net)) && (hi > e->hi || virtual_hi(e->net));
        net = fence_lo ? (fence_hi ? worker_fence : worker_fence_lo) : (fence_hi ? worker_fence_hi : -1);
      }
      lo = std::min(lo, e->lo);
      hi = std::max(hi, e->hi);
      ++e;
    }
    it = T.erase(it, e);
    T.insert(it, {lo, hi, net});
  }
  void reserve_worker_edges() {
    // A worker can turn a wire near the edge only if its via also
    // clears a mirror-image via in the neighbor. Reserve half the
    // clearance on each side. Only a planned perpendicular port may
    // run all the way to the edge, where the two half bars meet.
    std::map<std::string, std::set<std::pair<int, int>>> ports;
    for (const auto& t : fp.terminals) {
      if (t.use != "POWER" && t.use != "GROUND") {
        for (const auto& shape : t.shapes) {
          ports[shape.layer].emplace(t.x, t.y);
        }
      }
    }
    const auto reserve = [&](const ph::Rect& r) {
      for (size_t l = 0; l < L.size(); ++l) {
        const auto& ly = L[l];
        const int low = int(ly.horiz ? r.xl : r.yl), high = int(ly.horiz ? r.xh : r.yh);
        int margin = ly.w / 2 + ly.bump + (ly.spacing + 1) / 2;
        for (size_t k = l; k < CL.size() && k <= l + 1; ++k) {
          const auto& cut = CL[k];
          margin = std::max(margin, (ly.horiz ? cut.hy : cut.hx) + (std::max(cut.space, cut.cross_reach) + 1) / 2);
        }
        const int first = int(ly.horiz ? r.yl : r.xl) - margin + 1, last = int(ly.horiz ? r.yh : r.xh) + margin - 1;
        const auto& pins = ports[ly.name];
        for (auto t = std::lower_bound(ly.tc.begin(), ly.tc.end(), first); t != ly.tc.end() && *t <= last; ++t) {
          // block() takes metal coordinates and free_range() charges
          // full end spacing against it. Move the virtual obstacle
          // back accordingly. Never merge it into the actual bar.
          const auto inset = [&](int end) {
            const auto p = ly.horiz ? std::pair{end, *t} : std::pair{*t, end};
            return std::max(1, pins.contains(p) ? ly.e2e : ly.e2e / 2);
          };
          const int lo = low + inset(low), hi = high - inset(high);
          if (lo <= hi) {
            block(int(l), int(t - ly.tc.begin()), lo, hi, worker_fence);
          }
        }
        ++stat["worker_blockage_rects"];
      }
    };
    for (const auto& b : opt.worker_exterior) {
      reserve({b[0], b[1], b[2], b[3]});
    }
    const auto mask = [&](const auto& b) {
      if (!b.soft && b.component.empty()) {
        for (const auto& r : b.rectangles) {
          reserve(r);
        }
      }
    };
    for (const auto& b : fp.blockages) {
      mask(b);
    }
    if (fp.blockages.empty()) {
      for (const auto& b : fp.snapshot_blockages) {
        if (b.placement) {
          mask(b);
        }
      }
    }
  }

  // The width the spacing rules read in an obstruction of a macro. One block often covers many thin wires, so a library can name a
  // width for it (LEF DESIGNRULEWIDTH), and unless it says otherwise (USEMINSPACING OBS OFF) the minimum spacing is enough.
  // INT32_MAX: the width it has.
  int obs_width(const ph::Shape& sh, int64_t dbu) const {
    const auto rule = ph::effective_obs_rule(tech, sh);
    return rule.kind == ph::Obstruction_rule::design_rule_width ? int(ph::rule_dbu(rule.microns, dbu)) : INT32_MAX;
  }
  // `as_wide`: the rules read the shape as no wider than this.
  void obstacle(const std::string& layer, const ph::Rect& r, int net, int as_wide = INT32_MAX, int clock_owner = -1) {
    for (size_t k = 0; k < CL.size(); ++k) {
      if (CL[k].name == layer) {
        add_cut_rect(int(k), int(r.xl), int(r.yl), int(r.xh), int(r.yh), net);
        return;
      }
    }
    for (size_t l = 0; l < L.size(); ++l) {
      auto& ly = L[l];
      if (ly.name != layer) {
        continue;
      }
      const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
      const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
      const bool wide = std::min(phi - plo, as_wide) > ly.w;
      const int clear = wide_spacing(ly, std::min(phi - plo, as_wide));
      // A standard wire centred on a track obeys the interval rules, so only that track is touched.
      const int on_track = phi - plo == ly.w ? find(ly.tc, (plo + phi) / 2) : -1;
      if (on_track >= 0 && plo == ly.tc[on_track] - ly.w / 2) {
        block(int(l), on_track, alo, ahi, net);
        if (clock_owner >= 0 && opt.soft_spacing) {
          protect_run(int(l), on_track, {alo, ahi, clock_owner});
        }
        return;
      }
      // A via pad of a wire in the frame is like the pads of this run: a part of the wire on its track, whose end is the
      // one the metal has. Wires and pads on the tracks beside it keep their distance by the rules for pads.
      const int centre = net == frame_wire && phi - plo <= ly.w + 2 * ly.bump ? find(ly.tc, (plo + phi) / 2) : -1;
      if (centre >= 0 && plo + phi == 2 * ly.tc[centre]) {
        if (ly.bump > 0) {
          pad_metal(int(l), {int(r.xl), int(r.yl), int(r.xh), int(r.yh), net}, true);
        }
        const int past = wide ? std::max(0, clear - ly.e2e) : 0;  // R1 adds the end-to-end spacing
        block(int(l), centre, alo - past, ahi + past, net);
        return;
      }
      // Ends near an off-track corner violate the corner spacing. Where via pads are wider than the wire, the shape
      // is also kept with the pads, so that a pad on a nearby track keeps its distance (R5): the track itself stays
      // open to wires, which is what a pin with one track to land on needs.
      if (ly.bump > 0 || ly.row_pins) {
        pad_metal(int(l), {int(r.xl), int(r.yl), int(r.xh), int(r.yh), net <= -10 ? net : -1, as_wide}, true);
      }
      const int reach = std::max(clear, ly.cs);
      // With a run-length table the wide spacing applies over the parallel run. A wire running into the
      // shape's end faces it over its own width, and a wire beside the shape may run along it as far as its gap
      // allows (obstacle_prl). Without one, the largest spacing of the row everywhere.
      const bool prl = wide && !ly.prl_len.empty();
      auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - reach - ly.w);
      for (; b != ly.tc.end() && *b <= phi + reach + ly.w; ++b) {
        const int c = *b;
        const int gap = std::max(plo - (c + ly.w / 2), (c - ly.w / 2) - phi);
        if (gap >= reach) {
          continue;
        }
        if (prl && obstacle_prl(int(l), int(b - ly.tc.begin()), gap, std::min({phi - plo, ahi - alo, as_wide}), alo, ahi, net)) {
          continue;
        }
        // Wide metal keeps the wide spacing past its ends as well; R1 adds the end-to-end spacing to this margin.
        const int m = wide ? std::max(0, clear - ly.e2e) + (gap <= 0 ? 0 : ly.cs) : gap <= 0 ? 0 : ly.cs;
        block(int(l), int(b - ly.tc.begin()), alo - m, ahi + m, net <= -10 ? net : -1);
      }
      return;
    }
  }

  // obstacle() for track t of layer l, `gap` beside a shape `width` wide that spans [alo, ahi] along the tracks, where
  // the layer's width table depends on the parallel run (Layer::prl_len). A wire on a track that runs into the shape
  // (gap <= 0) faces it with its end, a parallel run of its own width. A wire beside the shape keeps the spacing of
  // the run it has along the shape's span: the track is closed only where a piece would overlap the span by the
  // longest run the gap allows (prl_run_max), less what via pads add at a piece's ends; the stretches at both ends of
  // the span stay open. Returns false for a track the general rule serves (closer than the short-run spacing, or
  // beyond the longest-run spacing but within the corner spacing).
  bool obstacle_prl(int l, int t, int gap, int width, int alo, int ahi, int net) {
    const auto& ly = L[l];
    const int owner = net <= -10 ? net : -1;
    if (gap <= 0) {
      const int m = std::max(0, prl_spacing(ly, width, ly.w) - ly.e2e);
      block(l, t, alo - m, ahi + m, owner);
      return true;
    }
    const int run = prl_run_max(ly, width, gap);
    if (run == 0 || run == INT32_MAX) {
      return false;
    }
    const int keep = run - 1 - pad_overhang(l);  // the most metal of a piece that may lie beside the span
    if (keep <= 0) {
      return false;
    }
    // a piece's metal ends e2e before a closed stretch (free_range), so these bounds hold every overlap to `keep`
    int lo = alo + keep + ly.e2e, hi = ahi - keep - ly.e2e;
    if (lo > hi) {
      if (ahi - alo <= keep) {
        return true;  // the span is shorter than the run: any piece beside it keeps the spacing
      }
      std::swap(lo, hi);
    }
    block(l, t, lo, hi, owner);
    ++stat["prl_tracks_windowed"];
    return true;
  }
  // A macro edge pin's landing on track u of layer l beside the macro, around `pc` along the track. obstacle_prl closed
  // the track along the macro for wires that run beside it; a short piece at the landing keeps only the spacing of its
  // short run. Open a stretch there no longer than every shape of the macro on the layer allows by its gap (and, to
  // stay local, at most u(150) to each side), where the macro's own keep-out is all that holds the track.
  void open_landing(int c, int l, int u, int pc) {
    const auto& ly = L[l];
    if (ly.prl_len.empty()) {
      return;
    }
    const auto& comp = fp.components[c];
    const auto& m = tech.macros.at(comp.macro.str());
    const int id = -10 - c;
    const int tc = ly.tc[u];
    const int over = pad_overhang(l);
    int half = this->u(150);
    int span_lo = INT32_MAX, span_hi = INT32_MIN;  // of the shapes that limit the piece
    const auto limit = [&](const ph::Shape& sh, int as_wide) {
      if (sh.layer != ly.name) {
        return;
      }
      const auto r = ph::placed_rect(m, comp.place, fp.dbu, sh.rect);
      const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
      const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
      if (ahi < pc - half - over - ly.e2e || alo > pc + half + over + ly.e2e) {
        return;  // beyond the stretch along the track
      }
      const int gap = std::max(plo - (tc + ly.w / 2), (tc - ly.w / 2) - phi);
      const int run = gap <= 0 ? 0 : prl_run_max(ly, std::min({phi - plo, ahi - alo, as_wide}), gap);
      if (run == INT32_MAX) {
        return;
      }
      span_lo = std::min(span_lo, alo);
      span_hi = std::max(span_hi, ahi);
      half = std::min(half, (run - 1) / 2 - over);  // the piece and its pads overlap the shape by less than the run
    };
    for (const auto& o : m.obstructions) {
      limit(o, obs_width(o, fp.dbu));
    }
    for (const auto& [pn, p] : m.pins) {
      for (const auto& sh : p.shapes) {
        limit(sh, INT32_MAX);
      }
    }
    if (span_lo > span_hi || half < ly.ext || 2 * half < std::max(ly.minlen_dn, ly.minlen_up) - 2 * ly.ext) {
      return;
    }
    auto& T = L[l].tr[u].s;
    const int lo = pc - half - ly.e2e, hi = pc + half + ly.e2e;  // closed stretches end here: metal fits [pc - half, pc + half]
    auto it = std::lower_bound(T.begin(), T.end(), lo, [](const Seg& s, int v) { return s.hi < v; });
    auto e = it;
    for (; e != T.end() && e->lo <= hi; ++e) {
      if (e->net != id) {
        return;  // another owner's metal or keep-out shares the stretch
      }
    }
    if (it == e) {
      return;
    }
    // Where the macro goes on past the stretch, a closed end stays there: a wire that passed it would run beside the macro for
    // longer than the piece.
    std::vector<Seg> rest;
    if (it->lo < lo || (span_lo < pc - half && (it == T.begin() || std::prev(it)->hi < lo - grid))) {
      rest.push_back({std::min(it->lo, lo - grid), lo, id});
    }
    if ((e - 1)->hi > hi || (span_hi > pc + half && (e == T.end() || e->lo > hi + grid))) {
      rest.push_back({hi, std::max((e - 1)->hi, hi + grid), id});
    }
    it = T.erase(it, e);
    T.insert(it, rest.begin(), rest.end());
    ++stat["edge_pin_landings_opened"];
  }
  void guard_block_pin(Layer& ly, int plo, int phi, int lo, int hi, bool bar) {
    if (phi - plo != ly.w || lo >= hi) {
      return;
    }
    const int t = find(ly.tc, (plo + phi) / 2);
    if (t < 0 || ly.tc[t] - ly.w / 2 != plo) {
      return;
    }
    // A short, unused pin can expose ends in both directions. The track
    // rules are derived from legal wire lengths and miss those corners.
    int reach = 0;
    if (!bar && hi - lo < ly.minlen) {
      if (!row_pin_rules) {
        row_pin_rules.emplace(tech, fp);
      }
      reach = int(row_pin_rules->clearance(ly.name).value_or(0));
    }
    for (int u : {t - 1, t + 1}) {
      if (adjacent(int(&ly - L.data()), t, u)) {
        ly.tr[u].block_pins.push_back({lo, hi, plo, reach});
      }
    }
  }
  // Upper-layer shapes of a cell (obstructions and non-M1 pin metal) are owned by the cell so that they can move
  // with it: owner id -10 - component.
  bool comp_obstacles(int ci, bool insert) {
    const auto& c = fp.components[ci];
    if (!insert && !margin_guests.empty() && !margin_guests[size_t(ci)] && over_margin(c.place.x, c.place.y, cinfo[ci].w)) {
      return false;
    }
    if (!insert && !global_site(ci, int(c.place.x), int(c.place.y), false)) {
      return false;
    }
    const auto& m = tech.macros.at(c.macro.str());
    const int id = -10 - ci;
    bool ok = true;
    const auto each = [&](const ph::Shape& sh, int as_wide) {
      if (!above_pins(sh.layer)) {
        return;
      }
      const auto r = ph::placed_rect(m, c.place, fp.dbu, sh.rect);
      if (insert) {
        obstacle(sh.layer, r, id, as_wide);
      } else {
        ok = ok && obstacle_fits(sh.layer, r, id, -1, as_wide);
      }
    };
    for (const auto& o : m.obstructions) {
      each(o, obs_width(o, fp.dbu));
    }
    for (const auto& [pn, p] : m.pins) {
      const bool supply = supply_pin(p);
      const bool wired = !supply && pin_net.count(c.name.str() + "/" + pn) > 0;
      for (const auto& sh : p.shapes) {
        if (supply && carried_by_row(m, sh)) {
          continue;
        }
        if (wired && routed_metal(sh.layer)) {
          if (insert) {
            pinned.insert(ci);
            // Standard cells install their connected straps in update_cell_pins.
            // A block instead reserves an extension outside the footprint.
            // Keep the pin itself occupied even on a layer without a block OBS.
            if (m.klass.starts_with("BLOCK")) {
              each(sh, INT32_MAX);
            }
          } else {              // the strap must clear the wires already there, like any other shape of the cell
            ok = ok && obstacle_fits(sh.layer, ph::placed_rect(m, c.place, fp.dbu, sh.rect), id, pin_net.at(c.name.str() + "/" + pn));
          }
          continue;
        }
        each(sh, INT32_MAX);
        if (insert && !supply && !cinfo[ci].movable && m.klass.starts_with("BLOCK")) {
          auto ly = std::ranges::find(L, sh.layer, &Layer::name);
          if (ly != L.end()) {
            const auto r = ph::placed_rect(m, c.place, fp.dbu, sh.rect);
            guard_block_pin(*ly, int(std::lround(ly->horiz ? r.yl : r.xl)), int(std::lround(ly->horiz ? r.yh : r.xh)),
                            int(std::lround(ly->horiz ? r.xl : r.yl)), int(std::lround(ly->horiz ? r.xh : r.yh)), false);
          }
        }
      }
    }
    return ok;
  }
  // Take the shapes a cell owns out of the tracks and cut buckets. They all lie within the cell footprint plus the
  // margin an obstacle is inflated by, so only that neighbourhood is searched.
  void remove_owner(int id) {
    const int c = -10 - id;
    txn_cell(c);
    update_cell_pins(c, false);
    const auto& pl = fp.components[c].place;
    const int m = own_margin;
    const int xl = int(pl.x) - m, xh = int(pl.x) + cinfo[c].w + m, yl = int(pl.y) - m, yh = int(pl.y) + row_h + m;
    for (auto& ly : L) {
      auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), ly.horiz ? yl : xl);
      for (; b != ly.tc.end() && *b <= (ly.horiz ? yh : xh); ++b) {
        auto& t = ly.tr[b - ly.tc.begin()];
        if (!t.s.empty()) {
          t.s.erase(std::remove_if(t.s.begin(), t.s.end(), [&](const Seg& sg) { return sg.net == id; }), t.s.end());
        }
      }
    }
    for (auto& cl : CL) {
      for (int bx = xl / bucket - 1; bx <= xh / bucket + 1; ++bx) {
        for (int by = yl / bucket - 1; by <= yh / bucket + 1; ++by) {
          const auto it = cl.buckets.find(bkey(bx, by));
          if (it != cl.buckets.end()) {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Cut& k) { return k.net == id; }), v.end());
          }
        }
      }
    }
    for (size_t l = 0; l < pads.size(); ++l) {
      if (L[l].bump == 0 && !L[l].row_pins) {
        continue;
      }
      for (int bx = xl / bucket - 1; bx <= xh / bucket + 1; ++bx) {
        for (int by = yl / bucket - 1; by <= yh / bucket + 1; ++by) {
          const auto it = pads[l].find(bkey(bx, by));
          if (it != pads[l].end()) {
            auto& v = it->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Cut& k) { return k.net == id; }), v.end());
          }
        }
      }
    }
  }
  // Would this obstacle keep its distance from the wires already there?
  bool stop_hit = false;                              // opt.stop_frac was reached
  std::vector<livehd::routing::Pin_slack> pin_slack;  // from the frame, in place of the opt.timing file
  std::map<std::pair<std::string, std::string>, double> drives;  // Frame::drives: ohm by macro and pin
  double pin_ff = 0;
  mutable std::string fit_why;                        // for the settle diagnostic: the first thing a cell shape ran into
  // `net`: the net wired to the shape's pin (its own via pads may touch it), -1 for an obstruction or a free pin. `as_wide`: as in
  // obstacle().
  bool obstacle_fits(const std::string& layer, const ph::Rect& r, int id, int net = -1, int as_wide = INT32_MAX) const {
    for (size_t k = 0; k < CL.size(); ++k) {
      if (CL[k].name == layer) {
        const auto& c = CL[k];
        for (int bx = (int(r.xl) - c.space) / bucket; bx <= (int(r.xh) + c.space) / bucket; ++bx) {
          for (int by = (int(r.yl) - c.space) / bucket; by <= (int(r.yh) + c.space) / bucket; ++by) {
            auto it = c.buckets.find(bkey(bx, by));
            if (it == c.buckets.end()) {
              continue;
            }
            for (const auto& o : it->second) {
              const int64_t dx = std::max({0, o.xl - int(r.xh), int(r.xl) - o.xh}), dy = std::max({0, o.yl - int(r.yh), int(r.yl) - o.yh});
              // Another cell's cuts are legal beside this one: cells abut by design, and the sites keep them apart.
              if (o.net != id && !is_cell_owner(o.net) && !skipped(o.net) && dx * dx + dy * dy < int64_t(c.space) * c.space) {
                fit_why = "cut " + layer + " " + owner_label(o.net);
                return false;
              }
            }
          }
        }
        return true;
      }
    }
    for (const auto& ly : L) {
      if (ly.name != layer) {
        continue;
      }
      const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
      const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
      const auto taken = [&](size_t track) {
        for (const auto& sg : ly.tr[track].s) {
          if (sg.net != id && sg.net != row_rail && !is_cell_owner(sg.net) && !skipped(sg.net) && sg.hi > alo - ly.e2e - ly.cs
              && sg.lo < ahi + ly.e2e + ly.cs) {
            fit_why = ly.name + " track " + std::to_string(ly.tc[track]) + " " + owner_label(sg.net) + " [" + std::to_string(sg.lo) + ","
                      + std::to_string(sg.hi) + "] vs shape [" + std::to_string(alo) + "," + std::to_string(ahi) + "]";
            return true;
          }
        }
        return false;
      };
      // The same reading of the shape as obstacle() makes when it enters it: a bar of the standard width centred
      // on a track is a wire of that track and meets only what is on it; other narrow metal keeps the minimum
      // spacing, and wide metal follows the wide-spacing rule.
      const int on_track = phi - plo == ly.w ? find(ly.tc, (plo + phi) / 2) : -1;
      if (on_track >= 0 && plo == ly.tc[on_track] - ly.w / 2) {
        if (taken(size_t(on_track))) {
          return false;
        }
        // R2 as place() reads it: an end of the bar may not face a wire end on a neighbouring track within the
        // corner spacing. A wire entering later is lengthened past the bar's end; the bar cannot be, so it does not
        // fit there.
        const int l = int(&ly - L.data());
        for (int u : {on_track - 1, on_track + 1}) {
          if (!adjacent(l, on_track, u)) {
            continue;
          }
          for (const auto& sg : ly.tr[u].s) {
            if (!is_wire(sg.net) || skipped(sg.net)) {
              continue;
            }
            if (!ly.facing_ok(int64_t(sg.lo) - ahi) || !ly.facing_ok(int64_t(alo) - sg.hi)
                || (sg.lo < ahi && sg.hi > alo && (!ly.step_ok(int64_t(sg.hi) - ahi) || !ly.step_ok(int64_t(sg.lo) - alo)))) {
              return false;
            }
          }
        }
        return true;
      }
      const int reach = std::max(wide_spacing(ly, std::min(phi - plo, as_wide)), ly.cs);
      auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - reach - ly.w);
      for (; b != ly.tc.end() && *b <= phi + reach + ly.w; ++b) {
        if (std::max(plo - (*b + ly.w / 2), (*b - ly.w / 2) - phi) >= reach) {
          continue;
        }
        if (taken(size_t(b - ly.tc.begin()))) {
          return false;
        }
      }
      // R5 also applies when a cell moves beside an existing via. Check off-track cell metal against the protruding pad on the neighbouring track.
      if (ly.bump > 0) {
        const int l = int(&ly - L.data());
        const int xl = int(r.xl), yl = int(r.yl), xh = int(r.xh), yh = int(r.yh);
        const int sr = std::max(ly.spacing, ly.wide_clear);
        for (int bx = (xl - sr) / bucket; bx <= (xh + sr) / bucket; ++bx) {
          for (int by = (yl - sr) / bucket; by <= (yh + sr) / bucket; ++by) {
            const auto it = pads[l].find(bkey(bx, by));
            if (it == pads[l].end()) {
              continue;
            }
            for (const auto& o : it->second) {
              // The clock routed in an earlier stage arrives as frame
              // metal. Its via pads need the same clearance as live vias.
              if (!is_wire(o.net) || o.net == net || skipped(o.net)) {
                continue;
              }
              const int64_t dx = std::max({0, o.xl - xh, xl - o.xh}), dy = std::max({0, o.yl - yh, yl - o.yh});
              const int64_t s = wide_spacing(ly, std::min({phi - plo, as_wide, o.width()}));
              if (dx * dx + dy * dy < s * s) {
                fit_why = ly.name + " pad " + owner_label(o.net);
                return false;
              }
            }
          }
        }
      }
    }
    return true;
  }

  // ---------- rows and what cells may not use ----------
  std::map<int, std::vector<std::pair<int, int>>> row_parts;  // row y -> its ROW statements as [lo, hi), sorted
  std::map<int, int> gap_width;                               // pseudo cell -> width
  std::vector<ph::Rect> halo_rects;                           // opt.macro_halo: each macro body with its margin
  std::vector<char> margin_guests;                            // legalize_only: the cells that may stand in a margin. Empty: every cell may
  bool over_margin(int64_t x, int64_t y, int64_t w) const {
    return std::ranges::any_of(halo_rects, [&](const ph::Rect& r) { return x < r.xh && x + w > r.xl && y < r.yh && y + row_h > r.yl; });
  }
  // The cells that were placed late, and those that placement put into a row of a margin.
  std::vector<char> find_margin_guests() const {
    if (halo_rects.empty() || opt.open_margins) {
      return {};
    }
    std::vector<char> guests(cinfo.size());
    for (size_t c = 0; c < cinfo.size(); ++c) {
      const auto& cell = cinfo[c];
      guests[c] = livehd::gcell::placed_late(fp.components[c].name.view());
      for (auto row = std::ranges::lower_bound(row_ys, cell.gy - row_h + 1); !guests[c] && row != row_ys.end() && *row < cell.gy + row_h; ++row) {
        guests[c] = over_margin(cell.gx, *row, cell.w);
      }
    }
    return guests;
  }
  // A row can come as several ROW statements with space between them, and a placement blockage or a macro can cover
  // part of it. Each such stretch becomes a fixed pseudo cell of that row, so the row planner, the slides and the
  // pushes treat it like any other cell that does not move.
  // A macro (a block, or anything taller than a row) is not a cell of a row: the stretches it covers are closed.
  bool off_rows(int c) const {
    const auto m = tech.macros.find(fp.components[c].macro.str());
    return m != tech.macros.end() && !gap_width.contains(c) && (m->second.height * fp.dbu > row_h + 1 || m->second.klass.starts_with("BLOCK"));
  }
  static ph::Rect footprint(const ph::Macro& macro, const Ann_place& pose, int64_t dbu) {
    const double w = std::llround(macro.width * dbu), h = std::llround(macro.height * dbu);
    return ph::orient_rect({0, 0, w, h}, w, h, pose.orientation).translated(pose.x, pose.y);
  }
  void site_obstacles() {
    // The site and the row height are those of the rows. One site for the whole frame: the row plan, the slides and
    // the pushes count in sites.
    if (fp.rows.empty()) {
      throw std::runtime_error("the frame has no placement rows");
    }
    site = int(fp.rows.front().step);
    const auto first = tech.sites.find(fp.rows.front().site);
    if (site <= 0 || first == tech.sites.end()) {
      throw std::runtime_error("the rows name a site the LEF does not define, or have no site step");
    }
    row_h = int(std::llround(first->second.height * fp.dbu));
    for (const auto& r : fp.rows) {
      const auto s = tech.sites.find(r.site);
      if (r.step != site || s == tech.sites.end() || int(std::llround(s->second.height * fp.dbu)) != row_h) {
        throw std::runtime_error("the router serves rows of one site width and one height; row " + r.name + " differs");
      }
      row_parts[int(r.y)].emplace_back(int(r.x), int(r.x + r.count * r.step));
    }
    tech.macros["__rf_gap"];
    std::map<int, std::map<int, int>> closed;  // row y -> closed stretches, low end -> high end, disjoint
    const auto close = [&](int y, int lo, int hi, const char* why) {
      const auto& parts = row_parts.at(y);
      const int x0 = parts.front().first, xe = parts.back().second;
      lo = std::max(x0, x0 + (lo - x0 >= 0 ? (lo - x0) / site : -((x0 - lo + site - 1) / site)) * site);
      hi = std::min(xe, x0 + (hi - x0 + site - 1) / site * site);
      if (lo >= hi) {
        return;
      }
      // A stretch is closed once: a row split around a macro is closed by the split, and the macro adds nothing.
      auto& done = closed[y];
      std::vector<std::pair<int, int>> fresh;
      int at = lo;
      for (auto it = done.begin(); it != done.end() && it->first < hi; ++it) {
        if (it->second <= at) {
          continue;
        }
        if (it->first > at) {
          fresh.emplace_back(at, it->first);
        }
        at = std::max(at, it->second);
      }
      if (at < hi) {
        fresh.emplace_back(at, hi);
      }
      for (const auto& [flo, fhi] : fresh) {
        done[flo] = fhi;
        ph::Component c;
        c.name = "__rf_gap_" + std::to_string(fp.components.size());
        c.macro = "__rf_gap";
        c.place.x = flo;
        c.place.y = y;
        c.place.status = ph::Status::FIXED;
        gap_width[int(fp.components.size())] = fhi - flo;
        fp.components.push_back(std::move(c));
        ++stat[std::string("row_stretches_closed_by_") + why];
      }
    };
    for (auto& [y, parts] : row_parts) {
      std::sort(parts.begin(), parts.end());
      for (size_t i = 1; i < parts.size(); ++i) {
        if (parts[i].first < parts[i - 1].second || (parts[i].first - parts.front().first) % site != 0) {
          throw std::runtime_error("rf_route requires the ROW statements of one Y to share a site grid without overlap");
        }
      }
    }
    for (const auto& [y, parts] : row_parts) {
      for (size_t i = 1; i < parts.size(); ++i) {
        close(y, parts[i - 1].second, parts[i].first, "split_rows");
      }
    }
    const auto over_rows = [&](const ph::Rect& r, int skip_y, const char* why) {
      for (const auto& [y, parts] : row_parts) {
        if (y != skip_y && y < r.yh && y + row_h > r.yl) {
          close(y, int(r.xl), int(r.xh), why);
        }
      }
    };
    // Integrated placement frames may carry only the live placement blockages.
    // close() merges duplicate spans when DEF provenance also names the same gap.
    for (const auto& b : fp.blockages) {
      if (!b.soft) {
        for (const auto& r : b.rectangles) {
          over_rows(r, INT32_MIN, "blockages");
        }
      }
    }
    for (const auto& b : fp.snapshot_blockages) {
      if (b.placement && !b.soft) {
        for (const auto& r : b.rectangles) {
          over_rows(r, INT32_MIN, "blockages");
        }
      }
    }
    const size_t real = fp.components.size() - gap_width.size();
    for (size_t i = 0; i < real; ++i) {  // a cell taller than a row closes the other rows it covers
      const auto& c = fp.components[i];
      const auto m = tech.macros.find(c.macro.str());
      if (m != tech.macros.end() && (m->second.height * fp.dbu > row_h + 1 || m->second.klass.starts_with("BLOCK"))) {
        // every row it covers, its own included: the macro is then no cell of any row, only closed stretches
        over_rows(footprint(m->second, c.place, fp.dbu), INT32_MIN, "macros");
      }
    }
    if (opt.macro_halo_x > 0 || opt.macro_halo_y > 0) {
      // The placer's halo around a macro (check_legality): no row cell within it. A fixed cell already there (a tap or
      // an endcap at a row split, which the placer allows in a halo) keeps its stretch.
      std::map<int, std::vector<std::pair<int, int>>> fixed_at;  // row y -> fixed row-cell spans
      for (size_t i = 0; i < real; ++i) {
        const auto& c = fp.components[i];
        const auto m = tech.macros.find(c.macro.str());
        if (m == tech.macros.end() || !m->second.klass.starts_with("CORE") || (c.place.status != ph::Status::FIXED && c.place.status != ph::Status::LOCKED)) {
          continue;
        }
        const auto r = footprint(m->second, c.place, fp.dbu);
        for (const auto& [y, parts] : row_parts) {
          if (y < r.yh && y + row_h > r.yl) {
            fixed_at[y].emplace_back(int(r.xl), int(r.xh));
          }
        }
      }
      for (auto& [y, v] : fixed_at) {
        std::sort(v.begin(), v.end());
      }
      for (size_t i = 0; i < real; ++i) {
        const auto& c = fp.components[i];
        const auto m = tech.macros.find(c.macro.str());
        if (m == tech.macros.end() || m->second.klass.starts_with("CORE") || c.name.starts_with("__lhd_frame_mask_")) {
          continue;
        }
        const auto margin = livehd::gcell::margin_for(opt.macro_halos, c.name.view(), opt.macro_halo_x, opt.macro_halo_y);
        halo_rects.push_back(margin.expand(footprint(m->second, c.place, fp.dbu)));
        // Repeaters may stand in a margin. seat_all leaves them there, and keeps the others out.
        const auto r = (opt.legalize_only ? livehd::gcell::Macro_halo{} : margin).expand(footprint(m->second, c.place, fp.dbu));
        for (const auto& [y, parts] : row_parts) {
          if (y >= r.yh || y + row_h <= r.yl) {
            continue;
          }
          int at = int(r.xl);
          if (const auto f = fixed_at.find(y); f != fixed_at.end()) {
            for (const auto& [lo, hi] : f->second) {
              if (hi <= at || lo >= int(r.xh)) {
                continue;
              }
              if (lo > at) {
                close(y, at, lo, "halos");
              }
              at = std::max(at, hi);
            }
          }
          if (at < int(r.xh)) {
            close(y, at, int(r.xh), "halos");
          }
        }
      }
    }
  }

  double local_wire_ff = 0;  // of a micron of wire on the lowest signal layer of each direction, the mean
  void setup_trunk_costs() {
    std::array<std::optional<double>, 2> local_cost{};
    bool can_discount = false;
    for (int l = first_signal; l < std::min(int(L.size()), signal_end); ++l) {
      auto& layer = L[l];
      auto& local = local_cost[layer.horiz];
      layer.upper = local.has_value();
      if (!local) {
        local = layer.cost;
        continue;
      }
      // A shorter or electrically worse branch still has a legal detour, at
      // least as expensive per unit length as its local same-direction wire.
      layer.cost = std::max({*local, 1., opt.hi_cost});
      can_discount |= layer.cost > opt.hi_cost * (1. - opt.clock_trunk_discount);
    }
    if (can_discount && !opt.legalize_only) {
      const auto rc = livehd::placement::technology_route_rc(tech, opt.rc_liberty, opt.wire_rc_file);
      for (auto& layer : L) {
        if (auto it = rc.layers.find(layer.name); it != rc.layers.end()) {
          layer.wire_rc = it->second;
        }
      }
      for (auto& cut : CL) {
        cut.resistance = rc.via_resistance(tech, cut.name, cut.via).value_or(-1.);
      }
    }
    double ff = 0;
    int known = 0;
    for (int l = first_signal; l < std::min(int(L.size()), signal_end); ++l) {
      if (!L[l].upper && L[l].wire_rc.c > 0) {
        ff += L[l].wire_rc.c;
        ++known;
      }
    }
    local_wire_ff = known ? ff / known : 0;
    // Without the layer's RC no delay can show an upper layer to be slower than the lower one of its direction: it costs
    // the plain upper-layer price (hi_cost), not the premium that keeps short wires off the pin-escape layers.
    for (int l = first_signal; l < std::min(int(L.size()), signal_end); ++l) {
      if (L[l].upper && (L[l].wire_rc.r < 0 || L[l].wire_rc.c < 0)) {
        L[l].cost = opt.hi_cost;
      }
    }
  }

  // ---------- setup ----------
  // `input`: without a frame, the parse of `def` is also handed back, for a check of the same text that follows.
  void setup(const std::vector<std::string>& lefs, const std::string& def, const ph::Floorplan* frame = nullptr,
             std::shared_ptr<ph::Floorplan>* input = nullptr, const Router* previous = nullptr) {
    tech = ph::read_lef(lefs);
    if (opt.pin_guard_span_tracks > 0) {
      signal_pitch_um = ph::signal_track_pitch(tech);
      if (signal_pitch_um <= 0) {
        throw std::invalid_argument("pin guard span requires a signal layer with positive pitch");
      }
    }
    if (input && !frame) {
      *input = std::make_shared<ph::Floorplan>(ph::read_def_snapshot(def, &tech));
      fp = **input;
    } else if (!frame && opt.adopt) {
      // Adopted routes are re-emitted from the parsed floorplan. Keep
      // placement exclusions writable, just as for in-memory recovery.
      fp = ph::read_def(def);
    } else {
      fp = frame ? *frame : ph::read_def_snapshot(def, &tech);
    }
    for (const auto& b : fp.snapshot_blockages) {
      if (!b.polygons.empty() || b.spacing >= 0 || b.design_rule_width >= 0 || b.partial_density >= 0 || b.mask != 0) {
        throw std::runtime_error("rf_route models rectangular DEF BLOCKAGES without spacing, width, density or mask only");
      }
    }
    row_pin_rules.reset();
    landing_answers.clear();
    pin_places.clear();
    site_obstacles();
    // The stack and its limits come from the technology LEF (route_tech.hpp); the tracks from the frame.
    auto stack = livehd::routing::derive_tech_stack(
        tech, fp.dbu,
        [&](const std::string& layer, bool horizontal) {
          return std::any_of(fp.tracks.begin(), fp.tracks.end(), [&](const auto& t) { return t.supported() && t.layer == layer && t.axis == (horizontal ? "Y" : "X"); });
        },
        opt.upper_wide_pads, opt.layers, fp.tracks);
    first_signal = stack.first_signal;
    signal_end = stack.signal_end;
    pin_layer = stack.pin_layer;
    grid = stack.grid;
    stat["layers_unused_for_via_pads"] = int64_t(stack.unused.size());
    // WARNING: a non-zero count means the routed layout can violate the technology LEF. Each note is a cut rule the router
    // knows about and does not enforce: the side overhang of an EOL enclosure that a default via cannot meet on a default
    // wire, or LEF58_MAXSPACING on the only via of a layer (lonely vias are counted in vias_alone_<layer>, not repaired). The
    // vias stay in use because dropping them would end the stack below that layer. Sign-off DRC has to cover these; see
    // apply_cut_rules in route_tech.cpp.
    stat["cut_rules_not_enforced"] = int64_t(stack.notes.size());
    // The same for the rules of the routed metals: what no choice of line ends on the tracks can keep.
    stat["metal_rules_not_enforced"] = int64_t(stack.metal_notes.size());
    for (size_t i = 0; opt.verbose && i < stack.metal_notes.size(); ++i) {
      std::cerr << "not enforced: " << stack.metal_notes[i] << '\n';
    }
    for (auto& sp : stack.layers) {
      Layer ly;
      ly.name = sp.name;
      ly.horiz = sp.horiz;
      ly.w = sp.w;
      ly.spacing = sp.spacing;
      ly.e2e = sp.e2e;
      ly.cs = sp.cs;
      ly.overlap = sp.overlap;
      ly.step = sp.step;
      ly.level = sp.level;
      ly.minlen = sp.minlen;
      ly.whole_minlen = sp.whole_minlen;
      ly.jut = sp.jut;
      ly.polygon_area = sp.polygon_area;
      ly.min_area = sp.min_area;
      ly.end_bands = sp.end_bands;
      ly.ext = sp.ext;
      ly.wide_clear = sp.wide;
      ly.bump = sp.bump;
      ly.pad_end = sp.pad_end;
      ly.pad_pad = sp.pad_pad;
      ly.legal = sp.legal;
      ly.width_spacing = sp.width_spacing;
      ly.prl_len = sp.prl_len;
      ly.prl_rows = sp.prl_rows;
      ly.rect_only = sp.rect_only;
      if (sp.tracks.empty()) {
        throw std::runtime_error("missing preferred-direction tracks for " + ly.name);
      }
      ly.tc = std::move(sp.tracks);
      if (sp.boundary > 0) {
        // A wire along the die edge keeps out of the strip there. A track that carries a port stays: the port is on it already.
        std::set<int> ports;
        for (const auto& terminal : fp.terminals) {
          for (const auto& shape : terminal.shapes) {
            if (shape.layer == ly.name) {
              const auto r = ph::orient_rect(shape.rect, 0, 0, terminal.orientation).translated(terminal.x, terminal.y);
              ports.insert(int(std::lround(ly.horiz ? r.yl + r.yh : r.xl + r.xh)) / 2);
            }
          }
        }
        const double low = ly.horiz ? fp.die.yl : fp.die.xl, high = ly.horiz ? fp.die.yh : fp.die.xh;
        stat["boundary_tracks_" + ly.name] = int64_t(
            std::erase_if(ly.tc, [&](int c) { return (c - ly.w / 2 - low < sp.boundary || high - (c + ly.w / 2) < sp.boundary) && !ports.contains(c); }));
        if (ly.tc.empty()) {
          throw std::runtime_error("LEF58_BOUNDARYBLOCKAGE leaves no track of " + ly.name);
        }
      }
      ly.pitch = sp.pitch;
      ly.tr.resize(ly.tc.size());
      L.push_back(std::move(ly));
    }
    if (L.size() < 2) {
      throw std::runtime_error("the router needs two routed layers above the pin layer");
    }
    if (L.size() > max_routed_layers) {
      throw std::runtime_error("too many routing layers for the search layer mask");
    }
    // Pin access follows the direction of the first routed layer.
    if (!L[0].horiz) {
      stat["first_layer_across_rows"] = 1;
    }
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      if (l > 0 && ly.horiz == L[l - 1].horiz) {
        throw std::runtime_error("neighbouring routed layers must cross: " + L[l - 1].name + " and " + ly.name);
      }
      // A via pad may be wider than its wire. Beside it, a wire of the next track must still keep the spacing, unless
      // the pad is allowed to claim that track (wide_pad).
      if (ly.tc.size() > 1 && ly.pitch - ly.w - ly.bump < ly.spacing && opt.upper_wide_pads) {
        L[l].wide_pad = true;
        ++stat["wide_pad_layers"];
      } else if (ly.tc.size() > 1 && ly.pitch - ly.w - ly.bump < ly.spacing) {
        throw std::runtime_error("the tracks of " + ly.name + " are " + std::to_string(ly.pitch) + " database units apart: a " + std::to_string(ly.w)
                                 + " wide wire, " + std::to_string(ly.bump) + " of via pad beside it and the spacing of " + std::to_string(ly.spacing)
                                 + " do not fit (do the DEF tracks and units match the technology LEF?)");
      }
    }
    unit = L[0].pitch / 36.0;
    bucket = std::max(grid, u(256));
    if (!tunings_scaled) {  // lengths given as options are in the units of a 36-unit track pitch
      tunings_scaled = true;
      opt.via_cost *= unit;
      opt.margin = u(opt.margin);
      opt.space_min_len = u(opt.space_min_len);
    }
    // Count layers available for short wires without wide-pad reservations.
    size_t narrow_layers = 0;
    for (const auto& ly : L) {
      narrow_layers += ly.wide_pad ? 0 : 1;
    }
    if (!opt.layer_costs_given && narrow_layers <= 4) {
      // With few local layers, a smaller escape-layer premium leaves more tracks for long wires.
      opt.m2_cost = 1.2;
      opt.m3_cost = 1.0;
      stat["layer_costs_by_stack"] = 1;
    }
    L[0].cost = opt.m2_cost;  // the two layers pins escape through carry their own costs
    if (L.size() > 1) {
      L[1].cost = opt.m3_cost;
    }
    for (const auto& c : stack.cuts) {
      Cut_layer cl{c};
      if (!cl.below.empty()) {
        cl.cross_reach = int(std::min<int64_t>(cl.below.reach(), 1 << 24));
        cross_cuts = true;
        stat["cut_layer_spacing_rules"] += 1;
      }
      // The search looks this far back along a path for the path's own cuts.
      far_run = std::max(far_run, std::max(cl.space, cl.cross_reach) + 2 * std::max(cl.hx, cl.hy));
      if (far_run > 4095) {
        throw std::runtime_error("cut spacing too wide for the search key");
      }
      // A via that needs the tracks beside its cut empty (LEF58_ENCLOSURE PARALLEL): the wires of that layer are
      // checked against it. Not when the next track is already outside the window: nothing can come that near.
      const size_t k = CL.size();
      const auto watch = [&](int& across, int& along, size_t l) {
        if (across <= 0 || l >= L.size()) {
          across = along = 0;
          return;
        }
        int gap = INT32_MAX;
        for (size_t t = 1; t < L[l].tc.size(); ++t) {
          gap = std::min(gap, L[l].tc[t] - L[l].tc[t - 1]);
        }
        if (gap - L[l].w / 2 - L[l].bump >= across) {
          across = along = 0;
          ++stat["via_keep_never_binds_" + cl.name];
        } else {
          L[l].via_keep = true;
        }
      };
      watch(cl.upper_keep_across, cl.upper_keep_along, k);
      watch(cl.lower_keep_across, cl.lower_keep_along, k - 1);  // k 0: the pin layer, which has no such condition
      CL.push_back(std::move(cl));
    }
    setup_trunk_costs();
    // The pads of two vias on one run can leave a notch between them (pads_notch): that reaches past the cut spacing.
    for (size_t l = 0; l < L.size(); ++l) {
      const auto half = [&](const ph::Rect& pad) { return int(L[l].horiz ? std::max(pad.xh, -pad.xl) : std::max(pad.yh, -pad.yl)); };
      if (L[l].bump > 0) {
        const int pad = std::max(half(CL[l].upper_pad), l + 1 < CL.size() ? half(CL[l + 1].lower_pad) : 0);
        far_run = std::max(far_run, std::min(4095, 2 * pad + L[l].spacing));  // 4095: what the search key holds
      }
    }
    clash_reach = std::max(u(160), 2 * far_run);
    for (size_t l = 0; l < L.size(); ++l) {
      auto& ly = L[l];
      const auto eff = [&](const ph::Rect& pad) {
        const int64_t across = int64_t(ly.horiz ? pad.yh - pad.yl : pad.xh - pad.xl);
        const int64_t along = int64_t(ly.horiz ? pad.xh - pad.xl : pad.yh - pad.yl);
        const int64_t beside = std::max<int64_t>(0, across - ly.w) * along;  // pad area outside the wire strip
        if (ly.min_area <= 0 || beside <= 0 || ly.whole_minlen) {
          return ly.minlen;
        }
        const int need = on_grid(int((std::max<int64_t>(0, ly.min_area - beside) + ly.w - 1) / ly.w));
        return std::clamp(need, std::min(ly.minlen, 2 * ly.ext), ly.minlen);
      };
      ly.minlen_dn = eff(CL[l].upper_pad);
      ly.minlen_up = l + 1 < L.size() ? eff(CL[l + 1].lower_pad) : ly.minlen;
    }
    // How far along the first layer a pin's way up may be from the pin. Where a via pad is as wide as its wire the pins
    // share tracks and a jog to a free column three tracks away is normal. Where pads are wider, a jog holds
    // the one track the neighbouring pins can land on, so the way up is at the pin or half a pitch from it.
    esc_win = L[0].bump > 0 ? L[1].pitch / 2 : 3 * L[1].pitch;
    for (auto& ly : L) {
      any_bump = any_bump || ly.bump > 0;
      ly.die_lo = int(std::lround(ly.horiz ? fp.die.xl : fp.die.yl));
      ly.die_hi = int(std::lround(ly.horiz ? fp.die.xh : fp.die.yh));
    }
    esc_min0 = std::min(L[0].minlen_dn, L[0].minlen_up);
    // Where via pads are wider than the wire, pins of one cell sit a pad and a spacing apart on one track: what a
    // pin has to hold there is its landing pad alone. It leaves by that track or by a jog to the next one.
    esc_pad_only = L[0].bump > 0;
    if (esc_pad_only && !opt.access_patterns) {
      // Reserve landings before routing when wide via pads leave a pin only one track.
      opt.access_patterns = true;
      ++stat["access_patterns_by_technology"];
    }
    // Pin shapes parallel to the first layer's tracks each have one landing track. Reserve their landings before routing.
    pin_one_track = stack.pin_horiz == L[0].horiz;
    if (pin_one_track && !opt.access_patterns) {
      opt.access_patterns = true;
      ++stat["access_patterns_by_technology"];
    }
    if (esc_pad_only) {
      esc_min0 = std::min(esc_min0, 2 * jog_pad_half());
    }
    esc_min1 = L.size() > 1 ? L[1].minlen_dn : 0;
    pads.assign(L.size(), {});
    own_margin = u(240);
    for (const auto& ly : L) {
      own_margin = std::max(own_margin, ly.wide_clear + ly.bump + ly.w + ly.cs + ly.e2e);
    }
    cbin_w = 4 * site;
    cbin_h = row_h;
    if (opt.verbose) {
      std::cerr << "technology: pins on " << pin_layer << ", site " << site << " by " << row_h << ", grid " << grid << '\n';
      for (size_t l = 0; l < L.size(); ++l) {
        const auto& ly = L[l];
        std::cerr << "  " << ly.name << (ly.horiz ? " H" : " V") << " w " << ly.w << " pitch " << ly.pitch << " e2e " << ly.e2e << " cs " << ly.cs << " minlen "
                  << ly.minlen << " ext " << ly.ext << " wide " << ly.wide_clear << " bump " << ly.bump << "; " << CL[l].via << " cut " << 2 * CL[l].hx << 'x'
                  << 2 * CL[l].hy << " space " << CL[l].space << '\n';
      }
    }
    // stops
    for (size_t l = 0; l < L.size(); ++l) {
      std::set<int> st;
      if (l == 0) {  // where a via may land on a pin: the tracks of the layer above and the positions half way
        const auto& above = L[1].tc;
        const int half = std::max(grid, L[1].pitch / 2 / grid * grid);
        pin_step = half;
        for (int x = above.front() - half; x <= above.back() + half; x += half) {
          st.insert(x);
        }
      } else {
        st.insert(L[l - 1].tc.begin(), L[l - 1].tc.end());
      }
      if (l + 1 < L.size()) {
        st.insert(L[l + 1].tc.begin(), L[l + 1].tc.end());
      }
      // The partial workers and the final pin-access repair must see the
      // same terminal landings, including on a DEF without global hints.
      if (opt.gcell_repair || !opt.only.empty() || opt.reserve) {
        // A boundary pin can overlap its layer's track beyond the last crossing track.
        // Add a place to stop a wire inside that pin. Vias still require a real crossing below.
        const auto& layer = L[l];
        for (const auto& port : fp.terminals) {
          if (port.use == "POWER" || port.use == "GROUND") {
            continue;
          }
          for (const auto& shape : port.shapes) {
            if (shape.layer != layer.name) {
              continue;
            }
            const auto rect = ph::orient_rect(shape.rect, 0, 0, port.orientation).translated(port.x, port.y);
            const int lo = layer.horiz ? rect.xl : rect.yl, hi = layer.horiz ? rect.xh : rect.yh;
            const int64_t landing = terminal_stop(lo, hi, layer.w, grid);
            if (landing > hi) {
              continue;
            }
            const int inset = landing >= int64_t(lo) + layer.w / 2 && landing <= int64_t(hi) - layer.w / 2 ? layer.w / 2 : 0;
            auto stop = st.lower_bound(lo + inset);
            if (stop != st.end() && *stop <= hi - inset) {
              continue;
            }
            const int across = layer.horiz ? rect.yl : rect.xl, end = layer.horiz ? rect.yh : rect.xh;
            const auto track = std::lower_bound(layer.tc.begin(), layer.tc.end(), int64_t(across) + layer.w / 2);
            if (track == layer.tc.end() || *track > int64_t(end) - layer.w / 2) {
              continue;
            }
            st.insert(stop, int(landing));
            ++stat["terminal_stops_added"];
          }
        }
      }
      L[l].stops.assign(st.begin(), st.end());
    }
    for (size_t l = 0; l < L.size(); ++l) {
      auto& ly = L[l];
      ly.stop_up.assign(ly.stops.size(), -1);
      ly.stop_dn.assign(ly.stops.size(), -1);
      for (size_t s = 0; s < ly.stops.size(); ++s) {
        if (l + 1 < L.size()) {
          ly.stop_up[s] = find(L[l + 1].tc, ly.stops[s]);
        }
        if (l > 0) {
          ly.stop_dn[s] = find(L[l - 1].tc, ly.stops[s]);
        }
      }
      ly.tk_up.assign(ly.tc.size(), -1);
      ly.tk_dn.assign(ly.tc.size(), -1);
      for (size_t t = 0; t < ly.tc.size(); ++t) {
        if (l + 1 < L.size()) {
          ly.tk_up[t] = find(L[l + 1].stops, ly.tc[t]);
        }
        if (l > 0) {
          ly.tk_dn[t] = find(L[l - 1].stops, ly.tc[t]);
        }
      }
      ly.base = nstates;
      nstates += int64_t(ly.tc.size()) * int64_t(ly.stops.size());
    }

    std::set<std::string_view> used_masters;
    for (const auto& cell : fp.components) {
      const auto& name = cell.macro.str();
      if (!used_masters.insert(name).second) {
        continue;
      }
      const auto& macro = tech.macros.at(name);
      if (!macro.klass.starts_with("CORE")) {
        continue;
      }
      for (const auto& [pn, pin] : macro.pins) {
        if (supply_pin(pin)) {
          continue;
        }
        for (const auto& sh : pin.shapes) {
          if (auto layer = std::ranges::find(L, sh.layer, &Layer::name); layer != L.end()) {
            layer->row_pins = true;
          }
        }
      }
    }
    // obstacles: power grid, routed nets, cell obstructions and foreign-layer pins
    if (opt.exclusions_block_routing) {
      reserve_worker_edges();
    }
    for (const auto& n : fp.special_nets) {
      ph::visit_route_geometry(tech, fp, n, [&](const ph::Shape& s) { obstacle(s.layer, s.rect, frame_wire); }, true);
    }
    for (const auto& b : fp.snapshot_blockages) {
      if (!b.placement) {
        for (const auto& r : b.rectangles) {
          obstacle(b.layer, r, -1);
          ++stat["routing_blockage_rects"];
        }
      }
    }
    std::unordered_map<std::string, int> comp_index;
    for (size_t i = 0; i < fp.components.size(); ++i) {
      const auto& master = fp.components[i].macro.str();
      if (!tech.macros.at(master).has_size) {
        throw std::runtime_error("placed LEF macro has no SIZE: " + master);
      }
      comp_index.emplace(fp.components[i].name.str(), int(i));
    }
    // A nondefault rule is served when it keeps the default widths and asks for a spacing that one empty neighbour
    // track gives: such a net keeps the tracks beside its wires empty where they still are. Others are refused.
    std::set<std::string> spaced_rules;
    for (const auto& [net_name, rule] : fp.snapshot_ndr.net_rules) {
      if (spaced_rules.contains(rule)) {
        continue;
      }
      if (fp.snapshot_ndr.library_rules.contains(rule)) {
        const auto& ndr = tech.nondefault_rules.at(rule);
        const bool special_width = std::ranges::any_of(ndr.layers, [](const auto& item) { return item.second.wire_extension || item.second.diagonal_width; });
        if (special_width || !ndr.use_vias.empty() || !ndr.vias.empty() || !ndr.use_via_rules.empty() || !ndr.min_cuts.empty() || !ndr.same_net.empty()) {
          throw std::runtime_error("rf_route cannot honor LEF nondefault via, extension or same-net constraints: " + rule);
        }
      }
      const auto widths = fp.nondefault_rules.find(rule);
      const auto spacing = fp.snapshot_ndr.spacing.find(rule);
      bool ok = widths != fp.nondefault_rules.end() && (spacing == fp.snapshot_ndr.spacing.end() || !spacing->second.hard);
      for (const auto& ly : L) {
        if (!ok) {
          break;
        }
        const auto w = widths->second.find(ly.name);
        ok = w == widths->second.end() || w->second == ly.w;
        if (ok && spacing != fp.snapshot_ndr.spacing.end()) {
          const auto s = spacing->second.layers.find(ly.name);
          ok = s == spacing->second.layers.end() || s->second <= 2 * ly.pitch - ly.w;
        }
      }
      if (!ok) {
        throw std::runtime_error("rf_route serves nondefault rules of default width and at most double spacing only: " + rule);
      }
      spaced_rules.insert(rule);
    }
    const ph::Route_components route_cells(fp);
    // Input DEF wires stay fixed. Keep our own clocks as routed nets so the
    // recovered net list and pin reservations still account for them. The
    // clock flag excludes them from rip-up and their original paths survive.
    const auto adopt = [&](size_t i) {
      if (previous) {
        if (i >= previous->nets.size()) {
          return false;
        }
        const auto& old = previous->nets[i];
        if (!old.routed || old.skip || old.held || old.clock != nets[i].clock || old.name != fp.nets[i].name.view()) {
          return false;
        }
      }
      return adopt_this(fp.nets[i], route_cells);
    };
    std::set<std::string> only;  // a partial run routes the listed nets alone
    if (!opt.only.empty()) {
      std::ifstream f(opt.only);
      if (!f) {
        throw std::runtime_error("cannot open net list: " + opt.only);
      }
      std::string name;
      while (f >> name) {
        only.insert(name);
      }
    }
    const auto named_clocks = livehd::routing::resolve_clock_list(fp, opt.clock_nets);
    cinfo.resize(fp.components.size());
    for (size_t i = 0; i < fp.components.size(); ++i) {
      cinfo[i].movable = fp.components[i].place.status == ph::Status::PLACED && !off_rows(int(i));
      cinfo[i].settled = !opt.prelegal || !cinfo[i].movable;
    }
    for (size_t ni = 0; ni < fp.nets.size(); ++ni) {
      const auto& n = fp.nets[ni];
      const bool clock = n.use == "CLOCK" || named_clocks.contains(n.name.str());
      const bool in_cohort = opt.only.empty() || only.contains(n.name.str());
      nets.emplace_back().clock = clock;
      nets.back().spaced = fp.snapshot_ndr.net_rules.contains(n.name.str());
      stat["ndr_spaced_nets"] += nets.back().spaced;
      for (const auto& c : n.connections) {
        if (c.instance.str() == "PIN") {
          continue;
        }
        const int ci = comp_index.at(c.instance.str());
        // Even a removable wire starts at the input pose. Only a repair that
        // rips its incident wires may move this cell after adoption.
        if (!n.wires.empty()) {
          cinfo[ci].settled = true;
        }
        if (!n.wires.empty() && !adopt(ni)) {
          cinfo[ci].fixed_wire = true;
          cinfo[ci].movable = false;  // its existing conductor stays at this pin
        } else if (route_cells.needs_route(tech, n)) {
          // Only pins that the route pass will install may bypass comp_obstacles.
          // A worker still has to avoid the metal of other homes and crossing nets.
          if (in_cohort || !n.wires.empty()) {
            pin_net.emplace(c.instance.str() + "/" + c.pin.str(), int(ni));
          }
          if (clock) {
            const auto& m = tech.macros.at(fp.components[ci].macro.str());
            if (m.pins.at(c.pin.str()).direction == "OUTPUT") {
              cinfo[ci].movable = false;
            } else {
              cinfo[ci].clock_sink = true;
            }
          }
        }
      }
    }

    def_place.resize(fp.components.size());
    for (const auto& [y, parts] : row_parts) {
      row_span[y] = {parts.front().first, parts.back().second};
      row_cells[y];
    }
    for (const auto& r : fp.rows) {
      row_orient[int(r.y)] = r.orientation;
    }
    for (const auto& [y, sp] : row_span) {
      row_ys.push_back(y);
    }
    find_foreign_rows();
    tiles_init(used_masters);
    for (size_t i = 0; i < fp.components.size(); ++i) {
      const auto& c = fp.components[i];
      const auto& m = tech.macros.at(c.macro.str());
      cinfo[i].x0 = cinfo[i].gx = int(c.place.x);
      cinfo[i].y0 = cinfo[i].gy = int(c.place.y);
      cinfo[i].w = cinfo[i].macro_w = int(std::llround(m.width * fp.dbu));
      if (const auto gap = gap_width.find(int(i)); gap != gap_width.end()) {
        cinfo[i].w = gap->second;  // a stretch of a row no cell may use
      }
      def_place[i] = c.place;
      if (const auto row = row_orient.find(int(c.place.y)); row != row_orient.end()) {
        cinfo[i].flipped
            = c.place.orientation == mirrored(row->second) && ph::orientation_allowed(m, c.place.orientation);  // the input may hold mirrored cells already
      }
    }
    // A cell wished inside a macro halo aims at the nearest place just outside it. The row plan would otherwise keep
    // it in its row and slide it past the closed stretch. seat_all knows the margins itself.
    for (size_t i = 0; i < cinfo.size() && !halo_rects.empty() && !opt.legalize_only; ++i) {
      if (gap_width.contains(int(i)) || fp.components[i].place.status != ph::Status::PLACED || off_rows(int(i))) {
        continue;
      }
      auto& ci = cinfo[i];
      const auto inside = [&](int x, int y) -> const ph::Rect* {
        for (const auto& r : halo_rects) {
          if (x < r.xh && x + ci.w > r.xl && y < r.yh && y + row_h > r.yl) {
            return &r;
          }
        }
        return nullptr;
      };
      for (int step = 0; step < 4; ++step) {
        const auto* r = inside(ci.gx, ci.gy);
        if (!r) {
          break;
        }
        const std::array<std::pair<int, int>, 4> outs{
            {{int(r->xl) - ci.w, ci.gy}, {int(std::ceil(r->xh)), ci.gy}, {ci.gx, int(r->yl) - row_h}, {ci.gx, int(std::ceil(r->yh))}}
        };
        auto best = outs[0];
        for (const auto& o : outs) {
          if (std::abs(o.first - ci.gx) + std::abs(o.second - ci.gy) < std::abs(best.first - ci.gx) + std::abs(best.second - ci.gy)) {
            best = o;
          }
        }
        ci.gx = best.first;
        ci.gy = best.second;
        ++stat["halo_wishes_moved"];
      }
    }
    if (opt.prelegal) {
      // A grid-aligned clock cell can still overlap a tap or another anchor in global
      // placement. Reserve immutable cells first, then legal drivers, then legal sinks.
      std::map<int, std::map<int, int>> occupied;
      const auto reserve_site = [&](const Comp_info& cell) {
        auto& sites = occupied[cell.gy];
        const int end = cell.gx + cell.w;
        const auto next = sites.lower_bound(cell.gx);
        if ((next != sites.end() && end > next->first) || (next != sites.begin() && std::prev(next)->second > cell.gx)) {
          return false;
        }
        sites.emplace_hint(next, cell.gx, end);
        return true;
      };
      for (size_t i = 0; i < cinfo.size(); ++i) {
        if (cinfo[i].settled && !off_rows(int(i)) && !reserve_site(cinfo[i])) {
          // A row split around a macro closes a stretch that holds the macro: the stretch takes what is still free
          // of it, and a macro under a closed stretch has nothing left to take.
          const auto m = tech.macros.find(fp.components[i].macro.str());
          if (gap_width.contains(int(i)) || (m != tech.macros.end() && m->second.height * fp.dbu > row_h + 1)) {
            auto& sites = occupied[cinfo[i].gy];
            int at = cinfo[i].gx;
            const int end = cinfo[i].gx + cinfo[i].w;
            auto it = sites.upper_bound(at);
            if (it != sites.begin() && std::prev(it)->second > at) {
              at = std::prev(it)->second;
            }
            while (at < end) {
              const int stop = it == sites.end() ? end : std::min(end, it->first);
              if (stop > at) {
                sites.emplace(at, stop);
              }
              if (it == sites.end()) {
                break;
              }
              at = std::max(at, it->second);
              ++it;
            }
            continue;
          }
          throw std::runtime_error("overlapping immutable components near " + fp.components[i].name.str());
        }
      }
      for (bool drivers : {true, false}) {
        for (size_t i = 0; i < cinfo.size(); ++i) {
          const auto& ci = cinfo[i];
          if (ci.settled || (drivers ? ci.movable : !ci.clock_sink)) {
            continue;
          }
          const int x = ci.gx, y = ci.gy, end = x + ci.w;
          const auto row = row_span.find(y);
          if (row == row_span.end() || x < row->second.first || end > row->second.second || (x - row->second.first) % site) {
            continue;
          }
          if (x != int(fp.components[i].place.x) || y != int(fp.components[i].place.y)) {
            continue;  // its wish was moved out of a macro halo: it takes a site through the row plan
          }
          const auto& c = fp.components[i];
          if (c.place.orientation == site_orientation(int(i), y) && row_takes(int(i), y)) {
            cinfo[i].settled = reserve_site(ci);
          }
        }
      }
    }
    insert_row_rails(used_masters);
    for (size_t i = 0; i < cinfo.size(); ++i) {
      if (cinfo[i].settled) {
        comp_obstacles(int(i), true);
        if (!off_rows(int(i))) {
          row_cells[cinfo[i].gy].push_back(int(i));
        }
      }
    }
    for (auto& [y, v] : row_cells) {
      std::sort(v.begin(), v.end(), [&](int a, int b) { return fp.components[a].place.x < fp.components[b].place.x; });
    }
    std::unordered_map<std::string, const ph::Terminal*> terms;
    for (const auto& t : fp.terminals) {
      terms.emplace(t.name, &t);
    }
    // nets
    for (size_t ni = 0; ni < fp.nets.size(); ++ni) {
      const auto& n = fp.nets[ni];
      auto& net = nets[ni];
      net.name = n.name.str();
      const bool requested = only.erase(net.name) != 0;
      if (opt.repair_access && requested) {
        continue;  // Include previously routed nets named by a protected failure report.
      }
      if (adopt(ni)) {
        adopted.push_back(int(ni));  // its wires become its route once its pins are known (adopt_wires)
      } else if (!n.wires.empty()) {
        ph::visit_route_geometry(tech, fp, n, [&](const ph::Shape& s) { obstacle(s.layer, s.rect, frame_wire, INT32_MAX, net.clock ? int(ni) : -1); });
        net.skip = true;
        ++stat["fixed_nets"];
      } else if (!route_cells.needs_route(tech, n) || (!opt.only.empty() && !requested)) {
        net.skip = true;
      }
      // The clock stage routes the clock nets alone. The other nets are held, not skipped: they stay out of the route
      // order but keep their pins, so pin reservations and the pin guard keep the clock wires off the landings of the
      // flops' data pins, as in a full route.
      net.held = opt.clock_stage && !net.skip && !net.clock;
    }
    if (!only.empty()) {
      throw std::runtime_error("net list names a net absent from the DEF: " + *only.begin());
    }
    {  // ports of nets this run does not route still own their metal
      std::unordered_map<std::string, int> by_name;
      for (size_t ni = 0; ni < nets.size(); ++ni) {
        by_name.emplace(nets[ni].name, int(ni));
      }
      for (const auto& t : fp.terminals) {
        const auto it = by_name.find(t.net);
        if (it != by_name.end() && !nets[it->second].skip) {
          continue;
        }
        for (const auto& sh : t.shapes) {
          obstacle(sh.layer, ph::orient_rect(sh.rect, 0, 0, t.orientation).translated(t.x, t.y), frame_wire);
        }
      }
    }
    own.resize(nets.size());
    pin_keeps.resize(nets.size());
    resv.resize(nets.size());
    esc_keeps.resize(nets.size());
    esc_saved.resize(nets.size());
    for (size_t ni = 0; ni < fp.nets.size(); ++ni) {
      auto& net = nets[ni];
      if (net.skip) {
        continue;
      }
      int xl = INT32_MAX, yl = INT32_MAX, xh = INT32_MIN, yh = INT32_MIN;
      std::vector<Own> own_tmp;
      std::vector<std::string> pin_names_tmp;
      const auto add_pin = [&](Pin p) {
        xl = std::min(xl, p.cx);
        xh = std::max(xh, p.cx);
        yl = std::min(yl, p.cy);
        yh = std::max(yh, p.cy);
        pin_names_tmp.push_back(p.name);
        net.pins.push_back(std::move(p));
        ++stat["pins"];
      };
      for (const auto& c : fp.nets[ni].connections) {
        Pin p;
        if (c.instance.str() == "PIN") {
          const auto& t = *terms.at(c.pin.str());
          p.name = c.pin.str();
          for (const auto& s : t.shapes) {
            const auto r = ph::orient_rect(s.rect, 0, 0, t.orientation).translated(t.x, t.y);
            p.cx = int((r.xl + r.xh) / 2);
            p.cy = int((r.yl + r.yh) / 2);
            for (size_t l = 0; l < L.size(); ++l) {
              auto& ly = L[l];
              if (ly.name != s.layer) {
                continue;
              }
              const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
              const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
              // The segments below stand for the track bands inside the bar, and a bar seldom ends on a band. Where a
              // via pad is wider than the wire the bar itself stays with the pads, as an off-track cell pin does: a
              // via of another net on the next track keeps its distance to the real edge (a pad ended 125 nm under a
              // port bar whose last band started 15 nm inside it).
              if ((ly.bump > 0 || ly.row_pins) && !(phi - plo == ly.w && find(ly.tc, (plo + phi) / 2) >= 0)) {
                pad_metal(int(l), {int(r.xl), int(r.yl), int(r.xh), int(r.yh), int(ni)}, true);
              }
              const auto first_track = std::lower_bound(ly.tc.begin(), ly.tc.end(), int64_t(plo) + ly.w / 2);
              const auto first_stop = std::lower_bound(ly.stops.begin(), ly.stops.end(), alo);
              for (auto track = first_track; track != ly.tc.end() && *track <= int64_t(phi) - ly.w / 2; ++track) {
                const int ti = int(track - ly.tc.begin());
                block(int(l), ti, alo, ahi, int(ni));
                own_tmp.push_back({int(ni), int(l), ti, alo, ahi, int(net.pins.size())});
                for (auto stop = first_stop; stop != ly.stops.end() && *stop <= ahi; ++stop) {
                  Cand cd;
                  cd.L = int(l);
                  cd.t = ti;
                  cd.s = int(stop - ly.stops.begin());
                  xy(cd.L, cd.t, cd.s, cd.x, cd.y);
                  p.cands.push_back(cd);
                }
              }
            }
          }
        } else {
          p.comp = comp_index.at(c.instance.str());
          p.name = c.instance.str() + "/" + c.pin.str();
          p.lef = c.pin.str();
          const auto& pin = tech.macros.at(fp.components[p.comp].macro.str()).pins.at(p.lef);
          for (size_t port = 0; port < pin.access_count(); ++port) {
            Pin endpoint = p;
            endpoint.port = port;
            pin_access(endpoint, p.lef);
            add_pin(std::move(endpoint));
          }
          continue;
        }
        add_pin(std::move(p));
      }
      net.bbox_hp = (xh - xl) + (yh - yl);
      for (size_t i = 1; i < net.pins.size(); ++i) {  // driver first: the tree grows from it
        const auto& pi = net.pins[i];
        if (pi.comp >= 0 && tech.macros.at(fp.components[pi.comp].macro.str()).pins.at(pi.lef).direction == "OUTPUT") {
          std::swap(net.pins[0], net.pins[i]);
          break;
        }
      }
      if (!drives.empty() && !net.clock && !net.pins.empty() && net.pins[0].comp >= 0) {
        if (const auto d = drives.find({fp.components[net.pins[0].comp].macro.str(), net.pins[0].lef}); d != drives.end()) {
          net.drive = {d->second, double(net.pins.size() - 1) * pin_ff + local_wire_ff * net.bbox_hp / fp.dbu};
          ++stat["nets_with_drive"];
        }
      }
      // (component pin lists are built after the swap below)
      // A terminal owns metal from the start, so it has to be the root of the tree.
      for (size_t i = 1; i < net.pins.size(); ++i) {
        if (net.pins[i].comp < 0 && net.pins[0].comp >= 0) {
          std::swap(net.pins[0], net.pins[i]);
        } else if (net.pins[i].comp < 0) {
          ++stat["extra_terminals"];
        }
      }
      for (auto o : own_tmp) {  // pin positions changed with the swaps above; find them again by name
        const auto& name = pin_names_tmp[o.pin];
        for (size_t i = 0; i < net.pins.size(); ++i) {
          if (net.pins[i].name == name) {
            o.pin = int(i);
          }
        }
        own[ni].push_back(o);
      }
      for (size_t i = 0; i < net.pins.size(); ++i) {
        if (net.pins[i].comp >= 0) {
          auto& ci = cinfo[net.pins[i].comp];
          ci.pins.emplace_back(int(ni), int(i));
        }
      }
    }
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (cinfo[c].settled) {
        attach_cell(int(c));
      } else {
        for (const auto& [n2, pi] : cinfo[c].pins) {
          nets[n2].pins[pi].cands.clear();
        }
        ++stat["cells_floating"];
      }
    }
    for (size_t c = 0; c < cinfo.size(); ++c) {  // counted once the straps and macro pins have their accesses
      if (!cinfo[c].settled) {
        continue;
      }
      for (const auto& [n2, pi] : cinfo[c].pins) {
        if (nets[n2].pins[pi].cands.empty()) {
          ++stat["pins_without_access"];
          if (opt.verbose) {
            std::cerr << "no access " << nets[n2].name << ' ' << nets[n2].pins[pi].name << ' ' << fp.components[c].macro.str() << '\n';
          }
        }
      }
    }
    // Give floating cells room for their pins to avoid packing pin-dense cells side by side. Reserve extra room on the right.
    // If the rows cannot hold the design, retry using just the cell widths.
    std::vector<std::pair<int, int>> roomy;  // cell, its own width
    if (opt.prelegal && opt.pin_footprint_per_site > 0) {
      for (size_t c = 0; c < cinfo.size(); ++c) {
        const auto m = tech.macros.find(fp.components[c].macro.str());
        if (cinfo[c].settled || !cinfo[c].movable || m == tech.macros.end() || !m->second.klass.starts_with("CORE") || gap_width.contains(int(c))) {
          continue;
        }
        const auto pins = std::count_if(m->second.pins.begin(), m->second.pins.end(),
                                        [](const auto& pin) { return pin.second.use != "POWER" && pin.second.use != "GROUND"; });
        const double requested = std::ceil(pins / opt.pin_footprint_per_site) * site;
        const int need = int(std::min(requested, double(cinfo[c].w) + 8 * site));
        if (need > cinfo[c].w) {
          roomy.emplace_back(int(c), cinfo[c].w);
          cinfo[c].w = need;
        }
      }
    }
    spread_targets();
    align_two_pin();
    plan_rows();
    if (!roomy.empty() && stat["plan_cells_left_out"] > 0) {
      for (const auto& [c, w] : roomy) {
        cinfo[c].w = w;
      }
      roomy.clear();
      stat["pin_footprint_given_up"] = 1;
      stat.erase("plan_cells_without_row");
      plan_rows();
    }
    stat["pin_footprint_cells"] = int64_t(roomy.size());
    // The clock pass freezes its endpoints for the signal pass. A row
    // plan that stranded one behind narrower data cells gets one more
    // packing attempt before any clock metal is committed.
    if (opt.clock_stage && stat["plan_cells_left_out"] > 0) {
      stat.erase("plan_cells_without_row");
      plan_rows(true);
    }
    anim_header();  // before any cell takes its site, so the log shows the legalization
    // A cell with metal of its own above M1 cannot take a site under wires that are already there, so these take
    // their sites now, before anything is routed. Without a route only the drivers of the clock come first (seat_all).
    if (opt.legalize_only) {
      margin_guests = find_margin_guests();
    }
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (cinfo[c].settled) {
        continue;
      }
      if (!cinfo[c].movable || (!opt.legalize_only && (cinfo[c].clock_sink || (opt.upfront_upper == 1 && upper_metal(int(c)))))) {
        stat["cells_settled_up_front"] += settle(int(c));
      }
    }
    if (!opt.reserve_cells.empty()) {
      std::ifstream cells(opt.reserve_cells);
      if (!cells) {
        throw std::runtime_error("cannot open pin-access cell list: " + opt.reserve_cells);
      }
      std::set<int> requested;
      for (std::string name; cells >> name;) {
        auto it = comp_index.find(name);
        if (it == comp_index.end()) {
          throw std::runtime_error("unknown pin-access cell: " + name);
        }
        requested.insert(it->second);
      }
      for (int c : requested) {
        if (cinfo[c].settled && reserve_cell(c)) {
          ++stat["cells_reserved_up_front"];
        }
      }
    }
    cell_grid_init();
    for (size_t c = 0; c < cinfo.size(); ++c) {
      cinfo[c].shared_tracks = is_shared_track_cell(int(c));
      if (cinfo[c].shared_tracks) {
        ++stat["shared_track_cells"];
        if (cinfo[c].settled) {
          cell_grid_update(int(c), 1);
        }
      }
    }
    adopt_wires();  // before any pin reservation, which must see the wires already there
    if (opt.access_patterns) {
      // Order shared-track cells with the most shared-track pins first so the tightest cells pick patterns first.
      std::vector<int> shared_cells;
      for (size_t c = 0; c < cinfo.size(); ++c) {
        if (cinfo[c].settled && cinfo[c].shared_tracks && !cinfo[c].reserved) {
          shared_cells.push_back(int(c));
        }
      }
      std::stable_sort(shared_cells.begin(), shared_cells.end(), [&](int a, int b) { return cinfo[a].pins.size() > cinfo[b].pins.size(); });
      for (int c : shared_cells) {
        if (reserve_cell(c)) {
          ++stat["pattern_cells_reserved"];
        }
      }
    }
    tiles_capacity();
  }

  // ---------- adopted routes (opt.adopt) ----------
  // A routed DEF read back for recovery: the wires of each signal net become its route, owned by the net on the tracks
  // and cut layers, so a repair may rip it and route it again. Only the shapes the router itself writes are adopted
  // (wires on a track along the layer, vias of its cut layers); a piece across the tracks (a pin jog, a macro pin
  // stub) stays fixed metal, so a net that has one keeps that piece when ripped.
  std::vector<int> adopted;
  int cut_of_via(const std::string& via) const {
    for (size_t k = 0; k < CL.size(); ++k) {
      if (CL[k].via == via) {
        return int(k);
      }
    }
    return -1;
  }
  int layer_of(const std::string& name) const {
    for (size_t l = 0; l < L.size(); ++l) {
      if (L[l].name == name) {
        return int(l);
      }
    }
    return name == pin_layer ? -1 : -2;
  }
  bool adopt_this(const ph::Net& n, const ph::Route_components& cells) const {
    return opt.adopt && !n.wires.empty() && cells.needs_route(tech, n) && (n.use.empty() || n.use == "SIGNAL" || n.use == "CLOCK") && adoptable(n);
  }
  bool adoptable(const ph::Net& n) const {
    for (const auto& w : n.wires) {
      for (const auto& p : w.paths) {
        if (p.width || !p.shape.empty() || !p.taper_rule.empty() || layer_of(p.layer) == -2) {
          return false;
        }
        for (const auto& st : p.steps) {
          if (std::holds_alternative<ph::Route_rect>(st) || (std::holds_alternative<ph::Route_via>(st) && cut_of_via(std::get<ph::Route_via>(st).name) < 0)) {
            return false;
          }
        }
      }
    }
    return true;
  }
  void adopt_wires() {
    resize_touched();
    int64_t keeps_dropped = 0, merged_foreign = 0;
    for (int ni : adopted) {
      auto& net = nets[ni];
      const auto hold = [&](int l, int t, int lo, int hi) {
        const int reach = L[l].e2e;
        auto& T = L[l].tr[t].s;  // a keep-out is advice for routes still to come: the wire takes its place
        const auto near = std::lower_bound(T.begin(), T.end(), lo - reach, [](const Seg& sg, int v) { return sg.hi < v; });
        const auto past = std::find_if(near, T.end(), [&](const Seg& sg) { return sg.lo > hi + reach; });
        const auto left = std::remove_if(near, past, [](const Seg& sg) { return is_keep(sg.net); });
        keeps_dropped += past - left;
        merged_foreign += std::count_if(near, left, [&](const Seg& sg) { return sg.net != ni && sg.hi >= lo && sg.lo <= hi; });
        T.erase(left, past);
        block(l, t, lo, hi, ni);
        tracks_for(ni, l).insert(t);
      };
      for (const auto& w : fp.nets[ni].wires) {
        for (const auto& p : w.paths) {
          int l = layer_of(p.layer), x = 0, y = 0, ext = 0;
          bool have = false;
          for (const auto& st : p.steps) {
            if (const auto* pt = std::get_if<ph::Route_point>(&st)) {
              const int nx = int(pt->x), ny = int(pt->y);
              const int next = l >= 0 ? int(pt->extension.value_or(L[l].w / 2)) : 0;
              if (have && l >= 0) {
                const auto& ly = L[l];
                const bool along = ly.horiz ? ny == y : nx == x;
                const int cross = ly.horiz ? y : x;
                const int t = along ? find(ly.tc, cross) : -1;
                const int a0 = ly.horiz ? x : y, a1 = ly.horiz ? nx : ny;
                if (t >= 0) {
                  const int lo = std::min(a0, a1) - (a0 <= a1 ? ext : next), hi = std::max(a0, a1) + (a0 <= a1 ? next : ext);
                  hold(l, t, lo, hi);
                  ++stat["adopt_wires"];
                } else if (l == 0 && (ly.horiz ? nx == x : ny == y) && ext == L[0].w / 2 && next == L[0].w / 2) {
                  // a pin jog (Cand::jog, written by write_def half a width past both centre lines): the net's bar
                  const int hw = ly.w / 2;
                  Cut bar = ly.horiz ? Cut{x - hw, std::min(y, ny), x + hw, std::max(y, ny), ni} : Cut{std::min(x, nx), y - hw, std::max(x, nx), y + hw, ni};
                  pad_metal(0, bar, true);
                  net.bars.push_back(bar);
                  ++stat["adopt_bars"];
                  // A jog of two tracks has no wire on the one between: hold the crossing, as commit does.
                  const int at = ly.horiz ? x : y, from = std::min(ly.horiz ? y : x, ly.horiz ? ny : nx),
                            to = std::max(ly.horiz ? y : x, ly.horiz ? ny : nx);
                  for (auto tc = std::upper_bound(ly.tc.begin(), ly.tc.end(), from); tc != ly.tc.end() && *tc < to; ++tc) {
                    hold(l, int(tc - ly.tc.begin()), at - hw, at + hw);
                  }
                } else {
                  const int hw = ly.w / 2;
                  ph::Rect r;
                  r.xl = std::min(x, nx) - (x == nx ? hw : std::max(ext, next));
                  r.xh = std::max(x, nx) + (x == nx ? hw : std::max(ext, next));
                  r.yl = std::min(y, ny) - (y == ny ? hw : std::max(ext, next));
                  r.yh = std::max(y, ny) + (y == ny ? hw : std::max(ext, next));
                  obstacle(ly.name, r, frame_wire);
                  ++stat["adopt_fixed_pieces"];
                }
              }
              x = nx, y = ny, ext = next, have = true;
            } else if (const auto* via = std::get_if<ph::Route_via>(&st)) {
              const int k = cut_of_via(via->name);
              add_cut(k, x, y, ni);
              net.vias.push_back({k, x, y});
              l = k;  // the path goes on on the upper layer of the cut
              ext = L[l].w / 2;
              ++stat["adopt_vias"];
            }
          }
        }
      }
      set_routed(net, true);
      net.routed_by = rb_adopted;
      net.adopted_signal = opt.recovery_only && opt.partial_ripup && !net.clock && !net.spaced
                           && std::ranges::all_of(fp.nets[ni].wires, [](const auto& wire) { return wire.type == "ROUTED"; });
      cell_grid_net(ni, -1);
      ++stat["adopt_nets"];
    }
    if (!adopted.empty()) {
      stat["adopt_keeps_dropped"] += keeps_dropped;
      stat["adopt_merged_foreign"] += merged_foreign;
    }
  }

  // Candidates and own metal of every pin of a cell at its current pose.
  // A macro pin is a short bar at the macro edge, on a routing layer and off its track grid. The bar is extended out
  // of the macro, as metal of the macro, and reached by a via from a track of the layer above or below that crosses
  // it. The layer below is covered by the macro, so it reaches the part outside only.
  // Other nets may not wall a macro pin in: one track above and one below keep a short stretch in front of the pin
  // for its net. A keep-out is not metal; the net's own wire takes it over, and a rip-up puts it back.
  struct Pin_keep {
    int l, t, lo, hi;
  };
  std::vector<std::vector<Pin_keep>> pin_keeps;  // per net
  bool keep_piece(int l, int t, int lo, int hi, int at, int ni) {
    const auto& ly = L[l];
    auto& T = L[l].tr[t].s;
    int from = lo;
    std::vector<Seg> add;
    for (const auto& sg : T) {  // the free stretches of [lo, hi], an end-to-end spacing away from what is there
      if (sg.hi < lo - ly.e2e || sg.lo > hi + ly.e2e) {
        continue;
      }
      if (sg.lo - ly.e2e - from >= ly.minlen) {
        add.push_back({from, sg.lo - ly.e2e, keep_of(ni)});
      }
      from = std::max(from, sg.hi + ly.e2e);
    }
    if (hi - from >= ly.minlen) {
      add.push_back({from, hi, keep_of(ni)});
    }
    bool covers = false;
    for (const auto& k : add) {
      if (k.lo <= at - ly.ext && k.hi >= at + ly.ext) {  // only the stretch that holds the landing is worth keeping
        T.insert(std::lower_bound(T.begin(), T.end(), k.lo, [](const Seg& sg, int v) { return sg.lo < v; }), k);
        covers = true;
      }
    }
    return covers;
  }
  struct Stub {
    int net, pin, l;
    int plo, phi, pin_lo, pin_hi, lo, hi;  // across the layer direction; the pin and the whole bar along it
  };
  std::vector<Stub> stubs;
  std::map<std::tuple<std::string, std::string, int, int>, std::pair<int, int>> kept_stubs;  // Frame::edge_stubs: pin, layer, across, pin low
  // Does the stub keep its distance from what is there? What lies over the macro and its keep-out margin is the
  // macro's own, also where a power via fused with it into an anonymous piece.
  bool stub_fits(size_t l, int plo, int phi, int alo, int ahi, int box_lo, int box_hi, int id, bool trace) const {
    const auto& ly = L[l];
    const int reach = std::max(ly.wide_clear, ly.cs);
    const int macro_margin = std::max(0, ly.wide_clear - ly.e2e) + ly.cs;
    const int lo = alo - ly.e2e - ly.cs, hi = ahi + ly.e2e + ly.cs;
    auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - reach - ly.w);
    for (; b != ly.tc.end() && *b <= phi + reach + ly.w; ++b) {
      if (std::max(plo - (*b + ly.w / 2), (*b - ly.w / 2) - phi) >= reach) {
        continue;
      }
      const auto& segments = ly.tr[b - ly.tc.begin()].s;
      auto first = std::lower_bound(segments.begin(), segments.end(), lo, [](const Seg& s, int pos) { return s.hi < pos; });
      for (; first != segments.end() && first->lo < hi; ++first) {
        const auto& sg = *first;
        if (sg.net == id) {
          continue;
        }
        if ((sg.lo < box_lo - macro_margin && std::min(sg.hi, box_lo - macro_margin) > lo && sg.lo < hi)
            || (sg.hi > box_hi + macro_margin && sg.hi > lo && std::max(sg.lo, box_hi + macro_margin) < hi)) {
          if (trace) {
            std::cerr << "stub from " << alo << " to " << ahi << " blocked on " << ly.name << " track " << *b << " by " << sg.net << " at " << sg.lo << " to "
                      << sg.hi << '\n';
          }
          return false;
        }
      }
    }
    return true;
  }
  // A pin at an edge of the macro that runs along the tracks of the pin's layer: a wire of that layer can leave the macro there
  // only across the tracks. The pin gets such a piece up to the first track beside the macro, and a landing on that track. Both
  // are metal of the pin from then on, like the jog of a port.
  bool side_pin_access(int c, int ni, int pi, size_t l, const ph::Rect& pin, const ph::Rect& box) {
    auto& ly = L[l];
    const int plo = int(ly.horiz ? pin.yl : pin.xl), phi = int(ly.horiz ? pin.yh : pin.xh);
    const int alo = int(ly.horiz ? pin.xl : pin.yl), ahi = int(ly.horiz ? pin.xh : pin.yh);
    const int edge_lo = int(std::lround(ly.horiz ? box.yl : box.xl)), edge_hi = int(std::lround(ly.horiz ? box.yh : box.xh));
    const bool down = plo <= edge_lo;
    if ((!down && phi < edge_hi) || std::min(phi - plo, ahi - alo) < ly.w) {
      return false;
    }
    if (!wrong_way_allowed(ly)) {
      ++stat["edge_pin_side_wrong_direction_rule"];
      return false;
    }
    const int half = ly.w / 2, at = alo + half + (ahi - alo - ly.w) / 2 / grid * grid;  // the piece lies inside the pin's metal
    const int from = down ? plo + half : phi - half;
    const int first = down ? int(std::upper_bound(ly.tc.begin(), ly.tc.end(), plo - half) - ly.tc.begin()) - 1
                           : int(std::lower_bound(ly.tc.begin(), ly.tc.end(), phi + half) - ly.tc.begin());
    const auto crosses = [&](int t) {  // the piece passes the track with the ordinary spacing to what is there
      return std::ranges::none_of(ly.tr[t].s, [&](const Seg& s) {
        return s.net != ni && s.net != -10 - c && !own_keep(s.net, ni) && s.lo < at + half + ly.spacing && s.hi > at - half - ly.spacing;
      });
    };
    // This close to the macro a wire can fit on a track that it cannot leave: a via needs metal on the next layer, which can have to
    // keep a larger distance from the macro, and the pieces of the pins on both sides end the track. A track farther away is as good.
    struct Landing_piece {
      int t, lo, hi;
    };
    std::optional<Landing_piece> piece;
    int tried = 0;
    for (int t = first; t >= 0 && t < int(ly.tc.size()) && std::abs(t - first) < 8 && tried < 4; t += down ? -1 : 1) {
      open_landing(c, int(l), t, at);
      std::optional<Landing_piece> fits;
      Undo undo;
      if (place(int(l), t, at - half, at + half, ni, undo)) {
        const auto& segments = ly.tr[t].s;
        const auto sg = std::ranges::find_if(segments, [&](const Seg& s) { return s.net == ni && s.lo <= at && at <= s.hi; });
        fits = {t, sg->lo, sg->hi};
      }
      restore(undo);
      if (fits) {
        ++tried;
        const bool leads_on = changes_layer(ni, int(l), t, at, u(150));
        if (leads_on || !piece) {
          piece = fits;
        }
        if (leads_on) {
          break;
        }
        ++stat["edge_pin_side_dead_ends"];
      } else if (!crosses(t)) {
        break;
      }
    }
    if (piece) {
      const auto [t, lo, hi] = *piece;
      block(int(l), t, lo, hi, ni);
      own[ni].push_back({ni, int(l), t, lo, hi, pi});
      port_bridges[ni].push_back(jogs.size());
      jogs.push_back({ni, pi, int(l), -1, t, at, from});
      const Cut bridge = ly.horiz ? Cut{at - half, std::min(from, ly.tc[t]) - half, at + half, std::max(from, ly.tc[t]) + half, ni}
                                  : Cut{std::min(from, ly.tc[t]) - half, at - half, std::max(from, ly.tc[t]) + half, at + half, ni};
      if (ly.bump > 0) {
        pad_metal(int(l), bridge, true);
      }
      if (ly.horiz) {  // no wire of another net on the tracks it crosses
        guard_pin_metal(ly, bridge.yl, bridge.yh, bridge.xl, bridge.xh, ni, true);
      } else {
        guard_pin_metal(ly, bridge.xl, bridge.xh, bridge.yl, bridge.yh, ni, true);
      }
      const auto above = std::lower_bound(ly.stops.begin(), ly.stops.end(), at);
      for (auto st : {above, above == ly.stops.begin() ? above : above - 1}) {
        if (st == ly.stops.end()) {
          continue;
        }
        Cand cd;
        cd.L = int(l);
        cd.t = t;
        cd.s = int(st - ly.stops.begin());
        cd.x = ly.horiz ? at : ly.tc[t];
        cd.y = ly.horiz ? ly.tc[t] : at;
        nets[ni].pins[pi].cands.push_back(cd);
        if (*st == at) {
          break;
        }
      }
      ++stat["edge_pin_side_landings"];
      return true;
    }
    ++stat["edge_pin_side_blocked"];
    if (opt.verbose) {
      std::cerr << "side pin blocked " << nets[ni].pins[pi].name << ' ' << ly.name << ' ' << plo << ' ' << phi << ' ' << at << '\n';
    }
    return false;
  }
  void edge_pin_access(int c, int ni, int pi, size_t l, const ph::Rect& r0) {
    const ph::Rect r{std::round(r0.xl), std::round(r0.yl), std::round(r0.xh), std::round(r0.yh)};
    const auto& comp = fp.components[c];
    const auto& m = tech.macros.at(comp.macro.str());
    auto& ly = L[l];
    auto& p = nets[ni].pins[pi];
    const auto box = footprint(m, comp.place, fp.dbu);
    const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
    const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
    const int box_lo = int(std::lround(ly.horiz ? box.xl : box.yl)), box_hi = int(std::lround(ly.horiz ? box.xh : box.yh));
    p.cx = int((r.xl + r.xh) / 2);
    p.cy = int((r.yl + r.yh) / 2);
    const bool side = alo > box_lo && ahi < box_hi && side_pin_access(c, ni, pi, l, r, box);
    if (phi - plo != ly.w) {
      if (!side) {
        ++stat["edge_pin_width_unsupported"];
        if (opt.verbose) {
          std::cerr << "edge pin width " << p.name << ' ' << ly.name << ' ' << int(r.xl) << ' ' << int(r.yl) << ' ' << int(r.xh) << ' ' << int(r.yh) << '\n';
        }
      }
      return;
    }
    int lo = alo, hi = ahi;
    if (alo <= box_lo || ahi >= box_hi) {
      const bool down = alo <= box_lo;
      bool done = false;
      // A power strap can block the long extension while leaving room for
      // the nearest landing. Every shorter trial must still meet the layer's
      // minimum length together with the LEF pin and pass the same spacing test.
      // The enclosure may straddle the pin edge, so the extension alone can be shorter than ly.ext.
      const int min_extension = std::max(0, ly.minlen - (ahi - alo));
      const int shortest = std::max(ly.ext, min_extension);
      std::array<int, 6> reaches{on_grid(u(200)), on_grid(u(120)), on_grid(std::max(shortest, ly.pitch)), on_grid(shortest)};
      for (int d : {-1, 1}) {
        const int adjacent = int(l) + d;
        if (adjacent < 0 || adjacent >= int(L.size())) {
          continue;
        }
        const auto& tracks = L[adjacent].tc;
        if (down) {
          const auto next = std::upper_bound(tracks.begin(), tracks.end(), ahi - ly.ext);
          if (next != tracks.begin()) {
            reaches[d < 0 ? 4 : 5] = on_grid(std::max(min_extension, alo + ly.ext - *std::prev(next)));
          }
        } else {
          const auto next = std::lower_bound(tracks.begin(), tracks.end(), alo + ly.ext);
          if (next != tracks.end()) {
            reaches[d < 0 ? 4 : 5] = on_grid(std::max(min_extension, *next + ly.ext - ahi));
          }
        }
      }
      std::sort(reaches.begin() + 4, reaches.end(), std::greater<>{});
      if (const auto kept = kept_stubs.find({p.name, ly.name, plo, alo}); kept != kept_stubs.end()) {
        const int slo = down ? kept->second.first : ahi, shi = down ? alo : kept->second.second;
        if (slo < shi) {  // the earlier stage's bar: its wires already keep clear of it
          const ph::Rect stub
              = ly.horiz ? ph::Rect{double(slo), double(plo), double(shi), double(phi)} : ph::Rect{double(plo), double(slo), double(phi), double(shi)};
          obstacle(ly.name, stub, -10 - c);
          lo = std::min(lo, slo);
          hi = std::max(hi, shi);
          done = true;
          ++stat["edge_pin_stubs_kept"];
        }
      }
      for (int reach : reaches) {
        if (done) {
          break;
        }
        if (reach == 0) {
          continue;
        }
        const int slo = down ? alo - reach : ahi, shi = down ? alo : ahi + reach;
        const ph::Rect stub
            = ly.horiz ? ph::Rect{double(slo), double(plo), double(shi), double(phi)} : ph::Rect{double(plo), double(slo), double(phi), double(shi)};
        if (stub_fits(l, plo, phi, slo, shi, box_lo, box_hi, -10 - c, !opt.trace.empty() && opt.trace == nets[ni].name)) {
          obstacle(ly.name, stub, -10 - c);
          lo = std::min(lo, slo);
          hi = std::max(hi, shi);
          done = true;
        }
      }
      stat[done ? "edge_pin_stubs" : "edge_pin_stub_blocked"] += 1;
      if (!done && opt.verbose) {
        std::cerr << "stub blocked " << p.name << ' ' << ly.name << " pin " << int(r.xl) << ' ' << int(r.yl) << ' ' << int(r.xh) << ' ' << int(r.yh) << '\n';
      }
    }
    stubs.push_back({ni, pi, int(l), plo, phi, alo, ahi, lo, hi});
    if (!cinfo[c].movable) {
      guard_block_pin(ly, plo, phi, lo, hi, lo != alo || hi != ahi);
    }
    const int pc = (plo + phi) / 2;
    for (int d : {1, -1}) {
      const int la = int(l) + d;
      if (la < 0 || la >= int(L.size())) {
        continue;
      }
      const auto& a = L[la];
      const int cut = std::max(int(l), la);
      int first = lo + ly.ext, last = hi - ly.ext;
      auto tk = std::lower_bound(a.tc.begin(), a.tc.end(), first);
      const bool direct = tk == a.tc.end() || *tk > last;
      for (auto o = tk; !direct && o != a.tc.end() && *o <= last; ++o) {
        open_landing(c, la, int(o - a.tc.begin()), pc);
      }
      if (direct) {
        // An existing macro pin supplies its own metal. A via whose complete
        // enclosure fits can land even when a new wire's end margin would not.
        const auto via = tech.vias.find(CL[cut].via);
        if (via == tech.vias.end() || !via->second.unsupported.empty()) {
          continue;
        }
        ph::Rect pad{1e18, 1e18, -1e18, -1e18};
        for (const auto& shape : via->second.shapes) {
          if (shape.layer == ly.name) {
            pad = pad.hull(shape.rect);
          }
        }
        if (pad.empty() || pc + std::lround((ly.horiz ? pad.yl : pad.xl) * fp.dbu) < plo || pc + std::lround((ly.horiz ? pad.yh : pad.xh) * fp.dbu) > phi) {
          continue;
        }
        first = alo - int(std::lround((ly.horiz ? pad.xl : pad.yl) * fp.dbu));
        last = ahi - int(std::lround((ly.horiz ? pad.xh : pad.yh) * fp.dbu));
        tk = std::lower_bound(a.tc.begin(), a.tc.end(), first);
      }
      for (; tk != a.tc.end() && *tk <= last; ++tk) {
        auto above = std::lower_bound(a.stops.begin(), a.stops.end(), pc);
        for (auto st : {above, above == a.stops.begin() ? above : above - 1}) {
          if (st == a.stops.end()) {
            continue;
          }
          Cand cd;
          cd.L = la;
          cd.t = int(tk - a.tc.begin());
          cd.s = int(st - a.stops.begin());
          cd.cut = cut;
          cd.stub = direct ? -1 : int(stubs.size()) - 1;
          cd.x = ly.horiz ? *tk : pc;
          cd.y = ly.horiz ? pc : *tk;
          p.cands.push_back(cd);
          if (*st == pc) {
            break;
          }
        }
      }
      // the landing kept for this pin: the crossing track furthest out of the macro that is still free there
      std::vector<int> order;
      for (auto u = std::lower_bound(a.tc.begin(), a.tc.end(), first); u != a.tc.end() && *u <= last; ++u) {
        order.push_back(int(u - a.tc.begin()));
      }
      if (hi > ahi) {
        std::reverse(order.begin(), order.end());
      }
      for (const int u : order) {
        int fl, fh;
        if (free_range(la, u, ni, pc, fl, fh) && cut_ok(std::max(int(l), la), ly.horiz ? a.tc[u] : pc, ly.horiz ? pc : a.tc[u], ni)
            && keep_piece(la, u, pc - this->u(150), pc + this->u(150), pc, ni)) {
          pin_keeps[ni].push_back({la, u, pc - this->u(150), pc + this->u(150)});
          ++stat["edge_pin_landings_kept"];
          break;
        }
      }
    }
  }
  void guard_pin_metal(Layer& ly, int plo, int phi, int alo, int ahi, int net, bool add) {
    const int half = ly.w / 2, spacing = wide_spacing(ly, std::min(phi - plo, ahi - alo));
    auto track = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - half - spacing);
    for (; track != ly.tc.end() && *track <= phi + half + spacing; ++track) {
      const int gap = std::max({0, plo - (*track + half), *track - half - phi});
      if (gap >= spacing) {
        continue;
      }
      const int margin = int(std::ceil(std::sqrt(int64_t(spacing) * spacing - int64_t(gap) * gap))) - 1;
      auto& tr = ly.tr[track - ly.tc.begin()];
      if (!add) {
        // Remove only this pin's entry. Another pin can have the same clearance window.
        auto it = std::ranges::find_if(tr.pin_clearance, [&](const Seg& sg) {
          return sg.net == net && sg.lo == alo - margin && sg.hi == ahi + margin;
        });
        if (it != tr.pin_clearance.end()) {
          tr.pin_clearance.erase(it);
        }
        continue;
      }
      tr.pin_clearance.push_back({alo - margin, ahi + margin, net});
      tr.pin_clearance_sorted = false;
      tr.max_pin_span = std::max(tr.max_pin_span, ahi - alo + 2 * margin);
    }
  }
  void attach_cell(int c) {
    update_cell_pins(c, true);
    count_pins(c, 1);
  }
  // A room transaction can seat a floating cell and then give the site back. Its connected
  // pin metal belongs to the nets, so remove_owner (cell obstacles) cannot undo it.
  void update_cell_pins(int c, bool add) {
    const auto& comp = fp.components[c];
    const auto& m = tech.macros.at(comp.macro.str());
    for (const auto& [ni, pi] : cinfo[c].pins) {
      auto& p = nets[ni].pins[pi];
      if (add) {
        pin_access(p, p.lef);
      }
      const bool macro = m.klass.starts_with("BLOCK");
      for (const auto& sh : m.pins.at(p.lef).access_shapes(p.port)) {
        for (size_t l = 0; l < L.size(); ++l) {
          auto& ly = L[l];
          if (ly.name != sh.layer) {
            continue;
          }
          const auto r = ph::placed_rect(m, comp.place, fp.dbu, sh.rect);
          if (macro) {
            if (add) {
              edge_pin_access(c, ni, pi, l, r);
            }
            continue;
          }
          const int plo = int(ly.horiz ? r.yl : r.xl), phi = int(ly.horiz ? r.yh : r.xh);
          const int alo = int(ly.horiz ? r.xl : r.yl), ahi = int(ly.horiz ? r.xh : r.yh);
          const int t2 = find(ly.tc, (plo + phi) / 2);
          if (t2 < 0 || phi - plo != ly.w) {
            // Extra pin rectangles are not routed segments. Reserve their clearance for both vias and track wires.
            if (ly.bump > 0 || ly.row_pins) {
              pad_metal(int(l), {int(r.xl), int(r.yl), int(r.xh), int(r.yh), ni}, add);
            }
            guard_pin_metal(ly, plo, phi, alo, ahi, ni, add);
            continue;
          }
          if (add) {
            block(int(l), t2, alo, ahi, ni);
            own[ni].push_back({ni, int(l), t2, alo, ahi, pi});
          } else {
            // Drop the strap from both the track and the list from which rip() would otherwise reinsert it.
            std::erase_if(ly.tr[t2].s, [&](const Seg& sg) { return sg.net == ni && sg.lo == alo && sg.hi == ahi; });
          }
        }
      }
      if (!add) {
        std::erase_if(own[ni], [&](const auto& strap) { return strap.pin == pi; });
      }
    }
  }
  void count_pins(int c, int sign) {
    for (const auto& [ni, pi] : cinfo[c].pins) {
      const auto& p = nets[ni].pins[pi];
      tile_pins[tile_of(p.cx, p.cy)] += sign;
    }
  }

  std::set<std::string> access_layers(const Pin& pin) const {
    std::set<std::string> layers;
    for (const auto& candidate : pin.cands) {
      layers.insert(L[candidate.L].name);
      if (candidate.cut >= 0) {
        const auto& cut = CL[candidate.cut];
        layers.insert(cut.lower);
        layers.insert(cut.upper);
      }
    }
    return layers;
  }

  // The repair coordinator also needs the other side of a DEF via. A frame-local definition overrides its LEF namesake.
  void write_repair_access(std::ostream& out) const {
    std::map<std::string, std::set<std::string>> vias;
    for (const auto& [name, via] : tech.vias) {
      for (const auto& shape : via.shapes) {
        vias[name].insert(shape.layer);
      }
    }
    for (const auto& via : fp.vias) {
      auto& layers = vias[via.name];
      layers.clear();
      if (via.generated) {
        layers.insert(via.generated->layers.begin(), via.generated->layers.end());
      } else {
        for (const auto& shape : via.shapes) {
          layers.insert(shape.layer);
        }
      }
    }
    for (const auto& [name, layers] : vias) {
      out << "via\t" << name;
      for (const auto& layer : layers) {
        out << '\t' << layer;
      }
      out << '\n';
    }
    for (const auto& net : nets) {
      for (const auto& pin : net.pins) {
        out << "pin\t" << net.name << '\t' << pin.name << '\t' << pin.cx << '\t' << pin.cy;
        for (const auto& layer : access_layers(pin)) {
          out << '\t' << layer;
        }
        out << '\n';
      }
    }
  }

  // ---------- global tiles ----------
  // Tiles record available routing capacity, routed wires, estimated demand and pins needing access.
  int tile_w = 1, tile_h = 1, tile_x0 = 0, tile_y0 = 0, tnx = 1, tny = 1;
  std::vector<float> cap_h, cap_v, gr_h, gr_v;
  std::vector<int> tile_pins;
  int tile_x(int x) const { return int(std::clamp<int64_t>((int64_t(x) - tile_x0) / tile_w, 0, tnx - 1)); }
  int tile_y(int y) const { return int(std::clamp<int64_t>((int64_t(y) - tile_y0) / tile_h, 0, tny - 1)); }
  std::pair<int, int> tile_interval(int index, bool x_axis) const {
    const int step = x_axis ? tile_w : tile_h;
    const int limit = int(x_axis ? fp.die.xh : fp.die.yh);
    const int64_t start = (x_axis ? tile_x0 : tile_y0) + int64_t(index) * step;
    return {int(start), int(std::min<int64_t>(start + step, limit))};
  }
  int tile_of(int x, int y) const { return tile_y(y) * tnx + tile_x(x); }
  double tile_distance(int dx, int dy) const { return double(dx) / tile_w + double(dy) / tile_h; }
  // Corridor of a long connection (opt.corridor_tiles): the cheapest tile path between its ends by tile utilization
  // (metal plus the estimates of unrouted nets over capacity), widened by opt.corridor_width tiles. The search keeps to
  // it first, so a long connection in a uniformly busy region does not spend its budget on the whole box.
  std::vector<char> corridor;
  std::vector<int> corridor_set;
  bool corridor_on = false;
  void corridor_clear() {
    for (int i : corridor_set) {
      corridor[size_t(i)] = 0;
    }
    corridor_set.clear();
  }
  bool corridor_build(int x0, int y0, int x1, int y1) {
    if (gr_h.empty() || cap_h.empty()) {
      return false;
    }
    if (corridor.size() != size_t(tnx) * size_t(tny)) {
      corridor.assign(size_t(tnx) * size_t(tny), 0);
      corridor_set.clear();
    }
    corridor_clear();
    const int ax = tile_x(x0), ay = tile_y(y0);
    const int bx = tile_x(x1), by = tile_y(y1);
    const int mg = 4;  // the tile path may leave the connection's box by this many tiles
    const int xl = std::max(0, std::min(ax, bx) - mg), xh = std::min(tnx - 1, std::max(ax, bx) + mg);
    const int yl = std::max(0, std::min(ay, by) - mg), yh = std::min(tny - 1, std::max(ay, by) + mg);
    const int W = xh - xl + 1, H = yh - yl + 1;
    std::vector<float> dist(size_t(W) * H, std::numeric_limits<float>::infinity());
    std::vector<int> from(size_t(W) * H, -1);
    using Item = std::pair<float, int>;
    std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
    const auto li = [&](int x, int y) { return (y - yl) * W + (x - xl); };
    dist[size_t(li(ax, ay))] = 0;
    q.emplace(0.0f, li(ax, ay));
    const int goal = li(bx, by);
    while (!q.empty()) {
      const auto [d, i] = q.top();
      q.pop();
      if (d > dist[size_t(i)]) {
        continue;
      }
      if (i == goal) {
        break;
      }
      const int x = xl + i % W, y = yl + i / W;
      for (const auto& [dx, dy] : {
               std::pair{ 1,  0},
               {-1,  0},
               { 0,  1},
               { 0, -1}
      }) {
        const int nx = x + dx, ny = y + dy;
        if (nx < xl || nx > xh || ny < yl || ny > yh) {
          continue;
        }
        const double u = tile_util(nx, ny);
        const float nd = d + float(1.0 + opt.corridor_cong * std::max(0.0, u - 0.7));
        const int j = li(nx, ny);
        if (nd < dist[size_t(j)]) {
          dist[size_t(j)] = nd;
          from[size_t(j)] = i;
          q.emplace(nd, j);
        }
      }
    }
    if (!std::isfinite(dist[size_t(goal)])) {
      return false;
    }
    const int wd = std::max(0, opt.corridor_width);
    for (int i = goal; i >= 0; i = from[size_t(i)]) {
      const int x = xl + i % W, y = yl + i / W;
      for (int yy = std::max(0, y - wd); yy <= std::min(tny - 1, y + wd); ++yy) {
        for (int xx = std::max(0, x - wd); xx <= std::min(tnx - 1, x + wd); ++xx) {
          const int t = yy * tnx + xx;
          if (!corridor[size_t(t)]) {
            corridor[size_t(t)] = 1;
            corridor_set.push_back(t);
          }
        }
      }
    }
    return true;
  }
  static bool lef_flop_footprint(const ph::Macro& m) {
    bool clock = false, data_in = false, data_out = false;
    for (const auto& [name, pin] : m.pins) {
      if (pin.use == "CLOCK") {
        if (pin.direction == "OUTPUT") {
          return false;
        }
        clock |= pin.direction == "INPUT";
      } else if (pin.use != "POWER" && pin.use != "GROUND") {
        data_in |= pin.direction == "INPUT";
        data_out |= pin.direction == "OUTPUT";
      }
    }
    return !m.clock_gate && clock && data_in && data_out;
  }
  void size_gcells(const std::set<std::string_view>& used) {
    const auto& row_site = tech.sites.at(fp.rows.front().site);
    int single_h = row_h;
    std::set<std::string_view> row_sites;
    for (const auto& row : fp.rows) {
      row_sites.insert(row.site);
    }
    for (const auto& [name, orientation] : row_site.row_pattern) {
      row_sites.insert(name);
      const auto& part = tech.sites.at(name);
      const auto bounds = ph::orient_rect({0, 0, part.width, part.height}, part.width, part.height, orientation);
      single_h = std::min(single_h, int(std::llround((bounds.yh - bounds.yl) * fp.dbu)));
    }
    if (single_h <= 0) {
      throw std::runtime_error("congestion grid needs a positive LEF placement row height");
    }
    tile_h = 4 * single_h;
    const auto flops = opt.rc_liberty.empty() ? std::set<std::string>{} : livehd::liberty::single_bit_flop_names(opt.rc_liberty);
    // Prefer instantiated masters, then the fewest whole rows, then the narrowest footprint.
    std::optional<std::tuple<bool, int, int>> reference;
    for (const auto& [name, m] : tech.macros) {
      const int h = int(std::llround(m.height * fp.dbu)), w = int(std::llround(m.width * fp.dbu));
      if (!m.klass.starts_with("CORE") || m.virtual_proxy || w <= 0 || h <= 0 || h % single_h != 0) {
        continue;
      }
      const bool instantiated = used.contains(name);
      if (!instantiated && !m.site.empty() && !row_sites.contains(m.site)) {
        const auto site_it = tech.sites.find(m.site);
        if (site_it == tech.sites.end()
            || !std::ranges::any_of(site_it->second.row_pattern, [&](const auto& part) { return row_sites.contains(part.first); })) {
          continue;
        }
      }
      if (!(opt.rc_liberty.empty() ? lef_flop_footprint(m) : flops.contains(name))) {
        continue;
      }
      const auto rank = std::tuple{!instantiated, h, w};
      if (!reference || rank < *reference) {
        reference = rank;
      }
    }
    // Keep the width nearest four rows that holds two small flops across. If no track multiple
    // fits in that interval, use the first multiple that accommodates the pair.
    const int pitch = L[L[0].horiz ? 1 : 0].pitch;
    int lo = 1, hi = std::numeric_limits<int>::max();
    if (reference) {
      const auto [unused, h, w] = *reference;
      lo = (2 * w + pitch - 1) / pitch;
      hi = std::max(lo, (3 * w - 1) / pitch);
      stat["gcell_flop_width_dbu"] = w;
      stat["gcell_flop_height_dbu"] = h;
    }
    tile_w = std::clamp((tile_h + pitch / 2) / pitch, lo, hi) * pitch;
    stat["gcell_width_dbu"] = tile_w;
    stat["gcell_height_dbu"] = tile_h;
  }
  void tiles_init(const std::set<std::string_view>& used) {
    size_gcells(used);
    tile_x0 = int(fp.die.xl);
    tile_y0 = int(fp.die.yl);
    const auto columns = std::max<int64_t>(1, (int64_t(fp.die.xh) - tile_x0 + tile_w - 1) / tile_w);
    const auto rows = std::max<int64_t>(1, (int64_t(fp.die.yh) - tile_y0 + tile_h - 1) / tile_h);
    if (columns > INT32_MAX / rows) {
      throw std::runtime_error("congestion grid exceeds the supported tile index range");
    }
    tnx = int(columns);
    tny = int(rows);
    cap_h.assign(size_t(tnx) * tny, 0);
    cap_v = gr_h = gr_v = cap_h;
    tile_pins.assign(size_t(tnx) * tny, 0);
  }
  // Wire length of one direction inside a tile: obstacles (owner < 0) or signal wires (owner >= 0).
  double tile_metal(int tx, int ty, bool horiz, bool signal, int only_layer = -1) const {
    double sum = 0;
    const auto [plo, phi] = tile_interval(horiz ? ty : tx, !horiz);
    const auto [alo, ahi] = tile_interval(horiz ? tx : ty, horiz);
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      if (ly.horiz != horiz || (only_layer >= 0 && int(l) != only_layer)) {
        continue;
      }
      auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), plo);
      for (; b != ly.tc.end() && *b < phi; ++b) {
        const auto& T = ly.tr[b - ly.tc.begin()].s;
        auto it = std::lower_bound(T.begin(), T.end(), alo, [](const Seg& sg, int v) { return sg.hi < v; });
        for (; it != T.end() && it->lo < ahi; ++it) {
          if (is_keep(it->net)) {
            continue;
          }
          if ((it->net >= 0) == signal) {
            sum += std::min(it->hi, ahi) - std::max(it->lo, alo);
          }
        }
      }
    }
    return sum / std::max(1, ahi - alo);
  }
  void tiles_capacity() {
    for (int ty = 0; ty < tny; ++ty) {
      for (int tx = 0; tx < tnx; ++tx) {
        for (bool horiz : {true, false}) {
          double tracks = 0;
          const auto [lo, hi] = tile_interval(horiz ? ty : tx, !horiz);
          for (const auto& ly : L) {
            if (ly.horiz == horiz) {
              tracks += double(std::lower_bound(ly.tc.begin(), ly.tc.end(), hi) - std::lower_bound(ly.tc.begin(), ly.tc.end(), lo));
            }
          }
          (horiz ? cap_h : cap_v)[size_t(ty) * tnx + tx] = float(std::max(1.0, tracks - tile_metal(tx, ty, horiz, false)));
        }
      }
    }
  }
  double tile_util(int tx, int ty) const {
    const size_t i = size_t(ty) * tnx + tx;
    return std::max((tile_metal(tx, ty, true, true) + gr_h[i]) / cap_h[i], (tile_metal(tx, ty, false, true) + gr_v[i]) / cap_v[i]);
  }
  // Pins waiting for a pad against the escape-layer pad slots (two columns each) the tile still has.
  double tile_access(int tx, int ty) const {
    const auto& escape = L[0];
    const auto [lo, hi] = tile_interval(escape.horiz ? ty : tx, !escape.horiz);
    const auto [along_lo, along_hi] = tile_interval(escape.horiz ? tx : ty, escape.horiz);
    const auto tracks = std::lower_bound(escape.tc.begin(), escape.tc.end(), hi) - std::lower_bound(escape.tc.begin(), escape.tc.end(), lo);
    const double free_len = std::max(1.0, (tracks - tile_metal(tx, ty, escape.horiz, false, 0)) * (along_hi - along_lo));
    return tile_pins[size_t(ty) * tnx + tx] / (free_len / (2.0 * L[1].pitch));
  }
  // Consecutive candidate sites usually share a tile. Its metal and demand are fixed until
  // the cell chooses a site. Keep the last tile cost only for the duration of this choice.
  auto site_tile_penalties() const {
    return [this, last = -1, penalty = 0.0](int index) mutable {
      if (index != last) {
        const int tx = index % tnx, ty = index / tnx;
        penalty = 0.5 * (tile_w + tile_h) * (2.0 * std::max(0.0, tile_util(tx, ty) - 0.8) + std::max(0.0, tile_access(tx, ty) - 0.5));
        last = index;
      }
      return penalty;
    };
  }
  // Estimated demand of an unrouted net: half of each L between the pins a spanning tree joins.
  void gr_net(int ni, float sign) {
    const auto& pins = nets[ni].pins;
    const size_t n = pins.size();
    std::vector<int> best(n, INT32_MAX), from(n, 0);
    std::vector<char> in(n, 0);
    in[0] = 1;
    for (size_t i = 1; i < n; ++i) {
      best[i] = std::abs(pins[i].cx - pins[0].cx) + std::abs(pins[i].cy - pins[0].cy);
    }
    for (size_t k = 1; k < n; ++k) {
      int b = -1;
      for (size_t i = 0; i < n; ++i) {
        if (!in[i] && (b < 0 || best[i] < best[b])) {
          b = int(i);
        }
      }
      in[b] = 1;
      const int ax = tile_x(pins[from[b]].cx), ay = tile_y(pins[from[b]].cy);
      const int bx = tile_x(pins[b].cx), by = tile_y(pins[b].cy);
      for (int x = std::min(ax, bx); x <= std::max(ax, bx) && ax != bx; ++x) {
        gr_h[size_t(ay) * tnx + x] += 0.5f * sign;
        gr_h[size_t(by) * tnx + x] += 0.5f * sign;
      }
      for (int y = std::min(ay, by); y <= std::max(ay, by) && ay != by; ++y) {
        gr_v[size_t(y) * tnx + ax] += 0.5f * sign;
        gr_v[size_t(y) * tnx + bx] += 0.5f * sign;
      }
      for (size_t i = 0; i < n; ++i) {
        const int d = std::abs(pins[i].cx - pins[b].cx) + std::abs(pins[i].cy - pins[b].cy);
        if (!in[i] && d < best[i]) {
          best[i] = d;
          from[i] = b;
        }
      }
    }
  }
  // Through wires pay extra on the two escape layers in tiles with many pins. The multiplier is at least one so the search heuristic
  // remains a lower bound. The tile counts are computed before routing.
  std::vector<float> tile_cost;
  void tile_costs_init() {
    tile_cost.clear();
    if (opt.pin_cost <= 0) {
      return;
    }
    tile_cost.assign(tile_pins.size(), 1.0f);
    int64_t dense = 0;
    for (size_t i = 0; i < tile_pins.size(); ++i) {
      if (tile_pins[i] > opt.pin_tile) {
        tile_cost[i] = float(1.0 + opt.pin_cost * (double(tile_pins[i]) / opt.pin_tile - 1.0));
        ++dense;
      }
    }
    stat["pin_dense_tiles"] = dense;
  }
  // Nets take the cheapest layer one after another. Once its tracks in a gcell are full, no pin below gets up through it any more, while
  // the next layer of the same direction may be half empty. So a wire pays more on a layer where more than half of its tracks in the
  // gcell will be taken. The nets that still wait count with their coarse routes, spread over the layers of a direction as the wires
  // are so far. No factor is below one: the search's estimate stays a lower bound.
  std::vector<float> fill_price;  // layer * gcells + gcell
  static float fill_factor(double fill, double price) { return float(1.0 + price * std::clamp(2.0 * fill - 1.0, 0.0, 1.0)); }
  void fill_prices() {
    fill_price.clear();
    if (opt.fill_cost <= 0 || !route_ledger) {
      return;
    }
    const size_t gcells = size_t(hints->cols) * size_t(hints->rows);
    std::array<std::vector<int64_t>, 2> waiting{std::vector<int64_t>(gcells), std::vector<int64_t>(gcells)};  // length along x, along y
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      if (nets[ni].routed || !nets[ni].selected) {
        continue;
      }
      for (const int edge : route_ledger->path(int(ni))) {
        const bool north = edge % 2 != 0;
        const size_t from = size_t(edge / 2), to = from + size_t(north ? hints->cols : 1);
        const int64_t half = (north ? hints->tile_h : hints->tile_w) / 2;
        waiting[north][from] += half;
        waiting[north][to] += half;
      }
    }
    std::vector<int64_t> taken(L.size() * gcells), length(L.size() * gcells), wires(L.size());
    std::array<int64_t, 2> all_wires{};
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      const int cells = ly.horiz ? hints->cols : hints->rows, stride = ly.horiz ? 1 : hints->cols;
      const int64_t size = ly.horiz ? hints->tile_w : hints->tile_h, origin = ly.horiz ? hints->x0 : hints->y0;
      const auto add = [&](std::vector<int64_t>& sum, int first, int64_t lo, int64_t hi) {
        lo = std::max<int64_t>(lo, ly.die_lo) - origin;
        hi = std::min<int64_t>(hi, ly.die_hi) - origin;
        for (int c = int(std::clamp<int64_t>(lo / size, 0, cells - 1)); lo < hi && c < cells; ++c) {
          const int64_t end = c + 1 == cells ? hi : std::min(hi, (c + 1) * size);  // the last gcell reaches to the edge of the die
          sum[l * gcells + size_t(first + c * stride)] += end - lo;
          lo = end;
        }
      };
      for (size_t t = 0; t < ly.tc.size(); ++t) {
        add(length, ly.track_gcell[t], ly.die_lo, ly.die_hi);
        for (const auto& sg : ly.tr[t].s) {
          if (!is_keep(sg.net)) {
            add(taken, ly.track_gcell[t], sg.lo, sg.hi);
          }
          if (sg.net >= 0) {
            wires[l] += sg.hi - sg.lo;
          }
        }
      }
      all_wires[!ly.horiz] += wires[l];
    }
    fill_price.assign(L.size() * gcells, 1.0F);
    for (size_t l = 0; l < L.size(); ++l) {
      const bool north = !L[l].horiz;
      const double share = all_wires[north] > 0 ? double(wires[l]) / double(all_wires[north]) : 0;
      for (size_t g = 0; g < gcells; ++g) {
        if (const size_t i = l * gcells + g; length[i] > 0) {
          fill_price[i] = fill_factor((double(taken[i]) + share * double(waiting[north][g])) / double(length[i]), opt.fill_cost);
        }
      }
    }
    ++stat["fill_price_updates"];
  }
  void tiles_report(const std::string& tag) {
    int over = 0;
    double worst = 0, access = 0;
    for (int ty = 0; ty < tny; ++ty) {
      for (int tx = 0; tx < tnx; ++tx) {
        const double u = tile_util(tx, ty);
        over += u > 1.0;
        worst = std::max(worst, u);
        access = std::max(access, tile_access(tx, ty));
      }
    }
    // Per layer: the track length the die has, what obstacles take (rails, power grid, pins, cell metal) and what
    // signal wires take. What is left is the capacity a technology really gives the router in each direction.
    for (const auto& ly : L) {
      int64_t all = 0, blocked = 0, wires = 0;
      const int lo = ly.die_lo, hi = ly.die_hi;
      for (size_t t = 0; t < ly.tc.size(); ++t) {
        all += hi - lo;
        for (const auto& sg : ly.tr[t].s) {
          const int64_t len = std::max(0, std::min(sg.hi, hi) - std::max(sg.lo, lo));
          if (!is_keep(sg.net)) {
            (sg.net >= 0 ? wires : blocked) += len;
          }
        }
      }
      stat["cap_" + ly.name + (ly.horiz ? "_h" : "_v") + "_track_nm"] = all;
      stat["cap_" + ly.name + (ly.horiz ? "_h" : "_v") + "_blocked_nm_" + tag] = blocked;
      stat["cap_" + ly.name + (ly.horiz ? "_h" : "_v") + "_wires_nm_" + tag] = wires;
    }
    stat["tiles"] = int64_t(tnx) * tny;
    stat["tiles_over_" + tag] = over;
    stat["tile_util_max_pct_" + tag] = int64_t(worst * 100);
    stat["tile_access_max_pct_" + tag] = int64_t(access * 100);
  }

  // Fine 4-site by 1-row grid counting unrouted signal pins on shared-track cells, so passing M2/M3 wires can pay extra
  // directly over cells whose shared-track pins are still waiting to escape, and pay nothing once those pins are out.
  int cbin_w = 0, cbin_h = 0;  // four sites by one row, set with the technology
  int cbnx = 1, cbny = 1;
  std::vector<int16_t> cell_unrouted;
  void cell_grid_init() {
    cbnx = int(fp.die.xh) / cbin_w + 2;
    cbny = int(fp.die.yh) / cbin_h + 2;
    cell_unrouted.assign(size_t(cbnx) * cbny, 0);
  }
  size_t cbin_of(int x, int y) const { return size_t(std::clamp(y / cbin_h, 0, cbny - 1)) * cbnx + std::clamp(x / cbin_w, 0, cbnx - 1); }
  void cell_grid_span(int x, int y, int w, int delta) {
    if (cell_unrouted.empty() || delta == 0) {
      return;
    }
    const int by = std::clamp((y + row_h / 2) / cbin_h, 0, cbny - 1);
    const int bx0 = std::clamp(x / cbin_w, 0, cbnx - 1);
    const int bx1 = std::clamp(std::max(x, x + w - 1) / cbin_w, 0, cbnx - 1);
    for (int bx = bx0; bx <= bx1; ++bx) {
      auto& v = cell_unrouted[size_t(by) * cbnx + bx];
      v = int16_t(std::max(0, int(v) + delta));
    }
  }
  void cell_grid_update(int c, int sign) {
    if (!cinfo[c].shared_tracks || cell_unrouted.empty()) {
      return;
    }
    int unrouted = 0;
    for (const auto& [ni, pi] : cinfo[c].pins) {
      if (!nets[ni].skip && !nets[ni].routed) {
        ++unrouted;
      }
    }
    cell_grid_span(int(fp.components[c].place.x), int(fp.components[c].place.y), cinfo[c].macro_w, sign * unrouted);
  }
  void cell_grid_net(int ni, int sign) {
    if (cell_unrouted.empty()) {
      return;
    }
    for (const auto& p : nets[ni].pins) {
      if (p.comp >= 0 && cinfo[p.comp].settled && cinfo[p.comp].shared_tracks) {
        cell_grid_span(int(fp.components[p.comp].place.x), int(fp.components[p.comp].place.y), cinfo[p.comp].macro_w, sign);
      }
    }
  }

  // ---------- sites ----------
  struct Site_pick {
    bool ok = false;
    int x = 0, y = 0;
    double cost = 1e30;
  };
  bool pins_reachable_basic(int c) {
    for (const auto& [n2, pi] : cinfo[c].pins) {
      Pin tmp = nets[n2].pins[pi];
      pin_access(tmp, tmp.lef);
      bool any = tmp.cands.empty();  // strap pins are judged after they are attached
      for (const auto& cd : tmp.cands) {
        any = any || cand_usable(n2, cd);
      }
      if (!any) {
        return false;
      }
    }
    return true;
  }
  bool pins_reachable(int c) {
    if (!pins_reachable_basic(c)) {
      return false;
    }
    if (opt.access_patterns && cinfo[c].shared_tracks) {
      return check_cell_escapes_at_pose(c);
    }
    return true;
  }
  // Nearest free site to (ax, ay) for an unplaced cell: displacement plus the crowding of the tile it lands in.
  // `keep_off` excludes the neighbourhood the cell is leaving.
  Site_pick find_site(int c, int ax, int ay, bool need_access, int max_dist, int off_y = INT32_MIN, int off_lo = 0, int off_hi = 0) {
    auto tile_penalty = site_tile_penalties();
    Site_pick best;
    auto& comp = fp.components[c];
    const auto keep = comp.place;
    const int w = cinfo[c].w;
    const int base = int(std::lower_bound(row_ys.begin(), row_ys.end(), ay) - row_ys.begin());
    for (int k = 0; k < int(row_ys.size()); ++k) {
      bool any_row = false;
      for (int ri : {base - 1 - k, base + k}) {
        if (ri < 0 || ri >= int(row_ys.size())) {
          continue;
        }
        const int ry = row_ys[ri], dy = std::abs(ry - ay);
        if (dy >= best.cost || dy > max_dist) {
          continue;
        }
        any_row = true;
        if (!row_takes(c, ry)) {
          continue;
        }
        const auto& v = row_cells[ry];
        const auto sp = row_span.at(ry);
        const int idx = int(std::lower_bound(v.begin(), v.end(), ax, [&](int a, int x) { return fp.components[a].place.x < x; }) - v.begin());
        for (int step = 0; step <= 2 * int(v.size()) + 1 && step < 24; ++step) {
          const int g = idx + ((step & 1) ? -(step + 1) / 2 : step / 2);
          if (g < 0 || g > int(v.size())) {
            continue;
          }
          const int a = g == 0 ? sp.first : int(fp.components[v[g - 1]].place.x) + cinfo[v[g - 1]].w;
          const int b = g == int(v.size()) ? sp.second : int(fp.components[v[g]].place.x);
          if (b - a < w || pending_between(ry, g == 0 ? -1 : v[g - 1], g == int(v.size()) ? -1 : v[g]) > 0) {
            continue;
          }
          const int lo = sp.first + (a - sp.first + site - 1) / site * site, hi = sp.first + (b - w - sp.first) / site * site;
          if (lo > hi) {
            continue;
          }
          int x = std::clamp(sp.first + (ax - sp.first + site / 2) / site * site, lo, hi);
          if (ry == off_y && x >= off_lo && x < off_hi) {
            continue;
          }
          const double cost = std::abs(x - ax) + dy + tile_penalty(tile_of(x, ry));
          if (cost >= best.cost || std::abs(x - ax) + dy > max_dist) {
            continue;
          }
          comp.place.x = x;
          comp.place.y = ry;
          comp.place.orientation = site_orientation(c, ry);
          if (comp_obstacles(c, false) && (!need_access || pins_reachable(c))) {
            best = {true, x, ry, cost};
          }
        }
      }
      if (!any_row && k > 0) {
        break;
      }
    }
    comp.place = keep;
    return best;
  }
  // The same row orientation seen in a mirror: the pins of the cell trade sides.
  static ph::Orientation mirrored(ph::Orientation o) {
    switch (o) {
      case ph::Orientation::N : return ph::Orientation::FN;
      case ph::Orientation::FN: return ph::Orientation::N;
      case ph::Orientation::FS: return ph::Orientation::S;
      case ph::Orientation::S : return ph::Orientation::FS;
      default                 : return o;
    }
  }
  ph::Orientation site_orientation(int c, int y) const {
    const auto o = row_orient.at(y);
    return cinfo[c].flipped ? mirrored(o) : o;
  }
  // May the cell stand in the row at y: the row has its site, and the orientation it would get there is allowed.
  bool row_takes(int c, int y) const {
    const auto& macro = fp.components[c].macro.str();
    const auto foreign = foreign_rows.find(macro);
    return (foreign == foreign_rows.end() || !foreign->second.contains(y)) && ph::orientation_allowed(tech.macros.at(macro), site_orientation(c, y));
  }
  // The rows of a frame can have more than one site. A cell that fits none of them may use all: the last check reports it.
  void find_foreign_rows() {
    const auto& base = fp.rows.front().site;
    if (std::ranges::all_of(fp.rows, [&](const auto& row) { return row.site == base; })) {
      return;
    }
    std::set<std::string> seen;
    for (const auto& cell : fp.components) {
      const auto& macro = cell.macro.str();
      if (!seen.insert(macro).second) {
        continue;
      }
      const auto& master = tech.macros.at(macro);
      const auto width = std::llround(master.width * fp.dbu);
      std::set<int> refused(row_ys.begin(), row_ys.end());
      for (const auto& row : fp.rows) {
        if (ph::row_site_at(tech, row, master, row.x, width, fp.dbu, base)) {
          refused.erase(int(row.y));
        }
      }
      if (!refused.empty() && refused.size() < row_ys.size()) {
        foreign_rows.emplace(macro, std::move(refused));
      }
    }
  }
  // ---------- animation log (opt.anim): one JSON object per line, for tools/routefirst/anim ----------
  std::shared_ptr<std::ofstream> anim_out;  // shared: the router copies of keep_best keep writing to the same file
  const char* anim_kind = "settle";
  void anim(const std::string& line) {
    if (anim_out) {
      *anim_out << line << '\n';
    }
  }
  int anim_net = -1;  // the net a cell takes its site for, in the animation log
  void anim_cell(int c, const char* kind) {
    if (!anim_out) {
      return;
    }
    const auto& p = fp.components[size_t(c)].place;
    anim(std::format(R"({{"e":"cell","k":"{}","c":{},"x":{},"y":{},"for":{}}})", kind, c, p.x, p.y, anim_net));
  }
  std::string anim_wires(int ni) const {
    std::string out = "[";
    bool first = true;
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(ni, l)) {
        for (const auto& sg : L[l].tr[t].s) {
          if (sg.net != ni) {
            continue;
          }
          const int c = L[l].tc[size_t(t)];
          const int x1 = L[l].horiz ? sg.lo : c, y1 = L[l].horiz ? c : sg.lo, x2 = L[l].horiz ? sg.hi : c, y2 = L[l].horiz ? c : sg.hi;
          out += std::format("{}[{},{},{},{},{}]", first ? "" : ",", l, x1, y1, x2, y2);
          first = false;
        }
      }
    }
    out += "]";
    return out;
  }
  std::string anim_vias(int ni) const {
    std::string out = "[";
    for (size_t k = 0; k < nets[ni].vias.size(); ++k) {
      const auto& v = nets[ni].vias[k];
      out += std::format("{}[{},{},{}]", k ? "," : "", v.cl, v.x, v.y);
    }
    return out + "]";
  }
  void anim_route(int ni, const char* kind) {
    if (anim_out) {
      anim(std::format(R"({{"e":"route","k":"{}","n":{},"w":{},"v":{}}})", kind, ni, anim_wires(ni), anim_vias(ni)));
    }
  }
  void anim_snapshot(const char* why) {  // after a restore: every cell and every routed net as they are now
    if (!anim_out) {
      return;
    }
    anim(std::format(R"({{"e":"snapshot","why":"{}"}})", why));
    for (size_t c = 0; c < cinfo.size(); ++c) {
      anim_cell(int(c), "snapshot");
    }
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      if (nets[ni].routed) {
        anim_route(int(ni), "snapshot");
      }
    }
  }
  // DEF names can contain literal backslashes before bus indices. Escape every external
  // name as a JSON string so movement and route traces can be replayed losslessly.
  static std::string anim_name(std::string_view name) {
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.String(name.data(), static_cast<rapidjson::SizeType>(name.size()));
    return {buffer.GetString(), buffer.GetSize()};
  }
  void anim_header() {
    if (opt.anim.empty()) {
      return;
    }
    anim_out = std::make_shared<std::ofstream>(opt.anim);
    std::string layers = "[";
    for (size_t l = 0; l < L.size(); ++l) {
      layers += std::format(R"({}{{"name":{},"h":{},"w":{}}})", l ? "," : "", anim_name(L[l].name), L[l].horiz ? 1 : 0, L[l].w);
    }
    layers += "]";
    std::string rows = "[";
    bool first = true;
    for (const auto& [y, span] : row_span) {
      rows += std::format("{}[{},{},{}]", first ? "" : ",", y, span.first, span.second);
      first = false;
    }
    rows += "]";
    anim(std::format(R"({{"e":"header","dbu":{},"die":[{},{},{},{}],"row_h":{},"site":{},"layers":{},"rows":{}}})", fp.dbu, fp.die.xl, fp.die.yl, fp.die.xh,
                     fp.die.yh, row_h, site, layers, rows));
    for (size_t c = 0; c < cinfo.size(); ++c) {
      const auto& comp = fp.components[c];
      anim(std::format(R"({{"e":"cdef","c":{},"name":{},"macro":{},"x":{},"y":{},"w":{},"h":{},"fixed":{}}})", c, anim_name(comp.name.str()),
                       anim_name(comp.macro.str()), comp.place.x, comp.place.y, cinfo[c].w, row_h, cinfo[c].movable ? 0 : 1));
    }
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto& net = nets[ni];
      if (net.skip) {
        continue;
      }
      std::string pins = "[";
      for (size_t k = 0; k < net.pins.size(); ++k) {
        const auto& p = net.pins[k];
        const int ox = p.comp >= 0 ? p.cx - int(fp.components[size_t(p.comp)].place.x) : p.cx;
        const int oy = p.comp >= 0 ? p.cy - int(fp.components[size_t(p.comp)].place.y) : p.cy;
        pins += std::format(R"({}[{},{},{},{}])", k ? "," : "", p.comp, ox, oy, anim_name(p.name));
      }
      pins += "]";
      anim(std::format(R"({{"e":"ndef","n":{},"name":{},"pins":{}}})", ni, anim_name(net.name), pins));
    }
  }
  void apply_site(int c, int x, int y) {
    global_site(c, x, y, true);
    auto& comp = fp.components[c];
    comp.place.x = x;
    comp.place.y = y;
    comp.place.orientation = site_orientation(c, y);
    auto& v = row_cells[y];
    v.insert(std::lower_bound(v.begin(), v.end(), x, [&](int a, int xx) { return fp.components[a].place.x < xx; }), c);
    comp_obstacles(c, true);
    attach_cell(c);
    cinfo[c].settled = true;
    cell_grid_update(c, 1);
    if (opt.access_patterns && cinfo[c].shared_tracks && !cinfo[c].reserved && reserve_cell(c)) {
      ++stat["pattern_cells_settled"];
    }
    anim_cell(c, anim_kind);
  }
  // First use of a floating cell: it takes the free site nearest to its input pose.
  void reindex(int y) {
    const auto& p = plan[y];
    for (size_t i = 0; i < p.size(); ++i) {
      plan_pos[p[i]] = int(i);
      plan_y[p[i]] = y;
    }
  }
  // Room of a cell in its row: between the nearest placed neighbours in plan order, less the widths of the cells that
  // still have to come in between. `hi` is the limit of the right edge.
  void plan_bounds(int c, int& lo, int& hi) const {
    const int y = plan_y[c];
    const auto& p = plan.at(y);
    const auto sp = row_span.at(y);
    int sum = 0;
    lo = sp.first;
    for (int i = plan_pos[c] - 1; i >= 0; --i) {
      if (cinfo[p[i]].settled) {
        lo = int(fp.components[p[i]].place.x) + cinfo[p[i]].w;
        break;
      }
      sum += cinfo[p[i]].w;
    }
    lo += sum;
    sum = 0;
    hi = sp.second;
    for (size_t i = plan_pos[c] + 1; i < p.size(); ++i) {
      if (cinfo[p[i]].settled) {
        hi = int(fp.components[p[i]].place.x);
        break;
      }
      sum += cinfo[p[i]].w;
    }
    hi -= sum;
  }
  // Cells planned between two placed neighbours of a row (-1 for a row end) that have no site yet.
  int pending_between(int y, int left, int right) const {
    const auto it = plan.find(y);
    if (it == plan.end()) {
      return 0;
    }
    return (right >= 0 ? plan_pos[right] : int(it->second.size())) - (left >= 0 ? plan_pos[left] : -1) - 1;
  }
  // Route-first, before the row plan (opt.align_two): a two-pin net whose pins are nearly in line gets them in line, so
  // that one straight wire connects them. Nearly vertical (within align_angle of the axis): one cell shifts along its row
  // so the pins share a column. Nearly horizontal: one cell moves to the other's row. Pins closer than align_short: the
  // cells go side by side. The cell with fewer pins moves, at most align_reach, and each cell moves for one net only;
  // the shortest nets go first. These are wishes: the row plan and the sites still decide.
  void align_two_pin() {
    if (!opt.prelegal || !opt.align_two || opt.joint > 0) {  // legalize while routing aligns the pins itself
      return;
    }
    const double slope = std::tan(opt.align_angle * 3.14159265358979 / 180.0);
    // Measure displacement in placement row heights.
    const int reach = int(opt.align_reach_um * row_h), close = int(opt.align_short_um * row_h);
    std::vector<int> cand;
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto& n = nets[ni];
      if (n.skip || n.clock || n.pins.size() != 2) {
        continue;
      }
      const int a = n.pins[0].comp, b = n.pins[1].comp;
      if (a < 0 || b < 0 || a == b || cinfo[a].settled || cinfo[b].settled || !cinfo[a].movable || !cinfo[b].movable) {
        continue;
      }
      cand.push_back(int(ni));
    }
    const auto pin_at = [&](const Pin& p) {  // the pin where the cell now wishes to be
      return std::pair{p.cx + cinfo[p.comp].gx - int(def_place[p.comp].x), p.cy + cinfo[p.comp].gy - int(def_place[p.comp].y)};
    };
    const auto span = [&](int ni) {
      const auto [x0, y0] = pin_at(nets[ni].pins[0]);
      const auto [x1, y1] = pin_at(nets[ni].pins[1]);
      return std::abs(x1 - x0) + std::abs(y1 - y0);
    };
    std::stable_sort(cand.begin(), cand.end(), [&](int a, int b) { return span(a) < span(b); });
    std::vector<char> done(cinfo.size(), 0);
    const int xlo = row_ys.empty() ? 0 : row_span.at(row_ys.front()).first;
    const int xhi = row_ys.empty() ? 0 : row_span.at(row_ys.front()).second;
    int64_t vert = 0, horiz = 0, side = 0;
    for (int ni : cand) {
      const auto& p0 = nets[ni].pins[0];
      const auto& p1 = nets[ni].pins[1];
      if (done[p0.comp] && done[p1.comp]) {
        continue;
      }
      // the mover: not yet used, fewer pins, then the narrower cell
      bool first_moves = !done[p0.comp]
                         && (done[p1.comp] || cinfo[p0.comp].pins.size() < cinfo[p1.comp].pins.size()
                             || (cinfo[p0.comp].pins.size() == cinfo[p1.comp].pins.size() && cinfo[p0.comp].w <= cinfo[p1.comp].w));
      const Pin& pm = first_moves ? p0 : p1;
      const Pin& po = first_moves ? p1 : p0;
      const int m = pm.comp, o = po.comp;
      const auto [mx, my] = pin_at(pm);
      const auto [ox, oy] = pin_at(po);
      const int dx = ox - mx, dy = oy - my, adx = std::abs(dx), ady = std::abs(dy);
      if (adx + ady <= close) {  // side by side, the pins facing each other
        cinfo[m].gy = cinfo[o].gy;
        cinfo[m].gx = mx < ox ? cinfo[o].gx - cinfo[m].w : cinfo[o].gx + cinfo[o].w;
        ++side;
      } else if (adx <= slope * ady && adx <= reach) {  // nearly vertical: same column
        cinfo[m].gx += dx;
        ++vert;
      } else if (ady <= slope * adx && ady <= reach) {  // nearly horizontal: same row
        cinfo[m].gy = cinfo[o].gy;
        ++horiz;
      } else {
        continue;
      }
      cinfo[m].gx = std::clamp(cinfo[m].gx, xlo, std::max(xlo, xhi - cinfo[m].w));
      done[m] = done[o] = 1;
    }
    stat["align_two_pin_nets"] = int64_t(cand.size());
    stat["align_two_pin_vertical"] = vert;
    stat["align_two_pin_horizontal"] = horiz;
    stat["align_two_pin_side"] = side;
  }
  // Route-first: where a floating cell would like to go is its input pose, and the input has clouds with several
  // times more cells than their rows hold. This moves the wishes, not the cells: tile boundaries shift from a tile
  // that is over the target fill toward a neighbour that is under it, and the wishes inside move with them, first
  // along x, then along y, a little each round (the cell shifting of FastPlace). A tile under the target counts as
  // being at the target, so two sparse tiles do not trade and only the surroundings of a cloud are compressed. The
  // row plan and the sites still decide the real places.
  void spread_targets() {
    if (!opt.prelegal || opt.spread <= 0) {
      return;
    }
    const size_t tiles = size_t(tnx) * tny;
    std::vector<double> cap(tiles, 0.0);
    for (int y : row_ys) {
      const auto sp = row_span.at(y);
      const int ty = tile_y(y + row_h / 2);
      int at = sp.first;
      const auto free_run = [&](int lo, int hi) {
        for (int tx = tile_x(lo); tx <= tile_x(hi - 1) && hi > lo; ++tx) {
          const auto [left, right] = tile_interval(tx, true);
          cap[size_t(ty) * tnx + tx] += double(row_h) * std::max(0, std::min(hi, right) - std::max(lo, left));
        }
      };
      for (int k : row_cells[y]) {
        free_run(at, std::min(sp.second, int(fp.components[k].place.x)));
        at = std::max(at, int(fp.components[k].place.x) + cinfo[k].w);
      }
      free_run(at, sp.second);
    }
    std::vector<int> cells;
    std::vector<double> px, py, area;
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (!cinfo[c].settled) {
        cells.push_back(int(c));
        px.push_back(cinfo[c].gx + cinfo[c].w / 2.0);
        py.push_back(cinfo[c].gy + row_h / 2.0);
        area.push_back(double(cinfo[c].w) * row_h);
      }
    }
    if (cells.empty()) {
      return;
    }
    const double delta = 0.25;
    const double total = std::accumulate(area.begin(), area.end(), 0.0);
    std::vector<double> fill(tiles);
    // The share of the cell area that lies above the target fill of its tile.
    const auto measure = [&] {
      std::fill(fill.begin(), fill.end(), 0.0);
      for (size_t i = 0; i < cells.size(); ++i) {
        fill[tile_of(int(px[i]), int(py[i]))] += area[i];
      }
      double over = 0;
      for (size_t k = 0; k < tiles; ++k) {
        over += std::max(0.0, fill[k] - cap[k] * opt.spread);
        // a tile with no free row length is full whatever it holds; under the target it reads as at the target
        fill[k] = cap[k] > 0 ? fill[k] / (cap[k] * opt.spread) : (fill[k] > 0 ? 8.0 : 1.0);
        fill[k] = std::max(1.0, std::min(fill[k], 8.0));
      }
      return over / total;
    };
    double first = measure(), worst = first;
    int rounds = 0;
    for (; rounds < opt.spread_rounds && worst > 0.02; ++rounds) {
      for (const bool along_x : {true, false}) {
        const int n = along_x ? tnx : tny, m = along_x ? tny : tnx;
        const auto interval = [&](int i) { return tile_interval(i, along_x); };
        std::vector<double> edge(size_t(n + 1) * m);  // new position of the boundary before tile i, per line
        for (int j = 0; j < m; ++j) {
          const auto at = [&](int i) { return along_x ? fill[size_t(j) * tnx + i] : fill[size_t(i) * tnx + j]; };
          edge[size_t(j) * (n + 1)] = interval(0).first;
          edge[size_t(j) * (n + 1) + n] = interval(n - 1).second;
          for (int i = 1; i < n; ++i) {
            const double a = at(i - 1), b = at(i);  // the boundary between tiles i-1 and i moves toward the emptier one
            const auto [left, boundary] = interval(i - 1);
            const double reach = std::min(boundary - left, interval(i).second - boundary);
            edge[size_t(j) * (n + 1) + i] = boundary + reach * (a - b) / (a + b + 2 * delta);
          }
        }
        for (size_t k = 0; k < cells.size(); ++k) {
          auto& v = along_x ? px[k] : py[k];
          const int i = along_x ? tile_x(int(v)) : tile_y(int(v));
          const int j = along_x ? tile_y(int(py[k])) : tile_x(int(px[k]));
          const double lo = edge[size_t(j) * (n + 1) + i], hi = edge[size_t(j) * (n + 1) + i + 1];
          const auto [start, end] = interval(i);
          const double want = lo + (v - start) * (hi - lo) / std::max(1, end - start);
          v = std::clamp(v + 0.5 * (want - v), double(interval(0).first), double(interval(n - 1).second));
        }
        worst = measure();
      }
    }
    double moved = 0;
    for (size_t k = 0; k < cells.size(); ++k) {
      const int c = cells[k];
      const int gx = int(std::lround(px[k] - cinfo[c].w / 2.0)), gy = int(std::lround(py[k] - row_h / 2.0));
      moved += std::abs(gx - cinfo[c].gx) + std::abs(gy - cinfo[c].gy);
      cinfo[c].gx = gx;
      cinfo[c].gy = gy;
    }
    stat["spread_rounds"] = rounds;
    stat["spread_over_permille_start"] = int64_t(first * 1000);
    stat["spread_over_permille_end"] = int64_t(worst * 1000);
    stat["spread_mean_shift_nm"] = int64_t(moved / cells.size());
  }
  static bool supply_pin(const ph::Pin& pin) {
    std::string use = pin.use;
    std::transform(use.begin(), use.end(), use.begin(), [](unsigned char ch) { return std::toupper(ch); });
    return use == "POWER" || use == "GROUND";
  }
  bool row_rail_cell(const ph::Macro& m) const { return m.klass.starts_with("CORE") && !m.virtual_proxy; }
  // Only shapes actually covered by a row rail can be left out of the cell.
  // Secondary supplies can have a short strap and a cut in the middle of a cell.
  std::vector<ph::Shape> row_rails;
  double rail_height = 0;
  // The rows put each rail in both orientations (insert_row_rails), and a multi-row cell spans several rows: its
  // shape is carried when it lies inside one of those rails at any row boundary of the cell.
  bool carried_by_row(const ph::Macro& m, const ph::Shape& sh) const {
    if (!row_rail_cell(m) || rail_height <= 0) {
      return false;
    }
    const double rows = std::round(m.height / rail_height);
    if (rows < 1 || std::abs(rows * rail_height - m.height) > 1e-6) {
      return false;
    }
    constexpr double eps = 1e-9;
    for (int k = 0; k < int(rows); ++k) {
      for (const auto& rail : row_rails) {
        if (rail.layer != sh.layer) {
          continue;
        }
        for (const bool flipped : {false, true}) {
          const double yl = k * rail_height + (flipped ? rail_height - rail.rect.yh : rail.rect.yl);
          const double yh = k * rail_height + (flipped ? rail_height - rail.rect.yl : rail.rect.yh);
          if (yl - eps <= sh.rect.yl && sh.rect.yh <= yh + eps) {
            return true;
          }
        }
      }
    }
    return false;
  }
  // The supply rails of a row, on the routed layers: where a standard cell of the library puts them, along every
  // row. They are metal of the row before any cell is in it, so a cell that floats and settles later finds the wires
  // already kept clear of them (and the power grid in the DEF carries the same metal).
  void insert_row_rails(const std::set<std::string_view>& used) {
    // Use the actual row height. Even the shortest master with supply metal on a
    // routed layer might span several rows. A frame of only tall cells still uses
    // the library's single-row rail pattern at each of their internal boundaries.
    row_rails.clear();
    rail_height = 0;
    const auto single = [&](const ph::Macro& m) { return row_rail_cell(m) && std::llround(m.height * fp.dbu) == row_h; };
    const bool has_single = std::ranges::any_of(tech.macros, [&](const auto& entry) { return used.contains(entry.first) && single(entry.second); });
    for (const auto& [name, m] : tech.macros) {
      if (!single(m) || (has_single && !used.contains(name))) {
        continue;
      }
      for (const auto& [pn, pin] : m.pins) {
        if (!supply_pin(pin)) {
          continue;
        }
        for (const auto& sh : pin.shapes) {
          if (above_pins(sh.layer) && sh.rect.xh - sh.rect.xl >= m.width * 0.99 && (sh.rect.yl <= 0 || sh.rect.yh >= m.height)) {
            row_rails.push_back(sh);
          }
        }
      }
      if (!row_rails.empty()) {
        rail_height = m.height;
        break;
      }
    }
    if (row_rails.empty()) {
      return;
    }
    for (const auto& [y, span] : row_span) {
      for (const auto& rail : row_rails) {
        const auto& r = rail.rect;
        // The rail as a cell in a North and in a flipped row has it: both edges, so the union covers either.
        for (const bool flipped : {false, true}) {
          double yl = r.yl, yh = r.yh;
          if (flipped) {
            yl = rail_height - r.yh;
            yh = rail_height - r.yl;
          }
          obstacle(rail.layer, {double(span.first), y + std::round(yl * fp.dbu), double(span.second), y + std::round(yh * fp.dbu)}, row_rail);
        }
      }
    }
    ++stat["row_rails"];
  }
  // Metal of its own above M1: such a cell cannot sit under a strap or a wire on those layers.
  bool upper_metal(int c) const {
    const auto& m = tech.macros.at(fp.components[c].macro.str());
    for (const auto& o : m.obstructions) {
      if (above_pins(o.layer)) {
        return true;
      }
    }
    for (const auto& [pn, pp] : m.pins) {
      const bool supply = supply_pin(pp);
      for (const auto& sh : pp.shapes) {
        if (above_pins(sh.layer) && !(supply && carried_by_row(m, sh))) {
          return true;
        }
      }
    }
    return false;
  }
  // Give every floating cell a row and a place in the left-to-right order of that row so that the widths between any
  // two placed cells always fit. This is fixed-order row legalization with the positions left open: a cell picks its
  // site when a net first needs it, and the cells that come later keep their room.
  std::vector<int> abacus_x;  // plan_rows: each floating cell's Abacus position in its segment (INT32_MIN: none)
  void plan_rows(bool clocks_first = false) {
    struct Row_segment {
      int lo, hi, load = 0;
      std::vector<int> cells;
    };
    plan_pos.assign(cinfo.size(), -1);
    plan_y.assign(cinfo.size(), 0);
    std::vector<int> floating;
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (!cinfo[c].settled) {
        floating.push_back(int(c));
      }
    }
    std::map<int, int> row_free;  // free length of a row, then minus what is assigned
    for (int y : row_ys) {
      int used = 0;
      for (int k : row_cells[y]) {
        used += cinfo[k].w;
      }
      row_free[y] = row_span.at(y).second - row_span.at(y).first - used;
    }
    std::vector<int> row_of(cinfo.size(), INT32_MIN);
    std::vector<std::set<int>> banned(cinfo.size());
    std::map<int, std::vector<Row_segment>> segs;
    std::vector<int> todo = floating;
    // Free row length per bin of a row. A row with room somewhere has none under a cloud of wishes, and a cell sent
    // there is spilled along the row, far from where it wanted to be. Rows are chosen by the room near the cell.
    const int bin_w = std::max(1, opt.plan_bin) * tile_w;
    std::map<int, std::vector<int>> bin_free;
    std::vector<int> bin_of(cinfo.size(), 0);
    for (int y : row_ys) {
      const auto sp = row_span.at(y);
      auto& bf = bin_free[y];
      bf.assign(size_t((sp.second - sp.first + bin_w - 1) / bin_w), 0);
      for (size_t b = 0; b < bf.size(); ++b) {
        bf[b] = std::min(bin_w, sp.second - (sp.first + int(b) * bin_w));
      }
      for (int k : row_cells[y]) {
        for (int b = std::max(0, (int(fp.components[k].place.x) - sp.first) / bin_w);
             b < int(bf.size()) && sp.first + b * bin_w < int(fp.components[k].place.x) + cinfo[k].w; ++b) {
          const int lo = std::max(sp.first + b * bin_w, int(fp.components[k].place.x));
          const int hi = std::min(sp.first + (b + 1) * bin_w, int(fp.components[k].place.x) + cinfo[k].w);
          bf[b] = std::max(0, bf[b] - std::max(0, hi - lo));
        }
      }
    }
    if (opt.plan_order == 1) {  // left to right, as a tetris legalizer does
      std::stable_sort(todo.begin(), todo.end(), [&](int a, int b) { return cinfo[a].gx < cinfo[b].gx; });
    } else if (opt.plan_order == 2) {  // the cells nearest a row first: they lose the least by taking it
      const auto off = [&](int c) {
        const int base = int(std::lower_bound(row_ys.begin(), row_ys.end(), cinfo[c].gy) - row_ys.begin());
        int d = INT32_MAX;
        for (int ri : {base - 1, base}) {
          if (ri >= 0 && ri < int(row_ys.size())) {
            d = std::min(d, std::abs(row_ys[ri] - cinfo[c].gy));
          }
        }
        return d;
      };
      std::stable_sort(todo.begin(), todo.end(), [&](int a, int b) { return off(a) < off(b); });
    }
    if (clocks_first) {
      const auto priority = [&](int c) {
        const auto& cell = cinfo[c];
        return std::pair{cell.clock_sink || !cell.movable, cell.w};
      };
      std::stable_sort(todo.begin(), todo.end(), [&](int a, int b) { return priority(a) > priority(b); });
    }
    const auto segments = [&](int y) {
      const auto& v = row_cells[y];
      const auto sp = row_span.at(y);
      std::vector<Row_segment> ss;
      int at = sp.first;
      for (size_t i = 0; i <= v.size(); ++i) {
        const int end = i < v.size() ? int(fp.components[v[i]].place.x) : sp.second;
        ss.push_back({at, end});
        if (i < v.size()) {
          at = end + cinfo[v[i]].w;
        }
      }
      return ss;
    };
    const auto by_center = [&](int a, int b) { return cinfo[a].gx + cinfo[a].w / 2 < cinfo[b].gx + cinfo[b].w / 2; };
    for (int round = 0; round < 60 && !todo.empty(); ++round) {
      std::set<int> dirty;
      for (int c : todo) {  // nearest row with room that has not refused the cell
        const int base = int(std::lower_bound(row_ys.begin(), row_ys.end(), cinfo[c].gy) - row_ys.begin());
        int pick = INT32_MIN;
        // pass 0: room in the cell's own bin; pass 1: room in it and its neighbours; pass 2: room in the row
        for (int pass = 0; pass < 3 && pick == INT32_MIN; ++pass) {
          for (int k = 0; k < int(row_ys.size()) && pick == INT32_MIN && (pass == 2 || k < 24); ++k) {
            int best = INT32_MIN;
            for (int ri : {base - 1 - k, base + k}) {
              if (ri < 0 || ri >= int(row_ys.size())) {
                continue;
              }
              const int y = row_ys[ri];
              if (row_free[y] < cinfo[c].w || banned[c].count(y) || !row_takes(c, y)
                  || (best != INT32_MIN && std::abs(y - cinfo[c].gy) >= std::abs(best - cinfo[c].gy))) {
                continue;
              }
              if (pass < 2) {
                const auto& bf = bin_free.at(y);
                const int b = std::clamp((cinfo[c].gx + cinfo[c].w / 2 - row_span.at(y).first) / bin_w, 0, int(bf.size()) - 1);
                int room = bf[b];
                if (pass == 1) {
                  room += (b > 0 ? bf[b - 1] : 0) + (b + 1 < int(bf.size()) ? bf[b + 1] : 0);
                }
                if (room < cinfo[c].w) {
                  continue;
                }
              }
              best = y;
            }
            pick = best;
          }
        }
        if (pick == INT32_MIN) {
          ++stat["plan_cells_without_row"];
          continue;
        }
        row_of[c] = pick;
        row_free[pick] -= cinfo[c].w;
        {
          auto& bf = bin_free.at(pick);
          const int b = std::clamp((cinfo[c].gx + cinfo[c].w / 2 - row_span.at(pick).first) / bin_w, 0, int(bf.size()) - 1);
          bin_of[c] = b;
          bf[b] = std::max(0, bf[b] - cinfo[c].w);
        }
        dirty.insert(pick);
      }
      todo.clear();
      std::unordered_map<int, std::vector<int>> planned;
      for (int c : floating) {
        if (dirty.contains(row_of[c])) {
          planned[row_of[c]].push_back(c);
        }
      }
      for (int y : dirty) {
        auto ss = segments(y);
        auto& mine = planned[y];
        std::sort(mine.begin(), mine.end(), by_center);
        size_t k = 0;
        for (int c : mine) {  // segment under the cell centre, never left of the previous cell's segment
          const int mid = cinfo[c].gx + cinfo[c].w / 2;
          while (k + 1 < ss.size() && mid >= ss[k].hi && (mid >= ss[k + 1].lo || ss[k + 1].lo - mid < mid - ss[k].hi)) {
            ++k;
          }
          ss[k].cells.push_back(c);
          ss[k].load += cinfo[c].w;
        }
        for (size_t i = 0; i + 1 < ss.size(); ++i) {  // spill right, keeping the order
          while (ss[i].load > ss[i].hi - ss[i].lo && !ss[i].cells.empty()) {
            const int c = ss[i].cells.back();
            ss[i].cells.pop_back();
            ss[i].load -= cinfo[c].w;
            ss[i + 1].cells.insert(ss[i + 1].cells.begin(), c);
            ss[i + 1].load += cinfo[c].w;
          }
        }
        for (size_t i = ss.size(); i-- > 0;) {  // then spill left; what is still too much leaves the row
          while (ss[i].load > ss[i].hi - ss[i].lo && !ss[i].cells.empty()) {
            const int c = ss[i].cells.front();
            ss[i].cells.erase(ss[i].cells.begin());
            ss[i].load -= cinfo[c].w;
            if (i > 0) {
              ss[i - 1].cells.push_back(c);
              ss[i - 1].load += cinfo[c].w;
            } else {
              banned[c].insert(y);
              bin_free.at(y)[bin_of[c]] = std::min(bin_w, bin_free.at(y)[bin_of[c]] + cinfo[c].w);
              row_free[y] += cinfo[c].w;
              row_of[c] = INT32_MIN;
              todo.push_back(c);
            }
          }
        }
        segs[y] = std::move(ss);
      }
    }
    // The order-preserving spill can send a clock cell across an entire block. Before clock metal
    // freezes it, compare that displacement with the free stretches on nearby rows. Only move into
    // unused capacity: the original plan stays feasible even when a narrow channel has no alternative.
    if (opt.clock_stage && !gap_width.empty()) {
      for (int y : row_ys) {
        if (!segs.contains(y)) {
          segs.emplace(y, segments(y));
        }
      }
      for (auto& [y, row] : segs) {
        for (auto& from : row) {
          std::erase_if(from.cells, [&](int c) {
            const auto& cell = cinfo[c];
            if (cell.movable && !cell.clock_sink) {
              return false;
            }
            const auto distance = [&](const Row_segment& s) { return std::max({0, s.lo - cell.gx, cell.gx + cell.w - s.hi}); };
            if (distance(from) <= bin_w) {
              return false;
            }
            int best = distance(from) + std::abs(y - cell.gy);
            Row_segment* target = nullptr;
            for (auto r = segs.lower_bound(cell.gy - best); r != segs.end() && r->first < cell.gy + best; ++r) {
              const int dy = std::abs(r->first - cell.gy);
              if (dy >= best || !row_takes(c, r->first)) {
                continue;
              }
              for (auto& to : r->second) {
                if (to.hi - to.lo - to.load >= cell.w && dy + distance(to) < best) {
                  target = &to;
                  best = dy + distance(to);
                }
              }
            }
            if (!target) {
              return false;
            }
            target->cells.insert(std::lower_bound(target->cells.begin(), target->cells.end(), c, by_center), c);
            target->load += cell.w;
            from.load -= cell.w;
            ++stat["clock_segment_moves"];
            return true;
          });
        }
      }
    }
    // Abacus in every planned segment (opt.abacus): the cells keep the plan's order and take the positions that move them
    // least (sum of squared distances to their wishes) without overlap inside the segment. settle() aims at these
    // instead of the wish itself, so a cell that settles late is not squeezed by the ones that came first.
    abacus_x.assign(cinfo.size(), INT32_MIN);
    stat["abacus_targets"] = 0;
    if (opt.abacus) {
      for (const auto& [y, ss] : segs) {
        for (const auto& sg : ss) {
          struct Cluster {
            double e = 0, q = 0, w = 0, x = 0;
            size_t first = 0;
          };
          std::vector<Cluster> cl;
          const auto place_at = [&](Cluster& k) { k.x = std::clamp(k.q / k.e, double(sg.lo), std::max(double(sg.lo), double(sg.hi) - k.w)); };
          for (size_t i = 0; i < sg.cells.size(); ++i) {
            const int c = sg.cells[i];
            Cluster k{1, double(cinfo[c].gx), double(cinfo[c].w), 0, i};
            place_at(k);
            while (!cl.empty() && cl.back().x + cl.back().w > k.x) {
              auto& b = cl.back();
              b.q += k.q - k.e * b.w;
              b.e += k.e;
              b.w += k.w;
              place_at(b);
              k = b;
              cl.pop_back();
            }
            cl.push_back(k);
          }
          for (size_t j = 0; j < cl.size(); ++j) {
            double x = cl[j].x;
            const auto end = j + 1 < cl.size() ? cl[j + 1].first : sg.cells.size();
            for (size_t i = cl[j].first; i < end; ++i) {
              abacus_x[size_t(sg.cells[i])] = int(std::lround(x));
              ++stat["abacus_targets"];
              x += cinfo[sg.cells[i]].w;
            }
          }
        }
      }
    }
    for (int y : row_ys) {
      auto& p = plan[y];
      const auto& v = row_cells[y];
      p.clear();
      const auto it = segs.find(y);
      for (size_t i = 0; i <= v.size(); ++i) {
        if (it != segs.end()) {
          p.insert(p.end(), it->second[i].cells.begin(), it->second[i].cells.end());
        }
        if (i < v.size()) {
          p.push_back(v[i]);
        }
      }
      reindex(y);
    }
    stat["plan_cells_left_out"] = std::count_if(floating.begin(), floating.end(), [&](int c) { return plan_pos[c] < 0; });
  }
  // First use of a floating cell: the site of its planned row nearest to its input pose, within the room the plan
  // leaves it, preferring a site where its pins can be reached.
  // Legalize while routing (opt.joint): the cell takes its site when the net ni first needs it, anywhere within
  // joint_rows rows and joint_reach sites of its wish (the placer's position, not an Abacus or row-plan slot). A legal
  // site (no overlap with the placed cells, its metal fits, its pins reachable) is chosen by: displacement + the half
  // perimeter of its nets (critical nets joint_crit, others joint_wl, ni times joint_this: the RC) - joint_align sites
  // when a pin lands on the column or track of a placed pin of ni (one straight wire: the router aligns the pins) + the
  // crowding and congestion of the tile + joint_access sites per pin left with fewer than two usable landings (a
  // pattern that is hard to route later). The row plan is kept in step for the repair passes.
  void plan_move(int c, int y, int x) {
    if (plan_pos[c] >= 0) {
      auto& old = plan[plan_y[c]];
      old.erase(old.begin() + plan_pos[c]);
      reindex(plan_y[c]);
    }
    auto& row = plan[y];
    const auto key = [&](int e) {
      return cinfo[e].settled ? int(fp.components[e].place.x) : (opt.abacus && abacus_x[size_t(e)] != INT32_MIN ? abacus_x[size_t(e)] : cinfo[e].gx);
    };
    // The keys of a row are not sorted: a floating cell aims where the placer left it, which may be past a placed
    // neighbour of its segment. The placed cells are in order, so the cell goes between the two that x lies between,
    // and among the floating cells planned there by their aims. plan_bounds relies on that order.
    const auto& placed = row_cells[y];
    auto next = std::lower_bound(placed.begin(), placed.end(), x, [&](int e, int xx) { return fp.components[e].place.x < xx; });
    auto prev = next;
    while (next != placed.end() && *next == c) {
      ++next;
    }
    while (prev != placed.begin() && *std::prev(prev) == c) {
      --prev;
    }
    const auto planned_here = [&](int e) { return plan_y[e] == y && plan_pos[e] >= 0 && size_t(plan_pos[e]) < row.size() && row[size_t(plan_pos[e])] == e; };
    auto first = row.begin(), last = row.end();
    if (prev != placed.begin() && planned_here(*std::prev(prev))) {
      first = row.begin() + plan_pos[*std::prev(prev)] + 1;
    }
    if (next != placed.end() && planned_here(*next)) {
      last = row.begin() + plan_pos[*next];
    }
    if (first > last) {
      first = last;
    }
    row.insert(std::lower_bound(first, last, x, [&](int e, int xx) { return key(e) < xx; }), c);
    reindex(y);
  }
  // ---------- gcell hints from the global router ----------
  // The global router's grid is a second grid here (the router's own tiles keep their uses). Route-first is bound to
  // it (opt.gcell_bind): a net is searched inside its gcells (plus its pins' gcells, widened by gcell_margin), a cell
  // takes a site in its gcell (widened by gcell_cell_margin). What fails that way is reported per gcell by kind.
  std::shared_ptr<const livehd::gcell::Hints> hints;
  std::optional<livehd::gcell::Route_ledger> route_ledger;
  std::vector<int> global_cell_tile, global_sites, global_pins;
  bool release_dr_sites = false;
  std::unordered_map<int, std::set<int>> denied_edges;  // capacity conflicts observed by this net
  // With live global reservations the repair passes must negotiate capacity too.
  bool by_plan = false;  // nets moved in the plan route again: they keep to their new tracks
  bool ledger_binds() const { return by_plan || (!in_parts && !over_plan && (!leftovers || (opt.gcell_bind && !opt.recovery_only))); }

  // After a late cell move, ask the global ledger for a short extension of the guide.
  // Only the final wire commits capacity. A search probe must not move other nets.
  bool extend_pin_guide(int net, int source, int pin, std::vector<int>& extra) {
    livehd::gcell::Route_ledger::Journal journal;
    if (!route_ledger->attach(net, source, pin, journal)) {
      route_ledger->restore(journal);
      return false;
    }
    for (int edge : route_ledger->path(net)) {
      extra.push_back(edge / 2);
      extra.push_back(edge / 2 + (edge % 2 ? hints->cols : 1));
    }
    route_ledger->restore(journal);
    return true;
  }
  bool capacity_crossings(int net, const std::set<int>& denied, int from, int to, bool vertical) const {
    for (; from < to; from += vertical ? hints->cols : 1) {
      const int edge = 2 * from + vertical;
      if (!route_ledger->can_cross(net, edge, !denied.contains(edge))) {
        return false;
      }
    }
    return true;
  }
  bool capacity_wire(int net, const std::set<int>& denied, int layer, int across, int lo, int hi) const {
    return L[layer].horiz ? capacity_crossings(net, denied, hint_tile(lo, across), hint_tile(hi, across), false)
                          : capacity_crossings(net, denied, hint_tile(across, lo), hint_tile(across, hi), true);
  }
  void charge_global_cell(int c, int tile, int direction) {
    global_sites[tile] += direction * ((cinfo[c].w + site - 1) / site);
    global_pins[tile] += direction * int(cinfo[c].pins.size());
  }
  bool fits_global_site(int c, int tile, int limit) const {
    return global_sites[tile] + (cinfo[c].w + site - 1) / site <= limit && global_pins[tile] + int(cinfo[c].pins.size()) <= limit;
  }
  bool global_site(int c, int x, int y, bool commit) {
    if (global_cell_tile.empty() || global_cell_tile[c] < 0) {
      return true;
    }
    const int next = hint_tile(x + cinfo[c].w / 2, y + row_h / 2), prior = global_cell_tile[c];
    if (next == prior) {
      return true;
    }
    const int limit = release_dr_sites ? hints->dr_site_capacity[next] : hints->site_capacity[next];
    if (!commit && !fits_global_site(c, next, limit)) {
      return false;
    }
    if (commit) {
      if (release_dr_sites && limit > hints->site_capacity[next] && !fits_global_site(c, next, hints->site_capacity[next])) {
        ++stat["gcell_reserve_transfers"];
      }
      charge_global_cell(c, prior, -1);
      charge_global_cell(c, next, 1);
      global_cell_tile[c] = next;
    }
    return true;
  }
  bool extend_cell_guide(int c, int ni, int x, int y) {
    const int prior = global_cell_tile[c], next = hint_tile(x + cinfo[c].w / 2, y + row_h / 2);
    if (next == prior) {
      return true;
    }
    livehd::gcell::Route_ledger::Journal changes;
    for (const auto& [net, pin] : cinfo[c].pins) {
      if (nets[net].skip || nets[net].clock) {
        continue;
      }
      if (!route_ledger->attach(net, prior, next, changes)) {
        route_ledger->restore(changes);
        gcell_fails.push_back({next, "cell_request_rejected", nets[ni].name});
        return false;
      }
    }
    if (txn) {
      txn->global_routes.insert(txn->global_routes.end(), std::make_move_iterator(changes.begin()), std::make_move_iterator(changes.end()));
    }
    ++stat["gcell_cell_requests_accepted"];
    return true;
  }
  std::vector<const livehd::gcell::Hints::Net*> net_hint;  // per net, or null
  std::vector<int> cell_hint;                              // per component: its gcell, or -1
  std::vector<char> hint_mask;
  std::vector<int> hint_set;
  bool hint_on = false;
  int hint_tile(int x, int y) const { return hints->gcell_of(x, y); }
  bool hint_binding() const { return hints && opt.gcell_bind && !leftovers && !opt.recovery_only; }
  bool frame_hints = false;  // the caller passed hints with the frame
  livehd::gcell::Route_ledger::Path routed_gcell_edges(int ni) const {
    livehd::gcell::Route_ledger::Path path;
    const auto crossing = [&](int x0, int y0, int x1, int y1) {
      int a = hint_tile(x0, y0), b = hint_tile(x1, y1);
      if (b < a) {
        std::swap(a, b);
      }
      const bool vertical = y0 != y1;
      for (; a < b; a += vertical ? hints->cols : 1) {
        path.push_back(2 * a + vertical);
      }
    };
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(ni, l)) {
        const int at = L[l].tc[t];
        for (const auto& segment : L[l].tr[t].s) {
          if (segment.net != ni) {
            continue;
          }
          if (L[l].horiz) {
            crossing(segment.lo, at, segment.hi, at);
          } else {
            crossing(at, segment.lo, at, segment.hi);
          }
        }
      }
    }
    for (const auto& bar : nets[ni].bars) {
      // A pin jog runs perpendicular to the preferred direction, along the long axis of its rectangle.
      if (bar.xh - bar.xl >= bar.yh - bar.yl) {
        crossing(bar.xl, (bar.yl + bar.yh) / 2, bar.xh, (bar.yl + bar.yh) / 2);
      } else {
        crossing((bar.xl + bar.xh) / 2, bar.yl, (bar.xl + bar.xh) / 2, bar.yh);
      }
    }
    // The bridge from a terminal to the adjacent track is not part of either track's intervals.
    if (auto it = port_bridges.find(ni); it != port_bridges.end()) {
      for (size_t i : it->second) {
        const auto& j = jogs[i];
        const auto& ly = L[j.l];
        const int lo = std::min(j.from, ly.tc[j.ta]) - ly.w / 2;
        const int hi = std::max(j.from, ly.tc[j.ta]) + ly.w / 2;
        if (ly.horiz) {
          crossing(j.at, lo, j.at, hi);
        } else {
          crossing(lo, j.at, hi, j.at);
        }
      }
    }
    return path;
  }
  void hints_load() {
    if (!hints && !opt.gcell_hints.empty()) {
      std::ifstream f(opt.gcell_hints);
      if (!f) {
        throw std::runtime_error("cannot open gcell hints: " + opt.gcell_hints);
      }
      hints = std::make_shared<const livehd::gcell::Hints>(livehd::gcell::read_hints(f));
    }
  }
  void hints_bind() {
    hints_load();
    if (!hints || hints->empty()) {
      if (opt.gcell_repair) {
        throw std::invalid_argument("gcell repair requires a global route grid");
      }
      hints.reset();
      return;
    }
    if (opt.gcell_repair) {
      if (hints->edge_capacity.empty()) {
        throw std::invalid_argument("gcell repair needs global edge capacities");
      }
      std::vector<livehd::gcell::Route_ledger::Path> paths(nets.size());
      for (size_t ni = 0; ni < nets.size(); ++ni) {
        const auto it = hints->nets.find(nets[ni].name);
        if (it == hints->nets.end()) {
          continue;
        }
        const auto& edges = it->second.edges;
        for (size_t i = 1; i < edges.size(); i += 2) {
          const int a = edges[i - 1], b = edges[i];
          paths[ni].push_back(2 * std::min(a, b) + (a / hints->cols != b / hints->cols));
        }
      }
      route_ledger.emplace(hints->cols, hints->rows, hints->edge_capacity, std::move(paths));
      for (auto& layer : L) {
        const auto offsets = [&](const std::vector<int>& coords, bool along_x, std::vector<int>& out, int extension = 0) {
          out.resize(coords.size());
          std::ranges::transform(coords, out.begin(),
                                 [&](int64_t c) { return along_x ? hints->gcell_of(c + extension, hints->y0) : hints->gcell_of(hints->x0, c + extension); });
        };
        offsets(layer.tc, !layer.horiz, layer.track_gcell);
        offsets(layer.stops, layer.horiz, layer.stop_gcell);
        offsets(layer.stops, layer.horiz, layer.stop_gcell_lo, -layer.ext);
        offsets(layer.stops, layer.horiz, layer.stop_gcell_hi, layer.ext);
      }
      if (hints->site_capacity.size() != size_t(hints->cols) * hints->rows) {
        throw std::invalid_argument("gcell repair needs placeable-site capacities");
      }
      // Signal routing can borrow empty halo sites. Neither a placement-only replay nor a
      // caller imposing a hard clearance (clock siting) gets this extra supply.
      release_dr_sites = !opt.legalize_only && !opt.clock_stage && !opt.macro_halo_x && !opt.macro_halo_y && !hints->dr_site_capacity.empty();
      if (release_dr_sites) {
        if (hints->dr_site_capacity.size() != hints->site_capacity.size()) {
          throw std::invalid_argument("DR site capacities do not match the gcell grid");
        }
        for (size_t t = 0; t < hints->site_capacity.size(); ++t) {
          if (hints->dr_site_capacity[t] < hints->site_capacity[t]) {
            throw std::invalid_argument("DR site capacity is smaller than global site capacity");
          }
          if (hints->dr_site_capacity[t] > hints->site_capacity[t]) {
            ++stat["gcell_reserve_tiles"];
            stat["gcell_reserve_sites"] += hints->dr_site_capacity[t] - hints->site_capacity[t];
          }
        }
      }
      global_sites.assign(hints->site_capacity.size(), 0);
      global_pins.assign(global_sites.size(), 0);
      global_cell_tile.assign(cinfo.size(), -1);
      for (size_t c = 0; c < cinfo.size(); ++c) {
        if (!cinfo[c].movable) {
          continue;
        }
        const auto it = hints->cells.find(fp.components[c].name.str());
        if (it == hints->cells.end()) {
          continue;
        }
        if (it->second < 0 || size_t(it->second) >= global_sites.size()) {
          throw std::invalid_argument("cell reservation lies outside the gcell grid");
        }
        global_cell_tile[c] = it->second;
        charge_global_cell(c, it->second, 1);
      }
    }
    net_hint.assign(nets.size(), nullptr);
    cell_hint.assign(cinfo.size(), -1);
    hint_mask.assign(size_t(hints->cols) * size_t(hints->rows), 0);
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      if (nets[ni].skip || nets[ni].clock) {
        continue;
      }
      nets[ni].reset_last = hints->reset_nets.contains(nets[ni].name);
      const auto it = hints->nets.find(nets[ni].name);
      if (it != hints->nets.end() && it->second.pins == nets[ni].pins.size()) {
        net_hint[ni] = &it->second;
        ++stat["gcell_nets_hinted"];
      } else {
        ++stat[it == hints->nets.end() ? "gcell_nets_unhinted" : "gcell_nets_pin_mismatch"];
      }
    }
    for (size_t c = 0; c < cinfo.size(); ++c) {
      const auto it = hints->cells.find(fp.components[c].name.str());
      if (it == hints->cells.end()) {
        continue;
      }
      cell_hint[c] = it->second;
      // the hint was made from the cell's position at the global route: count the cells whose wish has left it
      if (cinfo[c].movable && !cinfo[c].settled) {
        stat["gcell_cells_hinted"] += 1;
        stat["gcell_cells_wish_moved"] += hint_tile(cinfo[c].gx + cinfo[c].w / 2, cinfo[c].gy + row_h / 2) != it->second;
      }
    }
  }
  void hint_mask_clear() {
    for (int i : hint_set) {
      hint_mask[size_t(i)] = 0;
    }
    hint_set.clear();
  }
  void hint_mask_add(int g, int margin) {
    const int c0 = g % hints->cols, r0 = g / hints->cols;
    for (int r = std::max(0, r0 - margin); r <= std::min(hints->rows - 1, r0 + margin); ++r) {
      for (int c = std::max(0, c0 - margin); c <= std::min(hints->cols - 1, c0 + margin); ++c) {
        const int t = r * hints->cols + c;
        if (!hint_mask[size_t(t)]) {
          hint_mask[size_t(t)] = 1;
          hint_set.push_back(t);
        }
      }
    }
  }
  // opt.guide_heur: guide_dist over the gcells of the mask, the shortest walk (gcell centre to centre, inside the mask)
  // to the gcell of (ax, ay), less one gcell width and height for the parts of the two end gcells a path need not
  // cross. A gcell the walk does not reach gets 0 (no guidance). False when (ax, ay) is outside the mask.
  bool guide_build(int ax, int ay) {
    const int cols = hints->cols, rows = hints->rows;
    const auto tw = float(hints->tile_w), th = float(hints->tile_h);
    if (guide_dist.size() != hint_mask.size()) {
      guide_dist.assign(hint_mask.size(), 0.0f);
    }
    const int a = hint_tile(ax, ay);
    if (!hint_mask[size_t(a)]) {
      return false;
    }
    for (const int g : hint_set) {
      guide_dist[size_t(g)] = std::numeric_limits<float>::infinity();
    }
    using Item = std::pair<float, int>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> q;
    guide_dist[size_t(a)] = 0;
    q.emplace(0.0f, a);
    while (!q.empty()) {
      const auto [d, u] = q.top();
      q.pop();
      if (d > guide_dist[size_t(u)]) {
        continue;
      }
      const int c = u % cols, r = u / cols;
      const std::array<std::array<int, 3>, 4> next{
          {{c - 1, r, 0}, {c + 1, r, 0}, {c, r - 1, 1}, {c, r + 1, 1}}
      };
      for (const auto& [c2, r2, vert] : next) {
        if (c2 < 0 || c2 >= cols || r2 < 0 || r2 >= rows) {
          continue;
        }
        const int v = r2 * cols + c2;
        if (!hint_mask[size_t(v)]) {
          continue;
        }
        const float d2 = d + (vert ? th : tw);
        if (d2 < guide_dist[size_t(v)]) {
          guide_dist[size_t(v)] = d2;
          q.emplace(d2, v);
        }
      }
    }
    for (const int g : hint_set) {
      auto& d = guide_dist[size_t(g)];
      d = std::isfinite(d) ? std::max(0.0f, d - (tw + th)) : 0.0f;
    }
    return true;
  }
  // The failures route-first left, per gcell and kind, for the next global-route round (opt.gcell_report).
  struct Gcell_fail {
    int gcell;
    std::string kind, net;
  };
  std::vector<Gcell_fail> gcell_fails;
  bool gcell_snapshot_done = false;
  void gcell_snapshot() {
    if (gcell_snapshot_done || !hints) {
      return;
    }
    gcell_snapshot_done = true;
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto& net = nets[ni];
      if (net.skip || net.routed || net.clock) {
        continue;
      }
      const auto& why = net.fail_why;
      std::string kind = why == "no-site"                                                                                          ? "no_site"
                         : (why == "no-candidates" || why == "source-blocked" || why == "pocket-blocked" || why == "root-blocked") ? "blocked_pin"
                         : why == "no-path"                                                                                        ? "no_path"
                         : why == "budget"                                                                                         ? "budget"
                         : why == "detour"                                                                                         ? "detour"
                         : why.empty()                                                                                             ? "unattempted"
                                                                                                                                   : "other";
      int g = -1;
      if (kind == "no_site" && net.fail_cell >= 0) {
        g = cell_hint[size_t(net.fail_cell)] >= 0 ? cell_hint[size_t(net.fail_cell)] : hint_tile(cinfo[net.fail_cell].gx, cinfo[net.fail_cell].gy);
      } else if (net.fail_pin >= 0 && net.fail_pin < int(net.pins.size())) {
        g = hint_tile(net.pins[size_t(net.fail_pin)].cx, net.pins[size_t(net.fail_pin)].cy);
      }
      gcell_fails.push_back({g, kind, net.name});
      ++stat["gcell_fail_" + kind];
    }
  }
  // Measurements of the routed result, stats only: routed track wire over the
  // pins' half perimeter (q_wire_nm / q_bbox_nm, signal nets), the wire of nets wider or taller than two gcells per
  // layer (q_long_*), and with gcell hints the nets with a pin whose cell's centre (q_nets_cell_outside_tree) or whose
  // own position (q_nets_pin_outside_tree) is in a gcell its global route does not cross, of q_nets_tree_checked.
  void quality_stats() {
    // A verification repair can run the router again. These describe the current route only.
    std::erase_if(stat, [](const auto& item) { return item.first.starts_with("q_"); });
    std::vector<int64_t> wl(nets.size() * L.size());
    for (size_t l = 0; l < L.size(); ++l) {
      for (const auto& tk : L[l].tr) {
        for (const auto& s : tk.s) {
          if (s.net >= 0 && size_t(s.net) < nets.size()) {
            wl[size_t(s.net) * L.size() + l] += s.hi - s.lo;
          }
        }
      }
    }
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto& net = nets[ni];
      if (net.skip || net.clock || !net.routed || net.pins.size() < 2) {
        continue;
      }
      int xl = INT32_MAX, xh = INT32_MIN, yl = INT32_MAX, yh = INT32_MIN;
      for (const auto& p : net.pins) {
        xl = std::min(xl, p.cx);
        xh = std::max(xh, p.cx);
        yl = std::min(yl, p.cy);
        yh = std::max(yh, p.cy);
      }
      int64_t wire = 0;
      for (size_t l = 0; l < L.size(); ++l) {
        wire += wl[ni * L.size() + l];
      }
      stat["q_nets"] += 1;
      stat["q_wire_nm"] += wire;
      stat["q_bbox_nm"] += int64_t(xh - xl) + (yh - yl);
      {  // routed over reference per net (B3): the larger of its box and its guide length (global route tree edges)
        int64_t guide = 0;
        if (hints && net_hint.size() == nets.size() && net_hint[ni]) {
          const auto& T = net_hint[ni]->edges;
          for (size_t e = 0; e + 1 < T.size(); e += 2) {
            guide += std::abs(T[e] % hints->cols - T[e + 1] % hints->cols) * hints->tile_w
                     + std::abs(T[e] / hints->cols - T[e + 1] / hints->cols) * hints->tile_h;
          }
        }
        const int64_t ref = std::max<int64_t>({int64_t(xh - xl) + (yh - yl), guide, 1});
        const double ratio = double(wire) / double(ref);
        if (ref >= 20 * int64_t(fp.dbu)) {  // nets of 20 um or more: a short net's ratio is its pin access
          auto& worst = stat["q_detour_net_max_x1000"];
          if (int64_t(ratio * 1000) > worst) {
            worst = int64_t(ratio * 1000);
            stat["q_detour_net_max_ref_nm"] = ref * 1000 / std::max<int64_t>(1, fp.dbu);
          }
          stat["q_detour_nets_over_2"] += ratio > 2;
          stat["q_detour_nets_over_3"] += ratio > 3;
        }
      }
      if (hints && (int64_t(xh - xl) > 2 * hints->tile_w || int64_t(yh - yl) > 2 * hints->tile_h)) {
        stat["q_long_nets"] += 1;
        stat["q_long_wire_nm"] += wire;
        for (size_t l = 0; l < L.size(); ++l) {
          stat["q_long_" + L[l].name + "_nm"] += wl[ni * L.size() + l];
        }
      }
    }
    if (!hints || net_hint.size() != nets.size()) {
      return;
    }
    if (release_dr_sites) {
      int64_t used = 0;
      for (size_t t = 0; t < global_sites.size(); ++t) {
        used += std::clamp(global_sites[t] - hints->site_capacity[t], 0, hints->dr_site_capacity[t] - hints->site_capacity[t]);
      }
      stat["q_gcell_reserve_sites_used"] = used;
    }
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto* h = net_hint[ni];
      if (!h || h->kind != livehd::gcell::Hints::routed || h->gcells.empty() || nets[ni].skip || nets[ni].clock) {
        continue;
      }
      bool cell_out = false, pin_out = false;
      for (const auto& p : nets[ni].pins) {
        if (p.comp < 0) {
          continue;
        }
        const auto& pl = fp.components[size_t(p.comp)].place;
        const int gc = hint_tile(int(pl.x) + cinfo[size_t(p.comp)].w / 2, int(pl.y) + row_h / 2);
        cell_out = cell_out || !std::binary_search(h->gcells.begin(), h->gcells.end(), gc);
        pin_out = pin_out || !std::binary_search(h->gcells.begin(), h->gcells.end(), hint_tile(p.cx, p.cy));
      }
      stat["q_nets_tree_checked"] += 1;
      stat["q_nets_cell_outside_tree"] += cell_out;
      stat["q_nets_pin_outside_tree"] += pin_out;
    }
  }
  void gcell_report_write() {
    if (opt.gcell_report.empty() || !hints) {
      return;
    }
    gcell_snapshot();
    std::map<std::pair<int, std::string>, std::vector<std::string>> rows;
    for (const auto& f : gcell_fails) {
      rows[{f.gcell, f.kind}].push_back(f.net);
    }
    std::ofstream out(opt.gcell_report);
    out << "#grid " << hints->x0 << ' ' << hints->y0 << ' ' << hints->tile_w << ' ' << hints->tile_h << ' ' << hints->cols << ' ' << hints->rows << '\n';
    out << "col\trow\tgcell\tkind\tcount\tgr_util_h\tgr_util_v\tnets\n";
    for (const auto& [key, names] : rows) {
      const auto& [g, kind] = key;
      out << (g >= 0 ? g % hints->cols : -1) << '\t' << (g >= 0 ? g / hints->cols : -1) << '\t' << g << '\t' << kind << '\t' << names.size() << '\t'
          << (g >= 0 && size_t(g) < hints->util_h.size() ? hints->util_h[size_t(g)] : 0) << '\t'
          << (g >= 0 && size_t(g) < hints->util_v.size() ? hints->util_v[size_t(g)] : 0) << '\t';
      for (size_t i = 0; i < names.size(); ++i) {
        out << (i ? "," : "") << names[i];
      }
      out << '\n';
    }
  }
  // Room per router tile for legalize while routing: row length, the widths of the placed cells, and the widths of
  // the floating cells that wish to be there. A site whose tile is short of room for the cells still waiting pays
  // joint_room per unit of the shortfall (no row plan reserves their room any more).
  std::vector<int64_t> room_cap, room_used, room_wait;
  void room_init() {
    const size_t n = size_t(tnx) * size_t(tny);
    room_cap.assign(n, 0);
    room_used.assign(n, 0);
    room_wait.assign(n, 0);
    for (int y : row_ys) {
      const auto sp = row_span.at(y);
      for (int tx = tile_x(sp.first); tx <= tile_x(sp.second - 1); ++tx) {
        const auto [lo, hi] = tile_interval(tx, true);
        room_cap[size_t(tile_y(y)) * tnx + tx] += std::max(0, std::min(sp.second, hi) - std::max(sp.first, lo));
      }
    }
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (cinfo[c].settled) {
        room_used[size_t(tile_of(int(fp.components[c].place.x), int(fp.components[c].place.y)))] += cinfo[c].w;
      } else if (cinfo[c].movable) {
        room_wait[size_t(tile_of(cinfo[c].gx, cinfo[c].gy))] += cinfo[c].w;
      }
    }
  }
  // Visit legal origins on the given site's lattice in increasing x. A candidate may abut
  // either neighbour. Skip occupied intervals in one walk of the sorted row.
  template <typename Visit>
  void visit_free_sites(int y, int64_t lo, int64_t hi, int width, int origin, Visit visit) {
    const auto& occupied = row_cells[y];
    const auto cell_x = [&](int cell) { return fp.components[cell].place.x; };
    auto right = std::ranges::lower_bound(occupied, lo, {}, cell_x);
    int64_t left = lo;
    if (right != occupied.begin()) {
      const int prev = *std::prev(right);
      left = std::max(left, cell_x(prev) + cinfo[prev].w);
    }
    while (left <= hi) {
      const int64_t last = right == occupied.end() ? hi : std::min(hi, cell_x(*right) - width);
      const int64_t first = left + ((origin - left) % site + site) % site;
      for (int64_t x = first; x <= last; x += site) {
        visit(int(x));
      }
      if (right == occupied.end() || cell_x(*right) > hi + width) {
        break;
      }
      left = std::max(left, cell_x(*right) + cinfo[*right].w);
      ++right;
    }
  }
  bool settle_joint(int c, int ni, bool escape = false) {
    if (room_cap.empty()) {
      room_init();
    }
    auto& comp = fp.components[c];
    const auto keep = comp.place;
    const int w = cinfo[c].w, gx = cinfo[c].gx, gy = cinfo[c].gy;
    struct Term {
      int64_t xl, xh, yl, yh;
      double w;
      int ox, oy;  // pin offset from the cell origin
    };
    std::vector<Term> terms;
    for (const auto& [n2, pi] : cinfo[c].pins) {
      const auto& nn = nets[n2];
      if (nn.pins.size() < 2 || nn.pins.size() > 64) {
        continue;  // a huge net (a reset, an enable) does not care where one of its sinks sits
      }
      Term t{INT64_MAX, INT64_MIN, INT64_MAX, INT64_MIN, nn.slack <= anchor_slack ? opt.joint_crit : opt.joint_wl, 0, 0};
      for (const auto& q : nn.pins) {
        if (q.comp == c) {
          continue;
        }
        t.xl = std::min<int64_t>(t.xl, q.cx);
        t.xh = std::max<int64_t>(t.xh, q.cx);
        t.yl = std::min<int64_t>(t.yl, q.cy);
        t.yh = std::max<int64_t>(t.yh, q.cy);
      }
      if (n2 == ni) {
        t.w = std::max(t.w, 1.0) * opt.joint_this;
      }
      if (t.xl > t.xh || t.w <= 0) {
        continue;
      }
      t.ox = nn.pins[pi].cx - int(keep.x);
      t.oy = nn.pins[pi].cy - int(keep.y);
      terms.push_back(t);
    }
    // straight connections: the cell's pins on ni against the placed pins of ni
    std::vector<std::pair<int, int>> mine, anchors;
    if (ni >= 0 && opt.joint_align > 0) {
      for (const auto& q : nets[ni].pins) {
        if (q.comp == c) {
          mine.push_back({q.cx - int(keep.x), q.cy - int(keep.y)});
        } else if (q.comp < 0 || cinfo[q.comp].settled) {
          anchors.push_back({q.cx, q.cy});
        }
      }
    }
    int tol_x = site / 2, tol_y = row_h / 8;
    for (const auto& ly : L) {
      (ly.horiz ? tol_y : tol_x) = std::min(ly.horiz ? tol_y : tol_x, ly.pitch / 2);
    }
    const double align = opt.joint_align * site;
    const int home = tile_of(gx, gy);
    auto tile_penalty = site_tile_penalties();
    const auto cost = [&](int x, int y) {
      const int tile = tile_of(x, y);
      double s = double(std::abs(x - gx) + std::abs(y - gy)) + tile_penalty(tile);
      // Prefer nearby ordinary sites when the source still has room. A crowded source
      // or a failed first search can use the physical reserve at no displacement premium.
      if (release_dr_sites && !escape && global_cell_tile[c] >= 0) {
        const int from = global_cell_tile[c], to = hint_tile(x + w / 2, y + row_h / 2);
        if (from != to && hints->dr_site_capacity[to] > hints->site_capacity[to] && !fits_global_site(c, to, hints->site_capacity[to])
            && std::max(global_sites[from], global_pins[from]) < hints->site_capacity[from]) {
          s += std::min(hints->tile_w, hints->tile_h);
        }
      }
      // after taking the site: the cells placed here, those still waiting here (this one leaves its home tile's list)
      const int64_t short_of = room_used[tile] + w + room_wait[tile] - (int(tile) == home ? w : 0) - room_cap[tile];
      if (short_of > 0) {
        s += opt.joint_room * double(std::min<int64_t>(short_of, w));
      }
      for (const auto& t : terms) {
        const int64_t px = x + t.ox, py = y + t.oy;
        s += t.w * double(std::max(t.xh, px) - std::min(t.xl, px) + std::max(t.yh, py) - std::min(t.yl, py));
      }
      bool straight = false;
      for (const auto& [ox, oy] : mine) {
        for (const auto& [ax, ay] : anchors) {
          straight = straight || std::abs(x + ox - ax) <= tol_x || std::abs(y + oy - ay) <= tol_y;
        }
      }
      return straight ? s - align : s;
    };
    const auto access_penalty = [&] {  // pins left with fewer than two usable landings at the trial site
      if (opt.joint_access <= 0) {
        return 0.0;
      }
      double pen = 0;
      for (const auto& [n2, pi] : cinfo[c].pins) {
        const auto& src = nets[n2].pins[pi];
        if (src.comp != c || src.lef.empty()) {
          continue;
        }
        Pin tmp = src;
        pin_access(tmp, tmp.lef);
        int usable = 0;
        for (const auto& cd : tmp.cands) {
          usable += cand_usable(n2, cd);
          if (usable >= 2) {
            break;
          }
        }
        pen += double(std::max(0, 2 - usable));
      }
      return pen * opt.joint_access * site;
    };
    const auto tried
        = [&](int x, int y) { return std::find(cinfo[c].joint_tried.begin(), cinfo[c].joint_tried.end(), std::pair{x, y}) != cinfo[c].joint_tried.end(); };
    const int bound_gcell = hint_binding() && size_t(c) < cell_hint.size() ? cell_hint[size_t(c)] : -1;
    // The hint binds the cell centre. At the outer columns gcell_of clamps, so the row
    // span, rather than the grid edge, bounds sites on that side.
    int64_t hint_lo = INT32_MIN, hint_hi = INT32_MAX;
    const int margin = opt.gcell_cell_margin + int(escape);
    if (bound_gcell >= 0) {
      const int64_t col = bound_gcell % hints->cols;
      if (margin < 0) {
        return false;
      }
      if (col > margin) {
        hint_lo = hints->x0 + (col - margin) * hints->tile_w - w / 2;
      }
      if (col + margin + 1 < hints->cols) {
        hint_hi = hints->x0 + (col + margin + 1) * hints->tile_w - w / 2 - 1;
      }
    }
    const auto r0 = std::lower_bound(row_ys.begin(), row_ys.end(), gy - row_h / 2) - row_ys.begin();
    for (int widen = 1; widen <= 256; widen *= 4) {  // the radius grows until the cell has a legal site
      const int64_t reach = int64_t(opt.joint_reach) * widen, rows = int64_t(std::max(1, opt.joint_rows)) * widen;
      std::vector<std::tuple<double, int, int>> cands;  // cheap cost (a lower bound of the full one), x, y
      for (auto ri = std::max<int64_t>(0, r0 - rows); ri <= std::min<int64_t>(int64_t(row_ys.size()) - 1, r0 + rows); ++ri) {
        const int y = row_ys[size_t(ri)];
        if (bound_gcell >= 0 && std::abs(hint_tile(gx, y + row_h / 2) / hints->cols - bound_gcell / hints->cols) > margin) {
          continue;
        }
        if (!row_takes(c, y)) {
          continue;
        }
        const auto sp = row_span.at(y);
        const int xw = sp.first + std::clamp((gx - sp.first + site / 2) / site * site, 0, std::max(0, sp.second - w - sp.first));
        const int64_t lo = std::max({int64_t(sp.first), xw - reach * site, hint_lo});
        const int64_t hi = std::min({int64_t(sp.second) - w, xw + reach * site, hint_hi});
        if (lo > hi) {
          continue;
        }
        visit_free_sites(y, lo, hi, w, xw, [&](int x) {
          if (!tried(x, y)) {
            cands.emplace_back(cost(x, y), x, y);
          }
        });
      }
      std::sort(cands.begin(), cands.end());
      double best = std::numeric_limits<double>::infinity();
      int bx = INT32_MIN, by = 0, checked = 0;
      for (const auto& [lb, x, y] : cands) {
        if (lb >= best || checked >= 24) {
          break;  // the access penalty only adds: no later candidate can win
        }
        comp.place.x = x;
        comp.place.y = y;
        comp.place.orientation = site_orientation(c, y);
        if (!comp_obstacles(c, false) || !pins_reachable_basic(c)) {
          continue;
        }
        ++checked;
        const double full = lb + access_penalty();
        if (full < best) {
          best = full;
          bx = x;
          by = y;
        }
      }
      comp.place = keep;
      if (bx == INT32_MIN) {
        continue;
      }
      if (escape && !extend_cell_guide(c, ni, bx, by)) {
        continue;
      }
      plan_move(c, by, bx);
      room_wait[size_t(home)] -= w;
      room_used[size_t(tile_of(bx, by))] += w;
      anim_net = ni;
      apply_site(c, bx, by);
      anim_net = -1;
      cinfo[c].x0 = bx;
      cinfo[c].y0 = by;
      cinfo[c].settled_by = ni;
      stat["joint_settles"] += 1;
      stat["joint_widened"] += widen > 1;
      stat["joint_off_row"] += std::abs(by - gy) >= row_h;
      stat["joint_off_aim_nm"] += std::abs(bx - gx) + std::abs(by - gy);
      count_settled(c, bx, by);
      return true;
    }
    return false;
  }
  // If no nearby row gap can hold a cell, slide cells apart along one row to open a gap. With rip_ok, cells with routed nets may
  // slide and the repair transaction routes those nets again. Otherwise move only cells none of
  // whose nets has a wire. Never: cells that may not move, clocked cells, cells on a clock net or on `ni`'s connected
  // part. Rows within four times joint_rows of the aim and openings within eight times joint_reach sites of it, the
  // window widening fourfold until one is found; at most `max_moves` cells slide; the opening that moves the cells
  // least (plus its distance from the aim) wins.
  struct Opening {
    int64_t cost = INT64_MAX;
    int x = 0, y = 0;
    std::vector<std::pair<int, int>> moves;  // cell, new x
  };
  Opening find_opening(int c, int ni, bool rip_ok, size_t max_moves) {
    auto& comp = fp.components[c];
    const int w = cinfo[c].w, gx = cinfo[c].gx, gy = cinfo[c].gy;
    Opening best;
    if (!cinfo[c].movable || cinfo[c].settled || row_ys.empty()) {
      return best;
    }
    const auto slides = [&](int k) {
      if (!cinfo[k].movable || !cinfo[k].settled || pinned.count(k) || cinfo[k].clock_sink || cinfo[k].fixed_wire || gap_width.contains(k) || off_rows(k)) {
        return false;
      }
      for (const auto& [n2, pi] : cinfo[k].pins) {
        if (nets[n2].clock || (!rip_ok && (n2 == ni || nets[n2].routed || nets[n2].pins[pi].conn))) {
          return false;
        }
      }
      return true;
    };
    // cells still without a site planned between two neighbours, the cell itself not counted
    const auto pending = [&](int y, int left, int right) {
      int n = pending_between(y, left, right);
      if (plan_pos[c] >= 0 && plan_y[c] == y && (left < 0 || plan_pos[left] < plan_pos[c]) && (right < 0 || plan_pos[c] < plan_pos[right])) {
        --n;
      }
      return n;
    };
    const int r0 = int(std::lower_bound(row_ys.begin(), row_ys.end(), gy - row_h / 2) - row_ys.begin());
    // The window widens fourfold until an opening is found (cells that may not slide, a clock tree's flops and buffers,
    // can wall a region in), up to the whole core.
    for (int widen = 1; widen <= 256 && best.cost == INT64_MAX; widen *= 4) {
      const int rows = 4 * std::max(1, opt.joint_rows) * widen, reach = 8 * std::max(1, opt.joint_reach) * widen;
      for (int ri = std::max(0, r0 - rows); ri <= std::min(int(row_ys.size()) - 1, r0 + rows); ++ri) {
        const int y = row_ys[size_t(ri)];
        if (!row_takes(c, y)) {
          continue;
        }
        const auto sp = row_span.at(y);
        const auto& v = row_cells[y];
        if (sp.second - sp.first < w) {
          continue;
        }
        const int xw = sp.first + std::clamp((gx - sp.first + site / 2) / site * site, 0, (sp.second - w - sp.first) / site * site);
        // where an opening may start: at the aim, at a row end, right after a cell or a cell's width before one
        std::vector<int> starts{xw, sp.first, sp.second - w};
        for (int e : v) {
          const int ex = int(fp.components[e].place.x);
          starts.push_back(ex + cinfo[e].w);
          starts.push_back(ex - w);
        }
        std::sort(starts.begin(), starts.end(),
                  [&](int a, int b) { return std::abs(a - xw) < std::abs(b - xw) || (std::abs(a - xw) == std::abs(b - xw) && a < b); });
        for (const int at : starts) {
          const int x = sp.first + (at - sp.first + site - 1) / site * site;
          if (x < sp.first || x + w > sp.second || std::abs(x - xw) > reach * site) {
            continue;
          }
          const int64_t base = int64_t(std::abs(x - gx)) + std::abs(y - gy);
          if (base >= best.cost) {
            continue;
          }
          // the cells over [x, x + w) go to the side their centre is on; each pushes the ones beyond it
          const size_t first
              = size_t(std::lower_bound(v.begin(), v.end(), x, [&](int e, int xx) { return int(fp.components[e].place.x) + cinfo[e].w <= xx; }) - v.begin());
          size_t split = first;
          while (split < v.size() && int(fp.components[v[split]].place.x) < x + w && 2 * int(fp.components[v[split]].place.x) + cinfo[v[split]].w < 2 * x + w) {
            ++split;
          }
          std::vector<std::pair<int, int>> moves;
          int64_t cost = base;
          bool ok = true;
          for (int i = int(split) - 1, bound = x; i >= 0 && ok; --i) {
            const int e = v[size_t(i)], ex = int(fp.components[e].place.x);
            if (ex + cinfo[e].w <= bound) {
              break;
            }
            const int nx = sp.first + (bound - cinfo[e].w - sp.first) / site * site;
            ok = slides(e) && nx >= sp.first && moves.size() < max_moves;
            moves.emplace_back(e, nx);
            cost += ex - nx;
            bound = nx;
            ok = ok && cost < best.cost;
          }
          for (size_t i = split, bound = size_t(x + w); i < v.size() && ok; ++i) {
            const int e = v[i], ex = int(fp.components[e].place.x);
            if (ex >= int(bound)) {
              break;
            }
            const int nx = sp.first + (int(bound) - sp.first + site - 1) / site * site;
            ok = slides(e) && nx + cinfo[e].w <= sp.second && moves.size() < max_moves;
            moves.emplace_back(e, nx);
            cost += nx - ex;
            bound = size_t(nx + cinfo[e].w);
            ok = ok && cost < best.cost;
          }
          if (!ok || pending(y, split == 0 ? -1 : v[split - 1], split < v.size() ? v[split] : -1) > 0) {
            continue;
          }
          // the shapes of the cell and of the moved cells against the metal that is there
          const auto keep = comp.place;
          comp.place.x = x;
          comp.place.y = y;
          comp.place.orientation = site_orientation(c, y);
          bool fits = comp_obstacles(c, false);
          comp.place = keep;
          for (const auto& [e, nx] : moves) {
            auto& ec = fp.components[e];
            const auto ex = ec.place.x;
            ec.place.x = nx;
            fits = fits && comp_obstacles(e, false);
            ec.place.x = ex;
          }
          if (fits) {
            best = {cost, x, y, std::move(moves)};
          }
        }
      }
    }
    return best;
  }
  // Slide the cells of an opening (the outermost first, so the row stays in order at every step) and settle `c` in it.
  void take_opening(int c, int ni, Opening& o) {
    std::sort(o.moves.begin(), o.moves.end(), [&](const auto& a, const auto& b) {
      return std::abs(int(fp.components[a.first].place.x) - o.x) > std::abs(int(fp.components[b.first].place.x) - o.x);
    });
    for (const auto& [e, nx] : o.moves) {
      move_cell(e, nx, o.y);
      cinfo[e].x0 = nx;
      ++cinfo[e].moves;
      ++stat["room_cells_slid"];
    }
    plan_move(c, o.y, o.x);
    anim_net = ni;
    apply_site(c, o.x, o.y);
    anim_net = -1;
    cinfo[c].x0 = o.x;
    cinfo[c].y0 = o.y;
    cinfo[c].settled_by = ni;
    ++stat["room_openings"];
    count_settled(c, o.x, o.y);
  }
  // The last resort of settle, after the joint search and the row plan found no site: an opening among cells none of
  // whose nets is routed yet (nothing to rip).
  bool make_room(int c, int ni) {
    auto o = find_opening(c, ni, false, size_t(std::max(1, 2 * opt.chain)));
    if (o.cost == INT64_MAX) {
      return false;
    }
    take_opening(c, ni, o);
    return true;
  }
  // A cell taken back off its site (a repair that settled it was undone): it floats again at its wish.
  void unsettle(int c) {
    count_pins(c, -1);
    cell_grid_update(c, -1);
    clear_cell_keeps(c);
    remove_owner(-10 - c);
    auto& v = row_cells[int(fp.components[c].place.y)];
    if (const auto at = std::find(v.begin(), v.end(), c); at != v.end()) {  // an undone transaction may have taken it off its row
      v.erase(at);
    }
    fp.components[c].place = def_place[c];
    global_site(c, int(def_place[c].x), int(def_place[c].y), true);
    cinfo[c].settled = false;
    for (const auto& [n2, pi] : cinfo[c].pins) {
      nets[n2].pins[pi].cands.clear();
    }
    ++stat["room_unsettled"];
  }
  bool settle(int c, int ni = -1) {
    if (opt.joint > 0 && cinfo[c].movable && !cinfo[c].clock_sink && !pinned.count(c) && !cinfo[c].fixed_wire) {
      if (settle_joint(c, ni)) {
        return true;
      }
      if (hint_binding() && size_t(c) < cell_hint.size() && cell_hint[size_t(c)] >= 0) {
        if (ni >= 0 && route_ledger && global_cell_tile[c] >= 0 && settle_joint(c, ni, true)) {
          return true;
        }
        ++stat["gcell_no_site"];
        return false;  // no site in its gcell: reported, not worked around
      }
      ++stat["joint_fallback_plan"];
    }
    if (plan_pos[c] < 0) {
      return make_room(c, ni);
    }
    int lo, hi;
    plan_bounds(c, lo, hi);
    hi -= cinfo[c].w;
    const int y = plan_y[c], x0 = row_span.at(y).first;
    if (lo > hi) {
      if (stat["settle_fail_bounds"]++ < 3) {
        std::cerr << "settle bounds " << fp.components[c].name.str() << " row " << y << " lo " << lo << " hi " << hi << " w " << cinfo[c].w << " gx "
                  << cinfo[c].gx << " plan " << plan_pos[c] << '/' << plan.at(y).size() << " placed " << row_cells[y].size() << '\n';
        const auto& pp = plan.at(y);
        for (int i = std::max(0, plan_pos[c] - 6); i < std::min<int>(int(pp.size()), plan_pos[c] + 7); ++i) {
          std::cerr << "   " << i << (cinfo[pp[i]].settled ? " S " : " . ") << fp.components[pp[i]].place.x << " gx " << cinfo[pp[i]].gx << " w "
                    << cinfo[pp[i]].w << '\n';
        }
      }
      return make_room(c, ni);
    }
    auto& comp = fp.components[c];
    const auto keep = comp.place;
    const int aim = opt.abacus && abacus_x[size_t(c)] != INT32_MIN ? abacus_x[size_t(c)] : cinfo[c].gx;
    const int want = std::clamp(x0 + (aim - x0 + site / 2) / site * site, lo, hi);
    int pick = INT32_MIN;
    comp.place.y = y;
    comp.place.orientation = site_orientation(c, y);
    const int max_pass = (opt.access_patterns && cinfo[c].shared_tracks) ? 3 : 2;
    for (int pass = 0; pass < max_pass && pick == INT32_MIN; ++pass) {  // pattern access, then per-pin access, then any fit
      for (int k = 0; k <= (hi - lo) / site && pick == INT32_MIN && (pass == max_pass - 1 || k <= 8); ++k) {
        for (int x : {want - k * site, want + k * site}) {
          if (x < lo || x > hi || pick != INT32_MIN) {
            continue;
          }
          comp.place.x = x;
          // The obstacle check is cheap; pin reachability (escape DFS on shared-track cells) only runs on a fit.
          if (comp_obstacles(c, false) && (pass == max_pass - 1 || (pass == 0 ? pins_reachable(c) : pins_reachable_basic(c)))) {
            pick = x;
          }
        }
      }
    }
    comp.place = keep;
    if (pick == INT32_MIN) {
      if (opt.verbose && stat["settle_fail_fit"] < 12) {
        comp.place.x = want;
        comp.place.y = y;
        fit_why.clear();
        (void)comp_obstacles(c, false);
        std::cerr << "settle fit " << comp.name.str() << ' ' << comp.macro.str() << " row " << y << " room " << lo << ' ' << hi << " want " << want << " w "
                  << cinfo[c].w << " pose " << cinfo[c].gx << ' ' << cinfo[c].gy << " blocked by " << fit_why << '\n';
        comp.place = keep;
      }
      ++stat["settle_fail_fit"];
      return make_room(c, ni);
    }
    anim_net = ni;
    apply_site(c, pick, y);
    anim_net = -1;
    cinfo[c].x0 = pick;
    cinfo[c].y0 = y;
    stat["settle_search_nm"] += std::abs(pick - want);
    stat["settle_want_nm"] += std::abs(want - int64_t(def_place[c].x));
    stat["settle_search_cells"] += pick != want;
    count_settled(c, pick, y);
    return true;
  }
  // Every floating cell takes a site before there is a wire (row_seats.hpp). A cell that finds none there takes one as it would for a net.
  void seat_all() {
    std::vector<livehd::routing::Row_stretch> stretches;
    for (const int y : row_ys) {
      const auto [first, last] = row_span.at(y);
      std::vector<std::pair<int, int>> covered;  // by the margins of macros, in order
      for (const auto& r : halo_rects) {
        if (!opt.open_margins && r.yl < y + row_h && r.yh > y) {
          covered.emplace_back(first + int(std::floor((r.xl - first) / site)) * site, first + int(std::ceil((r.xh - first) / site)) * site);
        }
      }
      std::ranges::sort(covered);
      const auto add = [&](int lo, int hi, bool margin) {
        lo = first + (lo - first + site - 1) / site * site;
        hi = first + (hi - first) / site * site;
        if (lo < hi) {
          stretches.push_back({y, lo, hi, margin});
        }
      };
      const auto open = [&](int at, int end) {
        for (const auto& [lo, hi] : covered) {
          if (hi <= at || lo >= end) {
            continue;
          }
          add(at, std::max(at, lo), false);
          at = std::max(at, lo);
          add(at, std::min(hi, end), true);
          at = std::min(hi, end);
        }
        add(at, end, false);
      };
      int at = first;
      for (const int c : row_cells[y]) {
        open(at, int(fp.components[c].place.x));
        at = std::max(at, int(fp.components[c].place.x) + cinfo[c].w);
      }
      open(at, last);
    }
    std::vector<int> floating;
    std::vector<livehd::routing::Floating_cell> cells;
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (const auto& ci = cinfo[c]; !ci.settled) {
        floating.push_back(int(c));
        cells.push_back({ci.gx, ci.gy, (ci.w + site - 1) / site * site, margin_guests.empty() || margin_guests[c]});
      }
    }
    const auto seats = livehd::routing::seat_cells(std::move(stretches), cells, site, [&](size_t i, int64_t y) { return row_takes(floating[i], int(y)); });
    for (size_t i = 0; i < floating.size(); ++i) {
      if (!seats[i]) {
        continue;
      }
      const int c = floating[i], x = int(seats[i]->first), y = int(seats[i]->second);
      auto& place = fp.components[c].place;
      const auto keep = place;
      place.x = x;
      place.y = y;
      place.orientation = site_orientation(c, y);
      const bool fits = comp_obstacles(c, false) && pins_reachable_basic(c);
      place = keep;
      if (fits) {
        apply_site(c, x, y);
        cinfo[c].x0 = x;
        cinfo[c].y0 = y;
        count_settled(c, x, y);
      }
    }
    plan_rows();  // around the cells that have a site now
    for (size_t c = 0; c < cinfo.size(); ++c) {
      if (!cinfo[c].settled) {
        ++stat["seats_searched"];
        settle(int(c));
      }
      stat["legalize_only_unsettled"] += !cinfo[c].settled;
    }
    margin_guests.clear();
    stat["legalize_only_settled"] = stat["settle_cells"];
  }
  void count_settled(int c, int x, int y) {
    const int64_t d = std::abs(x - int64_t(def_place[c].x)) + std::abs(y - int64_t(def_place[c].y));
    stat["settle_cells"] += 1;
    stat["settle_disp_nm"] += d;
    stat["settle_disp_max_nm"] = std::max<int64_t>(stat["settle_disp_max_nm"], d);
    stat["settle_moved"] += d != 0;
  }
  // Joint retry: the net ni failed, and one of its cells took its site for ni alone (no other routed net uses it). The
  // cell leaves that site for the next best one of its planned room, and ni routes again.
  bool joint_resite(int ni, int c) {
    if (c < 0 || opt.joint <= 0 || opt.joint_retry <= 0 || cinfo[c].settled_by != ni || !cinfo[c].movable || cinfo[c].clock_sink || pinned.count(c)
        || int(cinfo[c].joint_tried.size()) >= opt.joint_retry) {
      return false;
    }
    for (const auto& [n2, pi] : cinfo[c].pins) {
      if (n2 != ni && nets[n2].routed) {
        return false;
      }
      for (const auto& o : own[n2]) {  // a pin strap on a routed layer stays where it is
        if (o.pin == pi) {
          return false;
        }
      }
    }
    auto& comp = fp.components[c];
    const int x = int(comp.place.x), y = int(comp.place.y);
    cinfo[c].joint_tried.push_back({x, y});
    if (!room_cap.empty()) {
      room_used[size_t(tile_of(x, y))] -= cinfo[c].w;
      room_wait[size_t(tile_of(cinfo[c].gx, cinfo[c].gy))] += cinfo[c].w;
    }
    count_pins(c, -1);
    cell_grid_update(c, -1);
    clear_cell_keeps(c);
    remove_owner(-10 - c);
    auto& v = row_cells[y];
    v.erase(std::find(v.begin(), v.end(), c));
    cinfo[c].settled = false;
    anim_kind = "joint";
    const bool ok = settle(c, ni);
    if (!ok) {  // nowhere else: back to the old site
      if (!room_cap.empty()) {
        room_used[size_t(tile_of(x, y))] += cinfo[c].w;
        room_wait[size_t(tile_of(cinfo[c].gx, cinfo[c].gy))] -= cinfo[c].w;
      }
      apply_site(c, x, y);
      cinfo[c].settled_by = ni;
    }
    anim_kind = "settle";
    stat[ok ? "joint_resites" : "joint_resite_none"] += 1;
    return ok;
  }
  // Elastic route and legalize. In route-first, a net that failed on a
  // pin of a settled cell (source-, pocket- or root-blocked, no landing, no path) moves that cell, or the cell at the
  // other end of the failed connection, to a free site of its gcell at most opt.elastic sites along its row or on the
  // row above or below; the cell's own nets are ripped and routed again after the failed net, in one transaction kept
  // only when the failed net routes and none of them is lost. Nothing else is ripped (never a foreign net), and a cell
  // with an anchored (critical) routed net stays. opt.elastic_moves sites at most per failed net, nearest first. A
  // cell that only the failed net settled is joint_resite's case. The count of diagnose's move probe on the pass-0
  // leftovers decided this one move type: the wire stretch and the one-bend stub are cases of it.
  bool elastic_move(int ni) {
    auto& net = nets[ni];
    const int pin = net.fail_pin;
    const auto& why = net.fail_why;
    if (pin < 0 || !(why == "source-blocked" || why == "pocket-blocked" || why == "root-blocked" || why == "no-candidates" || why == "no-path")) {
      return false;
    }
    std::vector<int> cells;
    for (int p : {pin, net.fail_other}) {
      if (p >= 0 && net.pins[p].comp >= 0 && std::find(cells.begin(), cells.end(), net.pins[p].comp) == cells.end()) {
        cells.push_back(net.pins[p].comp);
      }
    }
    for (int c : cells) {
      if (!movable_cell(c) || anchored(c, ni) || cinfo[c].moves >= opt.shift) {
        continue;
      }
      bool other = false;
      for (const auto& [n2, pi] : cinfo[c].pins) {
        other = other || (n2 != ni && nets[n2].routed);
      }
      if (!other) {
        continue;
      }
      const int x = int(fp.components[c].place.x), y = int(fp.components[c].place.y), w = cinfo[c].w;
      const int bound = hint_binding() && size_t(c) < cell_hint.size() ? cell_hint[size_t(c)] : -1;
      std::vector<std::tuple<int, int, int>> sites;  // distance, x, y
      for (int dy : {0, -row_h, row_h}) {
        for (int d = -opt.elastic; d <= opt.elastic; ++d) {
          const int nx = x + d * site, ny = y + dy;
          if ((dy == 0 && d == 0) || !site_free(c, nx, ny)) {
            continue;
          }
          if (bound >= 0) {  // the cell stays in its gcell (widened by gcell_cell_margin), as when it settled
            const int gc = hint_tile(nx + w / 2, ny + row_h / 2);
            if (std::abs(gc % hints->cols - bound % hints->cols) > opt.gcell_cell_margin
                || std::abs(gc / hints->cols - bound / hints->cols) > opt.gcell_cell_margin) {
              continue;
            }
          }
          sites.emplace_back(std::abs(d) * site + std::abs(dy), nx, ny);
        }
      }
      std::sort(sites.begin(), sites.end());
      for (size_t k = 0; k < sites.size() && int(k) < opt.elastic_moves; ++k) {
        const auto [dist, nx, ny] = sites[k];
        ++stat["elastic_tries"];
        txn_begin();
        rip_reason = "elastic move";
        std::vector<int> again;
        for (const auto& [n2, pi] : cinfo[c].pins) {
          if (n2 != ni && !nets[n2].skip && std::find(again.begin(), again.end(), n2) == again.end()) {
            rip(n2);
            again.push_back(n2);
          }
        }
        move_cell(c, nx, ny);
        recover_e0 = expansions;
        const int gained = txn_end(ni, again, false);
        if (gained > 0 && net.routed) {
          ++cinfo[c].moves;
          ++stat["elastic_kept"];
          stat["elastic_kept_row_change"] += ny != y;
          stat["elastic_kept_nm"] += dist;
          return true;
        }
      }
    }
    return false;
  }
  // A routed net at or below the anchor slack fixes its cells: later, less critical nets may not move them.
  bool anchored(int c, int ni) const {
    if (leftovers) {
      return false;  // the final passes may move anything that is not a clock driver
    }
    for (const auto& [n2, pi] : cinfo[c].pins) {
      if (n2 != ni && nets[n2].routed && nets[n2].slack <= anchor_slack) {
        return true;
      }
    }
    return false;
  }
  // The cell cannot be served where it is: move it to the cheapest free site of a nearby tile that still has room for
  // its wires. The nets of the cell are already ripped.
  bool tile_move(int ni, int c) {
    if (!opt.tile_move || pinned.count(c) || !cinfo[c].movable || anchored(c, ni)) {
      return false;
    }
    auto& comp = fp.components[c];
    const int x = int(comp.place.x), y = int(comp.place.y);
    const int reach = cinfo[c].clock_sink ? opt.flop_reach * site : 3 * std::max(tile_w, tile_h);
    if (reach == 0) {
      return false;
    }
    count_pins(c, -1);
    cell_grid_update(c, -1);
    clear_cell_keeps(c);
    remove_owner(-10 - c);
    auto& v = row_cells[y];
    v.erase(std::find(v.begin(), v.end(), c));
    const auto pick = find_site(c, x, y, true, reach, y, x - opt.shift_reach * site, x + opt.shift_reach * site + 1);
    const int nx = pick.ok ? pick.x : x, ny = pick.ok ? pick.y : y;
    bool ok = pick.ok && (!cinfo[c].clock_sink || std::abs(nx - cinfo[c].x0) + std::abs(ny - cinfo[c].y0) <= reach);
    if (ok) {  // room for the wires of this cell in the tile it enters
      const int tx = tile_x(nx), ty = tile_y(ny);
      const size_t i = size_t(ty) * tnx + tx;
      ok = tile_util(tx, ty) + double(cinfo[c].pins.size()) / std::min(cap_h[i], cap_v[i]) <= 1.05;
      stat["tile_move_refused_by_demand"] += !ok;
    }
    if (ok) {  // the cell changes its place in the order of the rows
      auto& from = plan[plan_y[c]];
      from.erase(std::find(from.begin(), from.end(), c));
      reindex(y);
      auto& to = plan[ny];
      const auto& rv = row_cells[ny];
      const auto next = std::lower_bound(rv.begin(), rv.end(), nx, [&](int a, int xx) { return fp.components[a].place.x < xx; });
      to.insert(next == rv.end() ? to.end() : to.begin() + plan_pos[*next], c);
      reindex(ny);
    }
    anim_kind = "tile";
    apply_site(c, ok ? nx : x, ok ? ny : y);
    anim_kind = "settle";
    if (!ok) {
      return false;
    }
    ++cinfo[c].moves;
    ++stat["tile_moves"];
    stat["tile_moves_cross_tile"] += tile_of(nx, ny) != tile_of(x, y);
    stat["tile_moves_cross_row"] += ny != y;
    stat["tile_move_nm"] += std::abs(nx - x) + std::abs(ny - y);
    if (cinfo[c].clock_sink) {
      ++stat["flop_moves"];
    }
    return true;
  }
  // A pad is only worth holding if a wire can leave it: some M3 column within four columns must take a via.
  bool pad_escapes(int ni, const Cand& cd) const {
    int fl, fh;
    if (!free_range(0, cd.t, ni, L[0].stops[cd.s], fl, fh)) {
      return false;
    }
    const auto& m2 = L[0];
    const int s3 = m2.tk_up[cd.t];
    if (s3 < 0) {
      return false;
    }
    const int cx = f0x(cd.x, cd.y);
    auto it = std::lower_bound(m2.stops.begin(), m2.stops.end(), std::max(fl, cx - esc_win - L[1].pitch));
    for (; it != m2.stops.end() && *it <= std::min(fh, cx + esc_win + L[1].pitch); ++it) {
      const int t3 = m2.stop_up[it - m2.stops.begin()];
      int gl, gh;
      if (t3 >= 0 && cut_ok(1, f0x(*it, m2.tc[cd.t]), f0y(*it, m2.tc[cd.t]), ni) && free_range(1, t3, ni, L[1].stops[s3], gl, gh)
          && gh - gl + 2 * L[1].ext >= L[1].minlen_dn) {
        return true;
      }
    }
    return false;
  }
  bool cand_usable(int ni, const Cand& cd) const { return cand_ok(ni, cd) && (!cd.v1 || pad_escapes(ni, cd)); }
  // Use LEF pin geometry to identify nearby signal columns competing for the same escape tracks.
  // An interior pad with one landing track can be trapped by either
  // neighbor, particularly on broadcasts that must reach many such pins.
  std::vector<unsigned> interior_pins;
  bool is_shared_track_cell(int c) {
    // A two-pin cell still needs enough landing choices for each pin.
    if (off_rows(c) || gap_width.contains(c) || (cinfo[c].pins.size() < 3 && !esc_pad_only && !pin_one_track)) {
      return false;
    }
    const auto& comp = fp.components[c];
    const auto mit = tech.macros.find(comp.macro.str());
    if (mit == tech.macros.end() || !mit->second.klass.starts_with("CORE")) {
      return false;
    }
    const auto& m = mit->second;
    Ann_place pose = comp.place;
    if (!row_ys.empty() && row_span.find(int(pose.y)) == row_span.end()) {
      pose.y = row_ys.front();
      pose.x = row_span.at(row_ys.front()).first;
      pose.orientation = site_orientation(c, row_ys.front());
    }
    struct Pin_col {
      int cx;
      std::vector<int> tracks;
      int net, pin;
    };
    std::vector<Pin_col> cols;
    const auto& m2 = L[0];
    // In the first layer's frame (f0x, f0y): x along its tracks, y across them.
    const auto fr = [&](const ph::Rect& r) { return m2.horiz ? r : ph::Rect{r.yl, r.xl, r.yh, r.xh}; };
    const auto lp = fr(CL[0].lower_pad);
    bool scarce = false;
    for (const auto& [ni, pi] : cinfo[c].pins) {
      if (nets[ni].skip) {
        continue;
      }
      const auto& pdef = m.pins.at(nets[ni].pins[pi].lef);
      if (pdef.use == "POWER" || pdef.use == "GROUND") {
        continue;
      }
      std::vector<ph::Rect> rs;
      ph::Rect hull{1e18, 1e18, -1e18, -1e18};
      bool upper = false;
      for (const auto& s : pdef.access_shapes(nets[ni].pins[pi].port)) {
        if (s.layer == pin_layer) {
          rs.push_back(fr(ph::placed_rect(m, pose, fp.dbu, s.rect)));
          hull = hull.hull(rs.back());
        } else if (routed_metal(s.layer)) {
          upper = true;
        }
      }
      if (upper || rs.empty()) {
        continue;
      }
      Pin_col pc{int((hull.xl + hull.xh) / 2), {}, ni, pi};
      auto t0 = std::lower_bound(m2.tc.begin(), m2.tc.end(), int(hull.yl));
      for (; t0 != m2.tc.end() && *t0 <= hull.yh; ++t0) {
        for (const auto& r : rs) {
          if (r.yl <= *t0 + lp.yl && r.yh >= *t0 + lp.yh && r.xh - r.xl >= lp.xh - lp.xl) {
            pc.tracks.push_back(int(t0 - m2.tc.begin()));
            break;
          }
        }
      }
      // When wide via pads leave only one or two landing tracks, reserve the pads before through wires can occupy those tracks.
      if ((esc_pad_only || pin_one_track) && !pc.tracks.empty()) {
        size_t open_tracks = 0;
        for (int t : pc.tracks) {
          const int y = m2.tc[t];
          const int half = m2.w / 2 + m2.spacing;
          const bool blocked = std::any_of(m.obstructions.begin(), m.obstructions.end(), [&](const auto& o) {
            if (o.layer != m2.name) {
              return false;
            }
            const auto r = fr(ph::placed_rect(m, pose, fp.dbu, o.rect));
            return r.yl < y + half && r.yh > y - half && r.xl < hull.xh && r.xh > hull.xl;
          });
          open_tracks += !blocked;
        }
        scarce = scarce || open_tracks <= 2;
      }
      if (!pc.tracks.empty()) {
        cols.push_back(std::move(pc));
      }
    }
    if (cols.size() < 3 || (scarce && !esc_pad_only)) {
      return scarce;
    }
    std::sort(cols.begin(), cols.end(), [](const Pin_col& a, const Pin_col& b) { return a.cx < b.cx; });
    if (scarce) {
      // A free pad does not imply there is space for the extension
      // to the next via. Look for an independent net on each side
      // within a landing, an end spacing and one upper pitch.
      const int reach = jog_pad_half() + m2.ext + m2.e2e + L[1].pitch;
      for (const auto& p : cols) {
        if (p.tracks.size() > 2) {
          continue;
        }
        bool left = false, right = false;
        for (const auto& other : cols) {
          if (p.net == other.net || other.tracks.size() > 2 || std::abs(p.cx - other.cx) >= reach) {
            continue;
          }
          if (std::ranges::any_of(p.tracks, [&](int t) { return std::ranges::contains(other.tracks, t); })) {
            left |= other.cx < p.cx;
            right |= other.cx > p.cx;
          }
        }
        if (left || right) {
          if (interior_pins.empty()) {
            interior_pins.resize(nets.size());
          }
          if (left && right) {
            ++interior_pins[p.net];
          }
          auto& pin = nets[p.net].pins[p.pin];
          pin.crowded = true;
          if (!pin.cands.empty()) {
            pin_access(pin, pin.lef);
          }
        }
      }
      return true;
    }
    const int tight_dx = 2 * L[1].pitch;
    for (size_t i = 0; i < cols.size(); ++i) {
      std::set<int> trs(cols[i].tracks.begin(), cols[i].tracks.end());
      size_t j = i;
      while (j + 1 < cols.size() && cols[j + 1].cx - cols[j].cx <= tight_dx) {
        ++j;
        trs.insert(cols[j].tracks.begin(), cols[j].tracks.end());
      }
      const size_t run = j - i + 1;
      if (run >= 3 && trs.size() <= run + 1) {
        return true;
      }
      if (run >= 2 && cols[i].tracks.size() <= 3 && cols.size() >= 4) {
        return true;
      }
    }
    return false;
  }

  struct Esc_item {
    int c = -1, pin = -1, cell_x = 0, cell_y = 0;
    int t2 = 0, lo2 = 0, hi2 = 0;
    int x1 = 0, y2 = 0;
    int t3 = -1, x3 = 0, lo3 = 0, hi3 = 0;
    int jog_track = -1, jog_stop = 0;
  };
  struct Esc_active {
    std::vector<std::pair<int, int>> tracks;
    std::vector<Via_rec> cuts;
  };
  std::vector<Esc_active> esc_keeps;             // per net: live pin_keep_of(ni) segments and cuts
  std::vector<std::vector<Esc_item>> esc_saved;  // per net: escape geometry to put back if `ni` is ripped

  void clear_esc_keeps(int ni) {
    if (ni < 0 || size_t(ni) >= esc_keeps.size()) {
      return;
    }
    const int owner = pin_keep_of(ni);
    for (const auto& [kl, kt] : esc_keeps[ni].tracks) {
      auto& T = L[kl].tr[kt].s;
      T.erase(std::remove_if(T.begin(), T.end(), [&](const Seg& sg) { return sg.net == owner; }), T.end());
    }
    for (const auto& v : esc_keeps[ni].cuts) {
      del_cut(v.cl, v.x, v.y, owner);
    }
    esc_keeps[ni].tracks.clear();
    esc_keeps[ni].cuts.clear();
  }
  int escape_y(const Esc_item& e) const { return e.jog_track >= 0 ? L[0].tc[e.jog_track] : e.y2; }
  // Hold space to leave an interior landing. The end and the pad are on
  // different tracks. Neither alone guarantees room for a usable jog.
  struct Undo;
  bool keep_landing(const Esc_item& e, int owner, Undo& undo) {
    if (!place(0, e.t2, e.lo2, e.hi2, owner, undo, esc_min0)) {
      return false;
    }
    if (e.jog_track >= 0) {
      const int lo = std::min(e.x1, e.jog_stop) - L[0].ext;
      const int hi = std::max(e.x1, e.jog_stop) + L[0].ext;
      const int mid = (e.t2 + e.jog_track) / 2, half = L[0].w / 2;
      if (!place(0, mid, e.x1 - half, e.x1 + half, owner, undo, 2 * half) || !place(0, e.jog_track, lo, hi, owner, undo, L[0].minlen_up)) {
        return false;
      }
    }
    return e.t3 < 0 || place(1, e.t3, e.lo3, e.hi3, owner, undo, esc_min1);
  }
  void restore_esc_keeps(int ni) {
    if (ni < 0 || size_t(ni) >= esc_saved.size() || nets[ni].routed || nets[ni].skip) {
      return;
    }
    clear_esc_keeps(ni);
    const int owner = pin_keep_of(ni);
    for (const auto& e : esc_saved[ni]) {
      if (e.c < 0 || int(fp.components[e.c].place.x) != e.cell_x || int(fp.components[e.c].place.y) != e.cell_y) {
        continue;
      }
      if (!cut_ok(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), ni) || (e.t3 >= 0 && !cut_ok(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), ni))) {
        continue;
      }
      Undo u;
      if (!keep_landing(e, owner, u)) {
        restore(u);
        continue;
      }
      add_cut(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), owner);
      esc_keeps[ni].cuts.push_back({0, f0x(e.x1, e.y2), f0y(e.x1, e.y2)});
      esc_keeps[ni].tracks.emplace_back(0, e.t2);
      if (e.jog_track >= 0) {
        esc_keeps[ni].tracks.emplace_back(0, e.jog_track);
        esc_keeps[ni].tracks.emplace_back(0, (e.jog_track + e.t2) / 2);
      }
      if (e.t3 >= 0) {
        add_cut(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), owner);
        esc_keeps[ni].cuts.push_back({1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e))});
        esc_keeps[ni].tracks.emplace_back(1, e.t3);
      }
    }
  }
  void clear_cell_keeps(int c, bool reset_tries = true) {
    cinfo[c].reserved = false;
    if (reset_tries) {
      cinfo[c].reserve_tries = 0;
    }
    for (const auto& [n2, pi] : cinfo[c].pins) {
      if (size_t(n2) >= esc_saved.size() || esc_saved[n2].empty()) {
        continue;
      }
      auto& sv = esc_saved[n2];
      const auto before = sv.size();
      sv.erase(std::remove_if(sv.begin(), sv.end(), [&](const Esc_item& e) { return e.c == c; }), sv.end());
      if (sv.size() != before && !nets[n2].routed) {
        clear_esc_keeps(n2);
        restore_esc_keeps(n2);
      }
    }
  }
  // Once `ni` has routed, update any saved escape on a reserved cell to the exact M2 pad and M3 riser `ni` actually
  // committed, so if `ni` is later ripped up, `restore_esc_keeps(ni)` locks the vacated access against blockers.
  void record_used_escapes(int ni) {
    if (ni < 0 || size_t(ni) >= esc_saved.size()) {
      return;
    }
    const auto& net = nets[ni];
    const auto& m2 = L[0];
    const auto& m3 = L[1];
    // Index the upper cuts once on a broadcast, in routing order for ties.
    std::optional<std::unordered_map<int, std::vector<int>>> risers;
    for (size_t pi = 0; pi < net.pins.size(); ++pi) {
      const auto& p = net.pins[pi];
      if (p.comp < 0 || !cinfo[p.comp].reserved || p.used < 0 || size_t(p.used) >= p.cands.size() || !p.cands[p.used].v1
          || (p.cands[p.used].jog != 0 && !esc_pad_only)) {
        continue;
      }
      const Cand& cd = p.cands[size_t(p.used)];
      const int cx = f0x(cd.x, cd.y), cy = f0y(cd.x, cd.y);  // the first layer's frame
      if (esc_pad_only) {
        const int half = jog_pad_half();
        auto& sv = esc_saved[ni];
        sv.erase(std::remove_if(sv.begin(), sv.end(), [&](const Esc_item& e) { return e.c == p.comp && e.pin == int(pi); }), sv.end());
        sv.push_back({p.comp, int(pi), int(fp.components[p.comp].place.x), int(fp.components[p.comp].place.y), cd.t - cd.jog, cx - half, cx + half, cx, cy, -1,
                      0, 0, 0});
        if (p.crowded && (std::abs(cd.jog) == 2 || cd.jog == 0)) {
          auto& saved = sv.back();
          saved.jog_track = cd.jog ? cd.t : -1;
          saved.jog_stop = m2.stops[cd.s];
          const int y3 = m2.tc[cd.t];
          if (!risers) {
            risers.emplace();
            for (const auto& v : net.vias) {
              if (v.cl == 1) {
                (*risers)[f0y(v.x, v.y)].push_back(f0x(v.x, v.y));
              }
            }
          }
          for (const int x3 : (*risers)[y3]) {
            if (std::abs(x3 - cx) > m3.pitch || (saved.t3 >= 0 && std::abs(x3 - cx) >= std::abs(saved.x3 - cx))) {
              continue;
            }
            const int t3 = find(m3.tc, x3);
            if (t3 < 0) {
              continue;
            }
            saved.jog_stop = x3;
            if (!cd.jog) {
              saved.lo2 = std::min(x3, cx) - m2.ext;
              saved.hi2 = std::max(x3, cx) + m2.ext;
            }
            saved.t3 = t3;
            saved.x3 = x3;
            saved.lo3 = y3 - m3.ext;
            saved.hi3 = y3 + m3.ext;
          }
        }
        continue;
      }
      const Seg* sg2 = nullptr;
      for (const auto& sg : m2.tr[cd.t].s) {
        if (sg.net == ni && sg.lo <= cx && cx <= sg.hi) {
          sg2 = &sg;
          break;
        }
      }
      if (!sg2) {
        continue;
      }
      int lo2 = std::max(sg2->lo, cx - esc_win - m2.ext), hi2 = std::min(sg2->hi, cx + esc_win + m2.ext);
      if (hi2 - lo2 < esc_min0) {
        lo2 = std::max(sg2->lo, std::min(lo2, sg2->hi - esc_min0));
        hi2 = std::min(sg2->hi, lo2 + esc_min0);
      }
      int t3 = -1, x3 = 0, lo3 = 0, hi3 = 0;
      for (const auto& v : net.vias) {
        const int vx = f0x(v.x, v.y), vy = f0y(v.x, v.y);
        if (v.cl == 1 && vy == cy && vx >= lo2 && vx <= hi2) {
          const int tk3 = find(m3.tc, vx);
          if (tk3 < 0) {
            continue;
          }
          for (const auto& sg : m3.tr[tk3].s) {
            if (sg.net == ni && sg.lo <= cy && cy <= sg.hi) {
              t3 = tk3;
              x3 = vx;
              lo3 = std::max(sg.lo, cy - u(120) - m3.ext);
              hi3 = std::min(sg.hi, cy + u(120) + m3.ext);
              if (hi3 - lo3 < esc_min1) {
                lo3 = std::max(sg.lo, std::min(lo3, sg.hi - esc_min1));
                hi3 = std::min(sg.hi, lo3 + esc_min1);
              }
              break;
            }
          }
          if (t3 >= 0) {
            break;
          }
        }
      }
      auto& sv = esc_saved[ni];
      sv.erase(std::remove_if(sv.begin(), sv.end(), [&](const Esc_item& e) { return e.c == p.comp && e.pin == int(pi); }), sv.end());
      sv.push_back({p.comp, int(pi), int(fp.components[p.comp].place.x), int(fp.components[p.comp].place.y), cd.t, lo2, hi2, cx, cy, t3, x3, lo3, hi3});
    }
  }

  // Build candidate M1->V1->M2->V2->M3 (to an open M4 crossing) escapes for one pin and check/commit a joint assignment
  // across all unrouted M1 pins of `c`. Because every pin's M2 jog and M3 way-up are placed together during DFS, two
  // pins of one cell can never claim colliding M2 pads, diagonal R2 ends, V2 cuts, or M3 columns.
  bool solve_cell_escapes(int c, const std::vector<std::pair<int, int>>& pins_list, const std::vector<std::vector<Cand>>& cand_lists, bool commit_keeps) {
    if (pins_list.empty()) {
      return true;
    }
    std::vector<size_t> idx(pins_list.size());
    std::iota(idx.begin(), idx.end(), 0);
    // Scarcest pins first; break ties by proximity to the middle of the pin cluster (inner pins have neighbours on both sides).
    int mid_x = 0;
    for (size_t i : idx) {
      mid_x += cand_lists[i].empty() ? 0 : f0x(cand_lists[i].front().x, cand_lists[i].front().y);
    }
    mid_x /= int(idx.size());
    std::sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
      if (cand_lists[a].size() != cand_lists[b].size()) {
        return cand_lists[a].size() < cand_lists[b].size();
      }
      const int xa = cand_lists[a].empty() ? 0 : f0x(cand_lists[a].front().x, cand_lists[a].front().y);
      const int xb = cand_lists[b].empty() ? 0 : f0x(cand_lists[b].front().x, cand_lists[b].front().y);
      return std::abs(xa - mid_x) < std::abs(xb - mid_x);
    });

    const auto& m2 = L[0];
    const auto& m3 = L[1];
    const bool has_m4 = L.size() > 2;
    std::vector<std::vector<Esc_item>> options(idx.size());
    const int cell_x = int(fp.components[c].place.x), cell_y = int(fp.components[c].place.y);
    for (size_t order_i = 0; order_i < idx.size(); ++order_i) {
      const auto [n2, pi] = pins_list[idx[order_i]];
      const auto& cands = cand_lists[idx[order_i]];
      struct Scored {
        int cost;
        Esc_item item;
      };
      std::vector<Scored> scored;
      for (const auto& cd : cands) {
        const bool crowded = commit_keeps && nets[n2].pins[pi].crowded;
        if (cd.L != 0 || !cd.v1 || (cd.jog != 0 && (!crowded || std::abs(cd.jog) != 2))) {
          continue;
        }
        const int cx = f0x(cd.x, cd.y), cy = f0y(cd.x, cd.y);  // the first layer's frame
        if (esc_pad_only) {
          const int half = jog_pad_half();
          int fl, fh;
          if (crowded && cand_ok(n2, cd) && m2.tk_up[cd.t] >= 0) {
            // A search stop is not necessarily a crossing with the next
            // layer. Reserve a real riser on either side of the contact.
            const int y3 = m2.tc[cd.t];
            auto high = std::lower_bound(m3.tc.begin(), m3.tc.end(), cx);
            for (auto it : {high, high == m3.tc.begin() ? m3.tc.end() : std::prev(high)}) {
              if (it == m3.tc.end()) {
                continue;
              }
              const int x3 = *it, t3 = int(it - m3.tc.begin());
              if (jog_notch(cd, 1, f0x(x3, y3), f0y(x3, y3)) || pads_notch(0, cd.x, cd.y, 1, f0x(x3, y3), f0y(x3, y3))
                  || !cut_ok(1, f0x(x3, y3), f0y(x3, y3), n2) || !free_range(1, t3, n2, y3, fl, fh) || fh - fl + 2 * m3.ext < esc_min1) {
                continue;
              }
              if (std::ranges::any_of(
                      scored, [&](const Scored& s) { return s.item.x1 == cx && s.item.t3 == t3 && escape_y(s.item) == y3 && s.item.t2 == cd.t - cd.jog; })) {
                continue;
              }
              const int lo = cd.jog ? cx - half : std::min(cx, x3) - m2.ext;
              const int hi = cd.jog ? cx + half : std::max(cx, x3) + m2.ext;
              const int reach = has_m4 ? L[2].pitch : 0;
              scored.push_back({
                  std::abs(cx - x3) + (cd.jog ? m2.pitch : 0),
                  {c, pi, cell_x, cell_y, cd.t - cd.jog, lo, hi, cx, cy, t3, x3, std::max(fl, y3 - reach) - m3.ext, std::min(fh, y3 + reach) + m3.ext,
                                                            cd.jog ? cd.t : -1, x3}
              });
            }
          }
          if (cd.jog != 0) {
            continue;
          }
          free_range(0, cd.t, n2, cx, fl, fh);
          const bool room = cx >= fl - m2.ext + half && cx <= fh + m2.ext - half;
          if (!room || !cut_ok(0, cd.x, cd.y, n2)) {
            if (esc_trace) {
              std::cerr << "    cand x " << cx << " y " << cy << (room ? " pad fits" : " no room for the pad") << " cut " << cut_ok(0, cd.x, cd.y, n2) << '\n';
            }
            continue;
          }
          if (std::none_of(scored.begin(), scored.end(), [&](const Scored& s) { return s.item.x1 == cx && s.item.t2 == cd.t && s.item.t3 < 0; })) {
            scored.push_back({
                std::abs(cx - m2.stops[cd.s]) + (crowded ? 2 * m3.pitch + m2.pitch : 0),
                {c, pi, cell_x, cell_y, cd.t, cx - half, cx + half, cx, cy, -1, 0, 0, 0}
            });
          }
          continue;
        }
        int fl2, fh2;
        if (!free_range(0, cd.t, n2, m2.stops[cd.s], fl2, fh2) || cx < fl2 || cx > fh2 || !cut_ok(0, cd.x, cd.y, n2)) {
          if (esc_trace) {
            const bool fr = free_range(0, cd.t, n2, m2.stops[cd.s], fl2, fh2);
            std::cerr << "    cand x " << cx << " y " << cy << " stop " << m2.stops[cd.s] << (fr ? " free " : " track-blocked ") << (fr ? fl2 : 0) << ".."
                      << (fr ? fh2 : 0) << " cut " << cut_ok(0, cd.x, cd.y, n2) << '\n';
          }
          continue;
        }
        const int s3 = m2.tk_up[cd.t];
        if (s3 < 0) {
          continue;
        }
        auto it = std::lower_bound(m2.stops.begin(), m2.stops.end(), std::max(fl2, cx - esc_win));
        for (; it != m2.stops.end() && *it <= std::min(fh2, cx + esc_win); ++it) {
          const int t3 = m2.stop_up[it - m2.stops.begin()];
          if (t3 < 0) {
            continue;
          }
          const int x3 = *it;
          int fl3, fh3;
          if (!cut_ok(1, f0x(x3, cy), f0y(x3, cy), n2) || !free_range(1, t3, n2, m3.stops[s3], fl3, fh3) || fh3 - fl3 + 2 * m3.ext < esc_min1) {
            if (esc_trace) {
              std::cerr << "    cand x " << cx << " y " << cy << " riser x " << x3 << " cut " << cut_ok(1, f0x(x3, cy), f0y(x3, cy), n2) << " free "
                        << free_range(1, t3, n2, m3.stops[s3], fl3, fh3) << '\n';
            }
            continue;
          }
          const int lo2 = std::min({cx, x3, m2.stops[cd.s]}) - m2.ext;
          const int hi2 = std::max({cx, x3, m2.stops[cd.s]}) + m2.ext;
          bool added_m4 = false;
          if (has_m4) {
            const auto& m4 = L[2];
            auto t4 = std::lower_bound(m4.tc.begin(), m4.tc.end(), std::max(fl3, cy - u(120)));
            for (; t4 != m4.tc.end() && *t4 <= std::min(fh3, cy + u(120)); ++t4) {
              const int y4 = *t4;
              int fl4, fh4;
              if (!cut_ok(2, f0x(x3, y4), f0y(x3, y4), n2) || !free_range(2, int(t4 - m4.tc.begin()), n2, x3, fl4, fh4) || fh4 - fl4 + 2 * m4.ext < m4.minlen) {
                continue;
              }
              int lo3 = std::min(cy, y4) - m3.ext, hi3 = std::max(cy, y4) + m3.ext;
              if (hi3 - lo3 < esc_min1) {
                const int pad = (esc_min1 - (hi3 - lo3) + 1) / 2;
                lo3 = std::max(fl3 - m3.ext, lo3 - pad);
                hi3 = std::min(fh3 + m3.ext, lo3 + esc_min1);
              }
              scored.push_back({
                  2 * std::abs(x3 - cx) + std::abs(y4 - cy), {c, pi, cell_x, cell_y, cd.t, lo2, hi2, cx, cy, t3, x3, lo3, hi3}
              });
              added_m4 = true;
            }
          }
          if (!added_m4 && fh3 - fl3 >= u(96)) {
            const int half = std::max(m3.ext, (esc_min1 + 1) / 2);
            const int lo3 = std::max(fl3 - m3.ext, cy - half);
            const int hi3 = std::min(fh3 + m3.ext, std::max(cy + half, lo3 + esc_min1));
            if (hi3 - lo3 >= esc_min1) {
              scored.push_back({
                  2 * std::abs(x3 - cx) + u(160), {c, pi, cell_x, cell_y, cd.t, lo2, hi2, cx, cy, t3, x3, lo3, hi3}
              });
            }
          }
        }
      }
      if (scored.empty()) {
        if (esc_trace) {
          std::cerr << "  no escape for " << nets[n2].pins[pi].name << " of " << nets[n2].name << " from " << cands.size() << " candidates\n";
        }
        return false;
      }
      std::stable_sort(scored.begin(), scored.end(), [](const Scored& a, const Scored& b) { return a.cost < b.cost; });
      if (scored.size() > 14) {
        if (esc_pad_only && scored[13].item.t3 >= 0) {
          auto pad = std::find_if(scored.begin() + 14, scored.end(), [](const auto& s) { return s.item.t3 < 0; });
          if (pad != scored.end()) {
            scored[13] = *pad;
          }
        }
        scored.resize(14);
      }
      options[order_i].reserve(scored.size());
      for (const auto& s : scored) {
        options[order_i].push_back(s.item);
      }
    }

    const std::vector<std::vector<Esc_item>>* use = &options;
    std::vector<int> pick(idx.size(), -1);
    std::vector<Undo> undo(idx.size());
    int nodes = 0;
    bool require_exit = esc_pad_only && commit_keeps && std::ranges::any_of(options, [](const auto& o) { return !o.empty() && o.front().t3 >= 0; });
    const std::function<bool(size_t)> dfs = [&](size_t depth) {
      if (depth == idx.size()) {
        return true;
      }
      const int n2 = pins_list[idx[depth]].first;
      const int owner = pin_keep_of(n2);
      for (size_t k = 0; k < (*use)[depth].size() && nodes < 3000; ++k) {
        const auto& e = (*use)[depth][k];
        if (require_exit && e.t3 < 0 && (*use)[depth].front().t3 >= 0) {
          continue;
        }
        ++nodes;
        if (!cut_ok(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), n2) || (e.t3 >= 0 && !cut_ok(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), n2))) {
          continue;
        }
        undo[depth] = Undo{};
        add_cut(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), owner);
        if (e.t3 >= 0) {
          add_cut(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), owner);
        }
        if (keep_landing(e, owner, undo[depth])) {
          pick[depth] = int(k);
          if (dfs(depth + 1)) {
            return true;
          }
        }
        restore(undo[depth]);
        if (e.t3 >= 0) {
          del_cut(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), owner);
        }
        del_cut(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), owner);
      }
      return false;
    };

    bool ok = dfs(0);
    if (!ok && require_exit) {
      ++stat["escape_pad_fallbacks"];
      require_exit = false;
      nodes = 0;
      ok = dfs(0);
    }
    if (!ok && esc_trace) {
      std::cerr << "  no joint assignment for " << idx.size() << " pins after " << nodes << " nodes\n";
    }
    if (!ok || !commit_keeps) {
      if (ok) {
        for (size_t depth = idx.size(); depth-- > 0;) {
          const int n2 = pins_list[idx[depth]].first;
          const int owner = pin_keep_of(n2);
          const auto& e = (*use)[depth][size_t(pick[depth])];
          restore(undo[depth]);
          if (e.t3 >= 0) {
            del_cut(1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e)), owner);
          }
          del_cut(0, f0x(e.x1, e.y2), f0y(e.x1, e.y2), owner);
        }
      }
      return ok;
    }

    for (size_t depth = 0; depth < idx.size(); ++depth) {
      const int n2 = pins_list[idx[depth]].first;
      const auto& e = (*use)[depth][size_t(pick[depth])];
      esc_keeps[n2].tracks.emplace_back(0, e.t2);
      if (e.jog_track >= 0) {
        esc_keeps[n2].tracks.emplace_back(0, e.jog_track);
        esc_keeps[n2].tracks.emplace_back(0, (e.jog_track + e.t2) / 2);
        ++stat["escape_jogs_reserved"];
      }
      esc_keeps[n2].cuts.push_back({0, f0x(e.x1, e.y2), f0y(e.x1, e.y2)});
      if (e.t3 >= 0) {
        ++stat["escape_risers_reserved"];
        esc_keeps[n2].tracks.emplace_back(1, e.t3);
        esc_keeps[n2].cuts.push_back({1, f0x(e.x3, escape_y(e)), f0y(e.x3, escape_y(e))});
      }
      esc_saved[n2].push_back(e);
    }
    return true;
  }

  bool check_cell_escapes_at_pose(int c) {
    std::vector<std::pair<int, int>> pins_list;
    std::vector<std::vector<Cand>> cand_lists;
    for (const auto& [n2, pi] : cinfo[c].pins) {
      if (nets[n2].skip || nets[n2].routed) {
        continue;
      }
      Pin tmp = nets[n2].pins[pi];
      pin_access(tmp, tmp.lef);
      if (!tmp.cands.empty() && tmp.cands[0].v1) {
        pins_list.emplace_back(n2, pi);
        cand_lists.push_back(std::move(tmp.cands));
      }
    }
    return solve_cell_escapes(c, pins_list, cand_lists, false);
  }

  // The pins of one cell take compatible M1->V1->M2->V2->M3 escape corridors together, held as per-net keep-outs until
  // each net routes (and put back if ripped) without throwing away the pin's other candidates or freezing the cell.
  bool reserve_cell(int c) {
    clear_cell_keeps(c, false);
    std::vector<std::pair<int, int>> todo;
    std::vector<std::vector<Cand>> cand_lists;
    for (const auto& [n2, pi] : cinfo[c].pins) {
      const auto& p = nets[n2].pins[pi];
      if (!p.cands.empty() && p.cands[0].v1 && !nets[n2].skip && !nets[n2].routed) {
        todo.emplace_back(n2, pi);
        cand_lists.push_back(p.cands);
      }
    }
    if (todo.empty() || !solve_cell_escapes(c, todo, cand_lists, true)) {
      return false;
    }
    cinfo[c].reserved = true;
    ++stat["cells_reserved"];
    return true;
  }

  void pin_access(Pin& p, const std::string& pin_name) {
    base_pin_access(p, pin_name);
    const auto& cell = fp.components[p.comp];
    const auto& macro = tech.macros.at(cell.macro.str());
    const auto& pin = macro.pins.at(pin_name);
    const auto shapes = pin.access_shapes(p.port);
    if (macro.klass.starts_with("BLOCK") || !std::ranges::any_of(shapes, [&](const auto& sh) { return routed_metal(sh.layer); })) {
      return;
    }
    auto& known = pin_places[{cell.macro, pin_name, p.port, cell.place.orientation}];
    const int x0 = int(cell.place.x), y0 = int(cell.place.y);
    std::optional<livehd::routing::Row_pin_port> geometry;
    std::vector<Cand> extra;
    const auto collect = [&](int source, int dest, int cut, bool extend) {
      const auto& wire = L[dest];
      if (wire.tc.empty() || wire.stops.empty()) {
        return;
      }
      ph::Rect over{1e18, 1e18, -1e18, -1e18};
      for (const auto& sh : shapes) {
        if (sh.layer == L[source].name) {
          over = over.hull(ph::placed_rect(macro, cell.place, fp.dbu, sh.rect));
        }
      }
      if (cut >= 0) {  // the centre of a via can lie outside the pin where its pad is not around it
        for (const auto& pad : {CL[cut].lower_pad, CL[cut].upper_pad}) {
          over = over.expanded(std::max({0., -pad.xl, -pad.yl, pad.xh, pad.yh}));
        }
      }
      std::vector<int> view{source, dest, extend, x0 % grid, y0 % grid};
      const auto lines = [&](const std::vector<int>& at, double lo, double hi, int origin) {
        const auto first = std::lower_bound(at.begin(), at.end(), lo), last = std::upper_bound(first, at.end(), hi);
        view.push_back(int(last - first));
        std::transform(first, last, std::back_inserter(view), [&](int line) { return line - origin; });
      };
      lines(wire.horiz ? wire.stops : wire.tc, over.xl, over.xh, x0);
      lines(wire.horiz ? wire.tc : wire.stops, over.yl, over.yh, y0);
      const auto entry = known.try_emplace(std::move(view));
      auto& places = entry.first->second;
      if (entry.second) {
        if (!row_pin_rules) {
          row_pin_rules.emplace(tech, fp);
        }
        if (!geometry) {
          geometry.emplace(tech, *row_pin_rules, macro, pin, p.port, cell.place, fp.dbu);
        }
        geometry->visit(
            L[source].name, wire.name, cut < 0 ? nullptr : &CL[cut], wire.tc, wire.stops,
            [&](int x, int y) {
              places.emplace_back(x - x0, y - y0);
              return false;
            },
            nullptr, extend);
      }
      for (const auto& [dx, dy] : places) {
        const int x = x0 + dx, y = y0 + dy;
        if (extend) {
          // A pad projecting beyond an off-track pin must clear the fixed metal in
          // this frame and stay beyond the reach of future wires and their pads.
          const auto& ly = L[source];
          const auto pad = pad_rect(cut, source, x, y, -1);
          const auto owner = pin_net.find(p.name);
          const auto gap = row_pin_rules->clearance(ly.name);
          if (owner == pin_net.end() || !gap) {
            continue;
          }
          const int reach = ly.w / 2 + ly.bump + int(*gap);
          const auto track = std::lower_bound(ly.tc.begin(), ly.tc.end(), (ly.horiz ? pad.yl : pad.xl) - reach + 1);
          if ((track != ly.tc.end() && *track < (ly.horiz ? pad.yh : pad.xh) + reach) || !rect_clear(source, pad, owner->second)) {
            continue;
          }
        }
        const int t = find(wire.tc, wire.horiz ? y : x);
        const int along = wire.horiz ? x : y;
        const auto next = std::lower_bound(wire.stops.begin(), wire.stops.end(), along);
        const auto add = [&](auto it) {
          extra.push_back({dest, t, int(it - wire.stops.begin()), x, y, false, -1, cut});
        };
        if (next != wire.stops.end()) {
          add(next);
        }
        if (next != wire.stops.begin() && (next == wire.stops.end() || *next != along)) {
          add(std::prev(next));
        }
      }
    };
    for (bool extend : {false, true}) {
      if (extend && (!p.cands.empty() || !extra.empty() || !macro.klass.starts_with("CORE"))) {
        break;
      }
      for (int l = 0; l < int(L.size()); ++l) {
        if (std::ranges::find(shapes, L[l].name, &ph::Shape::layer) == shapes.end()) {
          continue;
        }
        if (!extend) {
          collect(l, l, -1, false);
        }
        if (l > 0) {
          collect(l, l - 1, l, extend);
        }
        if (l + 1 < int(L.size())) {
          collect(l, l + 1, l + 1, extend);
        }
      }
    }
    p.cands.insert(p.cands.begin(), extra.begin(), extra.end());
  }

  // Whether a rule asks the pin metal around the cut of the pin via for more than the pad of the via.
  bool has_landing_rules() const { return ph::has_enclosure_rules(tech.cut_layers.at(CL[0].name)) || tech.layers.at(pin_layer).rules.has_landing_rules(); }
  // Base-layer landings, legal ones where the pin has any.
  void base_pin_access(Pin& p, const std::string& pin_name) {
    collect_pin_landings(p, pin_name, Pin_landing::legal);
    const auto shapes = tech.macros.at(fp.components[p.comp].macro.str()).pins.at(pin_name).access_shapes(p.port);
    if (!p.cands.empty() || !has_landing_rules() || std::ranges::find(shapes, pin_layer, &ph::Shape::layer) == shapes.end()) {
      return;
    }
    // Every place on the pin counts before a landing that misses a rule. A pin without a legal place stays connected: the
    // verification names the via.
    const bool extra = std::exchange(p.extra_access, true);
    for (const auto need : {Pin_landing::legal, Pin_landing::end_overhang, Pin_landing::covered}) {
      collect_pin_landings(p, pin_name, need);
      if (!p.cands.empty()) {
        break;
      }
    }
    p.extra_access = extra;
  }

  // Base-layer landings whose via pad stays inside the pin metal, and that have what `need` says around the cut.
  void collect_pin_landings(Pin& p, const std::string& pin_name, Pin_landing need) {
    p.cands.clear();
    const auto& c = fp.components[p.comp];
    const auto& m = tech.macros.at(c.macro.str());
    std::vector<ph::Rect> rs;
    ph::Rect hull{1e18, 1e18, -1e18, -1e18};
    for (const auto& s : m.pins.at(pin_name).access_shapes(p.port)) {
      if (s.layer == pin_layer) {
        rs.push_back(ph::placed_rect(m, c.place, fp.dbu, s.rect));
        hull = hull.hull(rs.back());
      }
    }
    if (rs.empty()) {  // no M1: the centre of whatever metal the pin has, for the net box and the pin order
      for (const auto& s : m.pins.at(pin_name).access_shapes(p.port)) {
        hull = hull.hull(ph::placed_rect(m, c.place, fp.dbu, s.rect));
      }
      if (hull.xl <= hull.xh) {
        p.cx = int((hull.xl + hull.xh) / 2);
        p.cy = int((hull.yl + hull.yh) / 2);
      }
      return;
    }
    p.cx = int((hull.xl + hull.xh) / 2);
    p.cy = int((hull.yl + hull.yh) / 2);
    const auto& m2 = L[0];
    // Along and across the first layer's tracks: x and y where they run along the rows, y and x where they cross them.
    const bool h = m2.horiz;
    const auto alo = [h](const ph::Rect& r) { return h ? r.xl : r.yl; };
    const auto ahi = [h](const ph::Rect& r) { return h ? r.xh : r.yh; };
    const auto clo = [h](const ph::Rect& r) { return h ? r.yl : r.xl; };
    const auto chi = [h](const ph::Rect& r) { return h ? r.yh : r.xh; };
    // The landing of the pin via on the pin layer, as the LEF draws it: the via may sit wherever the pin metal covers it.
    const auto& lp = CL[0].lower_pad;
    const auto pad = [&](int a, int t) {
      const int x = h ? a : t, y = h ? t : a;
      return ph::Rect{x + lp.xl, y + lp.yl, x + lp.xh, y + lp.yh};
    };
    const auto snap = [&](double v, bool up) { return int((up ? std::ceil(v / grid) : std::floor(v / grid))) * grid; };
    const bool check_landing = need != Pin_landing::covered && has_landing_rules();
    std::unordered_map<uint64_t, bool>* answers = nullptr;
    std::vector<ph::Rect> others;  // the rest of the cell on the pin layer, for an enclosure that a neighbour asks for
    if (check_landing) {
      answers = &landing_answers[{c.macro, pin_name, p.port, c.place.orientation}][need == Pin_landing::end_overhang];
      if (ph::cut_parallel_window(tech.cut_layers.at(CL[0].name), fp.dbu, {2 * int64_t(CL[0].hx), 2 * int64_t(CL[0].hy)}, false)) {
        const auto collect = [&](std::span<const ph::Shape> shapes) {
          for (const auto& s : shapes) {
            if (s.layer == pin_layer) {
              others.push_back(ph::placed_rect(m, c.place, fp.dbu, s.rect));
            }
          }
        };
        for (const auto& [name, pin] : m.pins) {
          if (name != pin_name) {
            collect(pin.shapes);
          }
        }
        collect(m.obstructions);
      }
    }
    const auto fits = [&](int a, int t) {
      if (!ph::rect_union_covers(pad(a, t), rs)) {
        return false;
      }
      if (!check_landing) {
        return true;
      }
      const int x = h ? a : t, y = h ? t : a;
      const auto [answer, added] = answers->try_emplace(uint64_t(uint32_t(x - c.place.x)) << 32 | uint32_t(y - c.place.y));
      if (added) {
        answer->second = CL[0].enclosed(tech, fp.dbu, false, rs, x, y, others, need == Pin_landing::end_overhang);
      }
      return answer->second;
    };
    const bool width_mapped = tech.width_via_rules.contains(CL[0].name);
    const bool pin_horizontal = tech.layers.at(pin_layer).direction == "HORIZONTAL";
    std::vector<Cand> jogged;
    auto t0 = std::lower_bound(m2.tc.begin(), m2.tc.end(), int(clo(hull)));
    for (; t0 != m2.tc.end() && *t0 <= chi(hull); ++t0) {
      // positions along the track whose landing pad is covered: grid stops first, else the centre of a covering bar
      std::vector<int> xs;
      auto s0 = std::lower_bound(m2.stops.begin(), m2.stops.end(), int(alo(hull)));
      for (; s0 != m2.stops.end() && *s0 <= ahi(hull); ++s0) {
        if (fits(*s0, *t0)) {
          xs.push_back(*s0);
        }
      }
      if (xs.empty()) {
        for (const auto& r : rs) {
          if (clo(r) <= *t0 + clo(lp) && chi(r) >= *t0 + chi(lp) && ahi(r) - alo(r) >= ahi(lp) - alo(lp)) {
            const int x = snap((alo(r) + ahi(r)) / 2, false);
            if ((grid == 1 && !check_landing) || fits(x, *t0)) {
              xs.push_back(x);
            }
          }
        }
      }
      if (p.extra_access) {
        // Try additional covered landing positions when a pin's usual landing is occupied.
        for (const auto& r : rs) {
          for (int x : {snap(alo(r) - alo(lp), true), snap((alo(r) + ahi(r)) / 2, false), snap(ahi(r) - ahi(lp), false)}) {
            if (std::find(xs.begin(), xs.end(), x) == xs.end() && fits(x, *t0)) {
              xs.push_back(x);
            }
          }
        }
        // The rules can leave only places between those: take the nearest one to the middle of the metal.
        for (auto r = rs.begin(); check_landing && xs.empty() && r != rs.end(); ++r) {
          if (clo(*r) > *t0 || chi(*r) < *t0) {
            continue;
          }
          const int lo = snap(alo(*r) - alo(lp), true), hi = snap(ahi(*r) - ahi(lp), false), middle = snap((lo + hi) / 2., false);
          for (int d = 0; xs.empty() && (middle - d >= lo || middle + d <= hi); d += grid) {
            for (const int x : {middle - d, middle + d}) {
              if (xs.empty() && x >= lo && x <= hi && fits(x, *t0)) {
                xs.push_back(x);
              }
            }
          }
        }
      }
      for (size_t xi = 0; xi < xs.size(); ++xi) {
        const int x = xs[xi];
        // LEF58_METALWIDTHVIAMAP: the pin via of the stack was chosen for nominal widths. Where the pin is wide
        // enough to need another via, this landing is not available.
        if (width_mapped
            && !ph::mapped_via(tech, CL[0].name, ph::pin_width_through(rs, pin_horizontal, h ? x : *t0, h ? *t0 : x) / fp.dbu, tech.layers.at(L[0].name).width,
                               false, CL[0].via)
                    .value_or(true)) {
          ++stat["pin_landings_width_via_map"];
          continue;
        }
        auto hi = std::lower_bound(m2.stops.begin(), m2.stops.end(), x);
        for (auto st : {hi, hi == m2.stops.begin() ? hi : hi - 1}) {
          if (st == m2.stops.end() || std::abs(*st - x) >= pin_step) {
            continue;
          }
          Cand cd;
          cd.L = 0;
          cd.t = int(t0 - m2.tc.begin());
          cd.s = int(st - m2.stops.begin());
          cd.x = h ? x : *t0;
          cd.y = h ? *t0 : x;
          cd.v1 = true;
          cd.cut = 0;
          p.cands.push_back(cd);
          if (m2.bump > 0) {  // the same landing, leaving by the track above or below
            for (int jog : {1, -1}) {
              if (!adjacent(0, cd.t, cd.t + jog)) {
                continue;
              }
              auto exit = cd;
              exit.jog = jog;
              exit.t += jog;
              jogged.push_back(exit);
              // The pad above the adjacent track can still hit a
              // neighboring pin. Try the next track on a blocked pin.
              if (p.crowded && adjacent(0, exit.t, exit.t + jog)) {
                exit.jog += jog;
                exit.t += jog;
                jogged.push_back(exit);
              }
            }
          }
          if (*st == x) {
            break;
          }
        }
      }
    }
    p.cands.insert(p.cands.end(), jogged.begin(), jogged.end());  // after the direct ones: those are preferred
    if (p.extra_access && m2.bump > 0) {
      // Several covered via positions can seed the same search state. The
      // first one determines pad clearance for that state. On retry, give
      // each stop its nearest landing so both edges of a pin can escape.
      const auto distance = [&](const Cand& cd) { return std::abs(m2.stops[cd.s] - (h ? cd.x : cd.y)); };
      std::stable_sort(p.cands.begin(), p.cands.end(),
                       [&](const Cand& a, const Cand& b) { return std::pair(std::abs(a.jog), distance(a)) < std::pair(std::abs(b.jog), distance(b)); });
    }
  }

  // ---------- committing wires ----------
  struct Undo {
    std::vector<std::pair<Track*, std::vector<Seg>>> tracks;
    std::vector<Via_rec> cuts;
    void save(Track* t) {
      for (const auto& [p, v] : tracks) {
        if (p == t) {
          return;
        }
      }
      tracks.emplace_back(t, t->s);
    }
  };
  bool adjacent(int l, int t, int u) const { return u >= 0 && u < int(L[l].tc.size()) && std::abs(L[l].tc[u] - L[l].tc[t]) <= L[l].pitch; }
  // Insert [lo, hi] for `net`: merge with its own pieces, keep R1, reach the minimum length and repair R2 by lengthening.
  bool place(int l, int t, int lo, int hi, int net, Undo& undo, int min_len = -1) {
    auto& ly = L[l];
    auto& track = ly.tr[t];
    auto& T = track.s;
    if (min_len < 0) {
      min_len = ly.minlen;
    }
    int own_lo = lo, own_hi = hi;  // where the wire ends at a pad
    for (int round = 0; round < 8; ++round) {
      bool changed = false;
      // R1 and merging
      for (bool again = true; again;) {
        again = false;
        for (const auto& s : T) {
          if (s.hi <= lo - ly.e2e || s.lo >= hi + ly.e2e) {
            continue;
          }
          if (own_keep(s.net, net)) {
            continue;  // its own spacing or pin-escape keep-out gives way to the net itself
          }
          if (s.net != net) {
            ++stat[std::string("reject_r1_") + (round ? "after_fix_" : "") + ly.name];
            return false;
          }
          if (s.lo < lo || s.hi > hi) {
            own_lo = s.lo < lo ? s.lo : own_lo;
            own_hi = s.hi > hi ? s.hi : own_hi;
            lo = std::min(lo, s.lo);
            hi = std::max(hi, s.hi);
            again = true;
          }
        }
      }
      int fl = -(1 << 28), fh = 1 << 28;
      clip_pin_clearance(track, net, lo, 0, fl, fh);
      if (lo < fl || hi > fh) {
        ++stat["reject_pin_metal_" + ly.name];
        return false;
      }
      if (hi - lo < min_len) {  // R3: lengthen toward the side with room
        int need = min_len - (hi - lo);
        int room_hi = std::min(fh, ly.die_hi) - hi, room_lo = lo - std::max(fl, ly.die_lo);
        for (const auto& s : T) {
          if (s.net == net || own_keep(s.net, net)) {
            continue;
          }
          if (s.lo >= hi) {
            room_hi = std::min(room_hi, s.lo - ly.e2e - hi);
          }
          if (s.hi <= lo) {
            room_lo = std::min(room_lo, lo - ly.e2e - s.hi);
          }
        }
        int up = std::min(need, std::max(0, room_hi));
        // The search connects track stops. Its minimum-area extension can itself
        // cross a gcell boundary. On a retry, use the other legal end if it fits.
        if (auto denied = denied_edges.find(net); denied != denied_edges.end() && ledger_binds() && up > 0) {
          const int other_up = std::max(0, need - std::max(0, room_lo));
          if (other_up < up && !capacity_wire(net, denied->second, l, ly.tc[t], lo - (need - up), hi + up)
              && capacity_wire(net, denied->second, l, ly.tc[t], lo - (need - other_up), hi + other_up)) {
            up = other_up;
            ++stat["gcell_min_area_end_changes"];
          }
        }
        hi += up;
        need -= up;
        if (need > std::max(0, room_lo)) {
          ++stat["reject_minlen_" + ly.name];
          return false;
        }
        lo -= need;
        changed = true;
      }
      // R2: line ends on a neighbouring track. Facing ends keep their gap or pass each other; ends that point the same way are
      // level or a step apart.
      for (int u : {t - 1, t + 1}) {
        if (!adjacent(l, t, u)) {
          continue;
        }
        for (const auto& s : ly.tr[u].s) {
          if (s.net == worker_fence || own_keep(s.net, net) || (is_keep(s.net) && !is_pin_keep(s.net))) {
            // Extending a terminal past a virtual corner would break
            // its end spacing to the fence on its own track.
            continue;
          }
          if (!virtual_lo(s.net) && !ly.facing_ok(int64_t(s.lo) - hi)) {
            hi = s.lo + on_grid(std::max(2, ly.overlap));
            changed = true;
          }
          if (!virtual_hi(s.net) && !ly.facing_ok(int64_t(lo) - s.hi)) {
            lo = s.hi - on_grid(std::max(2, ly.overlap));
            changed = true;
          }
          if (!is_wire(s.net) || s.net == net || s.lo >= hi || s.hi <= lo) {
            continue;  // no wire of another net beside this one
          }
          if (!ly.step_ok(int64_t(s.hi) - hi)) {
            hi = s.hi > hi && ly.level ? s.hi : s.hi + ly.step;
            changed = true;
          }
          if (!ly.step_ok(int64_t(s.lo) - lo)) {
            lo = s.lo < lo && ly.level ? s.lo : s.lo - ly.step;
            changed = true;
          }
        }
      }
      for (const auto& p : track.block_pins) {
        if (!ly.facing_ok(int64_t(p.lo) - hi)) {
          hi = p.lo + on_grid(std::max(2, ly.overlap));
          changed = true;
          ++stat["block_pin_corner_extensions"];
        }
        if (!ly.facing_ok(int64_t(lo) - p.hi)) {
          lo = p.hi - on_grid(std::max(2, ly.overlap));
          changed = true;
          ++stat["block_pin_corner_extensions"];
        }
        if (!p.reach) {
          continue;
        }
        const auto near = [&](int end) { return end > p.lo - p.reach && end < p.hi + p.reach; };
        if (!near(lo) && !near(hi)) {
          continue;
        }
        const auto shape = [&](int a, int b, int across) {
          const ph::Rect rect{double(a), double(across), double(b), double(across + ly.w)};
          return ph::Shape{
              ly.name, ly.horiz ? rect : ph::Rect{rect.yl, rect.xl, rect.yh, rect.xh}
          };
        };
        if (!row_pin_rules->spacing(shape(lo, hi, ly.tc[t] - ly.w / 2), shape(p.lo, p.hi, p.across)).legal) {
          // Leave both ends outside the rule window. The next round checks
          // the extension against the track and other pins.
          lo -= on_grid(std::max(0, lo - p.lo + p.reach));
          hi += on_grid(std::max(0, p.hi + p.reach - hi));
          changed = true;
          ++stat["block_pin_window_extensions"];
        }
      }
      if (!track.block_pins.empty() && (lo < ly.die_lo || hi > ly.die_hi)) {
        ++stat["reject_block_pin_boundary"];
        return false;
      }
      // An end that faces a wide pad on a neighbouring track goes on past the edge of the pad.
      for (int u : {t - 1, t + 1}) {
        if (!ly.pad_end.any() || !adjacent(l, t, u)) {
          continue;
        }
        if (ly.pad_end.overlap >= livehd::routing::never_beside) {
          bool clear = true;
          pads_on_track(l, u, lo - ly.pad_end.apart, hi + ly.pad_end.apart, [&](int, int plo, int phi) { clear = clear && ly.pad_end.ok(lo, hi, plo, phi); });
          if (!clear) {
            ++stat["reject_pad_corner_" + ly.name];
            return false;
          }
          continue;
        }
        const int past = on_grid(std::max(2, ly.pad_end.overlap));
        const int from = lo, to = hi;
        pads_on_track(l, u, lo - ly.pad_end.apart, lo + past, [&](int, int, int phi) {
          if (phi > from - ly.pad_end.apart && phi < from + ly.pad_end.overlap && phi - past < lo) {
            lo = phi - past;
            changed = true;
          }
        });
        pads_on_track(l, u, hi - past, hi + ly.pad_end.apart, [&](int, int plo, int) {
          if (plo < to + ly.pad_end.apart && plo > to - ly.pad_end.overlap && plo + past > hi) {
            hi = plo + past;
            changed = true;
          }
        });
      }
      // An end that goes on past a wide pad leaves no short edge beside it.
      if (lo < own_lo && lo > own_lo - ly.jut) {
        lo = own_lo - ly.jut;
        changed = true;
      }
      if (hi > own_hi && hi < own_hi + ly.jut) {
        hi = own_hi + ly.jut;
        changed = true;
      }
      // A line end that would stop in a band along the die edge goes on to the edge side of the band.
      for (const auto& [from, to] : ly.end_bands) {
        const int outside = (from - 1) / grid * grid;  // the last distance from the edge before the band
        for (const bool low : {true, false}) {
          const int inset = low ? lo - ly.die_lo : ly.die_hi - hi;
          if (inset < from || inset >= to) {
            continue;
          }
          if (from == 0) {
            ++stat["reject_boundary_" + ly.name];
            return false;
          }
          (low ? lo : hi) = low ? ly.die_lo + outside : ly.die_hi - outside;
          changed = true;
        }
      }
      if (!changed) {
        if (ly.via_keep && net >= 0 && !wire_clear_of_via_keeps(l, t, lo, hi)) {
          ++stat["reject_via_keep_" + ly.name];
          return false;
        }
        undo.save(&ly.tr[t]);
        auto it = std::lower_bound(T.begin(), T.end(), lo, [](const Seg& s, int v) { return s.hi < v; });
        auto e = it;
        while (e != T.end() && e->lo <= hi) {
          ++e;
        }
        it = T.erase(it, e);
        T.insert(it, {lo, hi, net});
        return true;
      }
    }
    ++stat["reject_rounds_" + ly.name];
    return false;
  }
  void restore(Undo& undo) {
    for (auto& [t, v] : undo.tracks) {
      t->s = std::move(v);
    }
    for (const auto& c : undo.cuts) {
      del_cut(c.cl, c.x, c.y, provisional);
    }
  }

  // ---------- search ----------
  struct Window {
    int xl, yl, xh, yh;
  };
  // A* from the candidates of one pin to anything marked for the net. Returns the state path, target first.
  // While the tree is empty the targets are the pin accesses of the first pin. One that brings a via cannot take a
  // path whose last cut on that cut layer sits within the cut spacing of it.
  // The search keeps the cheapest arrival at a position. That hides a case: the cheapest way onto a track is often
  // a via from the next track over, and such an arrival can never take a via of the same cut layer one track on,
  // while the dearer arrival from two tracks back could. A connection that fails is searched again with arrivals
  // kept apart by how far they are into their run: exact offset while the first via of the run can still clash
  // (near), one node per direction once it cannot (far): a run never goes on to the side it came from.
  static constexpr int run_shift = 48;
  static constexpr int64_t far_bit = int64_t(1) << 61, id_mask = (int64_t(1) << run_shift) - 1;
  bool exact_runs = false;
  static int64_t far_key(int64_t id, bool down) { return id | far_bit | (int64_t(down) << run_shift); }
  int64_t run_key(int64_t id, int delta) const {
    return !exact_runs ? id : std::abs(delta) > far_run ? far_key(id, delta < 0) : id | (int64_t(delta + far_run) << run_shift);
  }
  int far_run = 0;  // run length past which no cut and no pad of the run's first via can clash
  // How far back along its own path a via looks for another cut of the same layer.
  int clash_reach = 0;
  std::vector<const Cand*> goal_cands;
  double run_began = -1;              // CPU time the routing loop started at (stats and trace lines only)
  int64_t run_e0 = -1;                // expansions when the routing loop started, for opt.work_limit
  int64_t recovery_left = INT64_MAX;  // unspent repair expansions available to verification
  double watch_t0 = -1;               // wall time the routing loop started at, for opt.watchdog_s
  int64_t run_popped = 0;             // queue pops of the running loop (named by the watchdog)
  int run_pass = 0;        // pass of the running loop (0: route-first)
  // opt.work_limit: the routing loop has spent its expansions (deterministic: the same count on any machine and load).
  bool work_spent(double share = 1.0) const { return opt.work_limit > 0 && run_e0 >= 0 && double(expansions - run_e0) > share * double(opt.work_limit); }
  // opt.watchdog_s: a livelock guard that fails the run loudly; it never decides what is routed.
  void watchdog(std::string_view stage) const {
    if (opt.watchdog_s <= 0 || watch_t0 < 0 || now_s() - watch_t0 <= opt.watchdog_s) {
      return;
    }
    int64_t routed = 0, live = 0;
    for (const auto& n : nets) {
      live += !n.skip;
      routed += !n.skip && n.routed;
    }
    throw Watchdog_error(
        std::format("route watchdog (watchdog_s {} s of wall) fired in {} (pass {}): {} queue pops, {} expansions this run ({} in "
                    "all), {} of {} nets routed; a livelock guard, not a budget: the deterministic caps are work_limit, retry_frac "
                    "and repair_retries",
                    opt.watchdog_s, stage, run_pass, run_popped, expansions - std::max<int64_t>(run_e0, 0), expansions, routed, live));
  }
  const std::vector<Cand>* search_src = nullptr;  // the candidates the running search started from, and its net
  int search_net = -1;
  bool goal_cut_clash(int64_t id) {
    const Cand* c = nullptr;
    for (const auto* g : goal_cands) {
      if (sid(g->L, g->t, g->s) == (id & id_mask) && (!c || std::abs(g->jog) < std::abs(c->jog))) {
        c = g;
      }
    }
    return goal_cut_clash_with(id, c);
  }
  bool goal_cut_clash_with(int64_t id, const Cand* c) {
    if (!c || c->cut < 0) {
      return false;
    }
    const auto& cl = CL[c->cut];
    int64_t at = id;
    for (int step = 0; step < 16; ++step) {
      const int64_t pa = node.find(at)->parent;
      if (pa < 0) {  // the source state: its pin's via and the goal's may face each other along one wire
        if (any_bump && search_src) {
          for (const auto& sc : *search_src) {
            if (sid(sc.L, sc.t, sc.s) == (at & id_mask) && cand_ok(search_net, sc)) {
              if (sc.cut >= 0 && pads_notch(sc.cut, sc.x, sc.y, c->cut, c->x, c->y)) {
                return true;
              }
              break;
            }
          }
        }
        break;
      }
      int la, ta, sa, lb, tb, sb, xa, ya;
      unsid(at & id_mask, la, ta, sa);
      unsid(pa & id_mask, lb, tb, sb);
      xy(la, ta, sa, xa, ya);
      if (std::abs(xa - c->x) + std::abs(ya - c->y) > clash_reach) {
        break;
      }
      if (la != lb && std::max(la, lb) == c->cut && (xa != c->x || ya != c->y)) {
        const int64_t dx = std::max(0, std::abs(xa - c->x) - 2 * cl.hx), dy = std::max(0, std::abs(ya - c->y) - 2 * cl.hy);
        if (dx * dx + dy * dy < int64_t(cl.space) * cl.space) {
          return true;
        }
      }
      if (la != lb && (pads_notch(c->cut, c->x, c->y, std::max(la, lb), xa, ya) || jog_notch(*c, std::max(la, lb), xa, ya))) {
        return true;
      }
      if (la != lb && cross_cuts && own_cross_clash(c->cut, c->x, c->y, std::max(la, lb), xa, ya)) {
        return true;
      }
      at = pa;
    }
    return false;
  }
  // A branch may join the tree on any marked layer. Price the via stacks to
  // its two ends as well as the wire. R_total * C_total / 2 is the mean
  // unloaded Elmore delay of this path driven from either end. The driver of
  // the net adds its own: it charges the wire, and the wire is in the way of
  // what it charges, half of it on the mean.
  std::array<double, max_routed_layers> branch_layer_costs(bool clock, std::array<int64_t, 2> span, unsigned sources, unsigned targets,
                                                           const Drive& drive = {}) const {
    std::array<double, 2> local_delay{};  // of a short piece on the lowest layer of each direction
    std::array<double, max_routed_layers> costs{};
    std::array<double, max_routed_layers> clock_delay{};
    std::array<double, 2> best_lower{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    for (int l = 0; l < int(L.size()); ++l) {
      const auto& layer = L[l];
      costs[l] = layer.cost;
      const int axis = layer.horiz ? 0 : 1;
      if (drive.ohm > 0 && l >= first_signal && l < signal_end && layer.wire_rc.r >= 0 && layer.wire_rc.c >= 0) {
        const double um_delay = drive.ohm * layer.wire_rc.c + layer.wire_rc.r * drive.load_ff / 2;
        if (!layer.upper) {
          local_delay[axis] = um_delay;
        } else if (local_delay[axis] > 0) {
          costs[l] *= std::max(1., um_delay / local_delay[axis]);  // a slower way than the lower layer costs as much more
        }
      }
      if (l < first_signal || l >= signal_end || span[axis] == 0 || (!clock && span[axis] < int64_t(opt.trunk_min_rows) * row_h)) {
        continue;
      }
      if (layer.wire_rc.r < 0 || layer.wire_rc.c < 0) {
        if (clock && layer.upper) {
          costs[l] = opt.hi_cost * (1. - opt.clock_trunk_discount);  // no RC to compare: a clock trunk still prefers it
        }
        continue;
      }
      std::array<double, max_routed_layers> via_r{};
      for (int end = l - 1; end >= 0; --end) {
        via_r[end] = CL[end + 1].resistance < 0 ? std::numeric_limits<double>::infinity() : via_r[end + 1] + CL[end + 1].resistance;
      }
      for (int end = l + 1; end < int(L.size()); ++end) {
        via_r[end] = CL[end].resistance < 0 ? std::numeric_limits<double>::infinity() : via_r[end - 1] + CL[end].resistance;
      }
      const double length = double(span[axis]) / fp.dbu;
      double delay = std::numeric_limits<double>::infinity();
      for (unsigned from = sources; from; from &= from - 1) {
        const int i = std::countr_zero(from);
        for (unsigned to = targets; to; to &= to - 1) {
          const int j = std::countr_zero(to);
          if (std::isfinite(via_r[i]) && std::isfinite(via_r[j])) {
            const double r = length * layer.wire_rc.r + via_r[i] + via_r[j];
            const double c = length * layer.wire_rc.c + (std::abs(i - l) + std::abs(j - l)) * opt.via_cap_ff;
            delay = std::min(delay, r * (c + drive.load_ff) + 2 * drive.ohm * c);
          }
        }
      }
      if (layer.upper && std::isfinite(best_lower[axis]) && delay < best_lower[axis]) {
        costs[l] = opt.hi_cost * (clock ? 1. - opt.clock_trunk_discount : 1.);
        if (clock) {
          clock_delay[l] = delay;
        }
      }
      best_lower[axis] = std::min(best_lower[axis], delay);
    }
    // A clock fixed before signal legalization can fence off a whole row of
    // data pins. Their final sites are unknown, so the pin guard alone cannot
    // protect them. For each row height on the access layer, price a round
    // trip to the next parallel layer. Leave local escapes and thin stacks alone.
    if (clock && opt.clock_stage && opt.pin_guard > 0 && !opt.layer_costs_given && first_signal == 0 && row_h > 0 && !L.empty()
        && span[L.front().horiz ? 0 : 1] >= row_h) {
      for (int l = 1; l < std::min(int(L.size()), signal_end); ++l) {
        if (L[l].horiz == L.front().horiz) {
          costs[0] += 2. * l * opt.via_cost / row_h;
          break;
        }
      }
    }
    // Equal prices for all improving layers let the first via stack win even on a long clock trunk.
    // Give the full discount to the fastest characterized layer in each direction. Keep a smaller
    // discount on the alternatives in proportion to their relative speed if that layer is blocked.
    if (clock && opt.clock_trunk_discount > 0) {
      for (size_t l = 0; l < L.size(); ++l) {
        const double best = best_lower[L[l].horiz ? 0 : 1];
        if (clock_delay[l] > best) {
          costs[l] = opt.hi_cost * (1. - opt.clock_trunk_discount * best / clock_delay[l]);
        }
      }
    }
    return costs;
  }

  // A net that looks for a way through the others (in_parts): what a stop costs where a wire would touch theirs. Metal
  // that belongs to their pins cannot be taken.
  float cross_price(int ni, int l, int t, int s) const {
    if (!in_parts || !relax_all) {
      return 0;
    }
    const auto& ly = L[l];
    const auto& T = ly.tr[t].s;
    const int at = ly.stops[s], reach = ly.e2e + ly.ext;
    bool crossed = false;
    for (auto it = std::lower_bound(T.begin(), T.end(), at - reach, [](const Seg& sg, int v) { return sg.hi <= v; }); it != T.end() && it->lo < at + reach;
         ++it) {
      const int o = owner_net(it->net);
      if (o < 0 || o == ni || !rippable[o]) {
        continue;
      }
      if (std::ranges::any_of(own[o], [&](const Own& m) { return m.l == l && m.t == t && m.lo < at + reach && m.hi > at - reach; })) {
        return std::numeric_limits<float>::infinity();
      }
      crossed = crossed || !is_keep(it->net);
    }
    if (!crossed) {
      return 0;
    }
    const auto h = part_history.find(sid(l, t, s));
    return part_cross * (1.0F + (h == part_history.end() ? 0.0F : h->second)) * float(ly.pitch);
  }
  void protect_run(int l, int t, const Seg& wire) {
    auto& ly = L[l];
    if (l < first_signal || wire.hi - wire.lo < 8 * ly.pitch) {
      return;
    }
    if (ly.protected_runs.empty()) {
      ly.protected_runs.resize(ly.tr.size());
    }
    auto& row = ly.protected_runs[t];
    row.insert(std::ranges::lower_bound(row, wire.lo, {}, &Seg::lo), wire);
    ++stat[nets[wire.net].clock ? "soft_clock_runs" : "soft_signal_runs"];
  }
  bool beside_protected_run(int ni, int l, int t, int lo, int hi) const {
    const auto& ly = L[l];
    if (ly.protected_runs.empty()) {
      return false;
    }
    for (const int u : {t - 1, t + 1}) {
      if (!adjacent(l, t, u)) {
        continue;
      }
      const auto& row = ly.protected_runs[u];
      auto it = std::ranges::lower_bound(row, hi, {}, &Seg::lo);
      while (it != row.begin()) {
        --it;
        if (it->hi <= lo) {
          break;
        }
        if (it->net != ni) {
          return true;
        }
      }
    }
    return false;
  }
  bool search(int ni, const std::vector<Cand>& src, const Window& w, const Window& goal, std::vector<int64_t>& path, std::array<int64_t, 2> span = {},
              bool prefer_space = false) {
    node.clear();
    search_src = &src;
    search_net = ni;
    struct Item {
      float priority;
      uint32_t index;
      int64_t key;
      bool operator>(const Item& other) const { return priority > other.priority || (priority == other.priority && key > other.key); }
    };
    std::priority_queue<Item, std::vector<Item>, std::greater<>> pq;
    int src_xl = INT32_MAX, src_yl = INT32_MAX, src_xh = INT32_MIN, src_yh = INT32_MIN;
    unsigned source_layers = 0;
    for (const auto& c : src) {
      source_layers |= 1u << c.L;
      src_xl = std::min(src_xl, c.x);
      src_xh = std::max(src_xh, c.x);
      src_yl = std::min(src_yl, c.y);
      src_yh = std::max(src_yh, c.y);
    }
    const auto wire_cost = branch_layer_costs(nets[ni].clock, span, source_layers, mark_layers, nets[ni].drive);
    const double min_cost = *std::min_element(wire_cost.begin(), wire_cost.begin() + L.size());
    // opt.short_search: the cheapest wire along x and along y. The wires of a layer run in one direction, so what is left to go in
    // each direction at its own price is a lower bound of the cost as well, and a closer one than all of it at the cheapest price.
    std::array<double, 2> least{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    for (int l = first_signal; l < std::min(int(L.size()), signal_end); ++l) {
      least[!L[l].horiz] = std::min(least[!L[l].horiz], wire_cost[l]);
    }
    for (auto& cost : least) {
      cost = std::isfinite(cost) ? cost : 0;  // no layer that way
    }
    const bool use_cell_cost = opt.cell_cost > 0 && !cell_unrouted.empty();
    // A long net pays no guard: its detours around pins cost more than the pins it would fence in.
    const bool guard_on
        = opt.pin_guard > 0 && (opt.pin_guard_span_tracks <= 0 || double(nets[ni].bbox_hp) <= opt.pin_guard_span_tracks * signal_pitch_um * fp.dbu);
    std::array<int, max_routed_layers> layer_distance;
    for (int l = 0; l < int(L.size()); ++l) {
      layer_distance[l] = mark_layers ? int(L.size()) : 0;
      for (int m = 0; m < int(L.size()); ++m) {
        if ((mark_layers >> m) & 1u) {
          layer_distance[l] = std::min(layer_distance[l], std::abs(l - m));
        }
      }
    }
    const auto cell = [&](int l, int t, int s, int x, int y) {
      const auto& ly = L[l];
      return ly.track_gcell.empty() ? hint_tile(x, y) : ly.track_gcell[t] + ly.stop_gcell[s];
    };
    const auto heur = [&](int l, int x, int y, int tile) {
      const int dx = std::max({0, goal.xl - x, x - goal.xh}), dy = std::max({0, goal.yl - y, y - goal.yh});
      int min_vias = layer_distance[l];
      if (mark_layers != 0) {
        if (min_vias == 0 && mark_box.xl <= mark_box.xh) {
          const int mdx = std::max({0, mark_box.xl - x, x - mark_box.xh});
          const int mdy = std::max({0, mark_box.yl - y, y - mark_box.yh});
          if (L[l].horiz ? mdy > 0 : mdx > 0) {
            min_vias = (mark_layers == (1u << l)) ? 2 : 1;
          }
        }
      }
      const double guided = guide_on ? double(guide_dist[size_t(tile)]) : 0;  // opt.guide_heur: along the bound net's gcells
      const double wires = opt.short_search ? std::max(double(dx) * least[0] + double(dy) * least[1], guided * std::min(least[0], least[1]))
                                            : std::max(double(dx) + double(dy), guided) * min_cost;
      return float((wires + min_vias * opt.via_cost) * opt.hweight);
    };
    // A state is queued twice: first for its moves along the track, then, one via cost later, for its vias. A via
    // from it could not be taken from the queue before that, so the order is the same, and a long straight run
    // does not pay for the vias it never takes.
    constexpr int64_t via_phase = int64_t(1) << 62;
    const float via_cost = float(opt.via_cost);
    const auto min_via_f = [&](int l, int t, int s, int x, int y, float g) {
      float best = std::numeric_limits<float>::infinity();
      const auto& ly = L[l];
      const int tile = guide_on ? cell(l, t, s, x, y) : 0;
      if (l + 1 < int(L.size()) && ly.stop_up[s] >= 0 && ly.tk_up[t] >= 0) {
        best = std::min(best, g + via_cost + heur(l + 1, x, y, tile));
      }
      if (l > 0 && ly.stop_dn[s] >= 0 && ly.tk_dn[t] >= 0) {
        best = std::min(best, g + via_cost + heur(l - 1, x, y, tile));
      }
      return best;
    };
    const bool search_closed = opt.search_closed;
    const auto denied = ledger_binds() ? denied_edges.find(ni) : denied_edges.end();
    const auto push = [&](int64_t id, int l, float g, int64_t from, int x, int y, int entry, int fl, int fh, int track, int first_stop, int last_stop) {
      if (ban.has(id & id_mask)) {
        return;
      }
      if (sat_allow_on && !sat_allow.has(id & id_mask)) {  // sat_window_repair: only the chosen path's states
        return;
      }
      if (corridor_on && !corridor[size_t(tile_of(x, y))]) {
        return;
      }
      if (denied != denied_edges.end()) {
        const auto& ly = L[l];
        // Each physical run extends past its end stops, including a via landing.
        const int lo = ly.stop_gcell_lo[std::min(first_stop, last_stop)], hi = ly.stop_gcell_hi[std::max(first_stop, last_stop)];
        if (lo != hi && !capacity_crossings(ni, denied->second, ly.track_gcell[track] + lo, ly.track_gcell[track] + hi, !ly.horiz)) {
          return;
        }
      }
      const int tile = hint_on ? cell(l, track, last_stop, x, y) : 0;
      if (hint_on && !hint_mask[size_t(tile)]) {
        return;
      }
      if (exact_runs && !(id & far_bit)) {  // the far arrival of the same direction can do everything this one can
        const int delta = int((id & ~far_bit) >> run_shift) - far_run;
        const auto covered = [&](bool down) {
          const Node* far = node.find(far_key(id & id_mask, down));
          return far && far->g <= g;
        };
        if ((delta < 0 || covered(false)) && (delta > 0 || covered(true))) {  // a run that starts here can go both ways
          return;
        }
      }
      uint32_t index;
      auto& n = node.at(id, &index);
      if (n.g <= g) {
        return;
      }
      if (n.closed && search_closed) {  // a weighted search keeps its bound without reopening an expanded state
        return;
      }
      if (std::isfinite(n.g)) {
        n.improved = true;
        ++search_reopen;
        search_reopen_tiny += n.g - g < 1.0f;
      } else {
        n.track = track;
        n.layer = uint8_t(l);
      }
      n.g = g;
      n.parent = from;
      n.entry = entry;
      n.fl = fl;
      n.fh = fh;
      pq.push({g + heur(l, x, y, tile), index, id});
    };
    search_failure = "source-blocked";
    for (const auto& c : src) {
      int fl, fh;
      if (!cand_clearance(ni, c, fl, fh)) {
        continue;
      }
      search_failure = "no-path";
      int sx, sy;
      const int a = L[c.L].stops[c.s];
      xy(c.L, c.t, c.s, sx, sy);
      float start = (float(std::abs(c.jog)) * via_cost) + cross_price(ni, c.L, c.t, c.s);
      if (guard_on && opt.clock_stage && c.L <= 1) {
        start += float(opt.pin_guard) * landing_weight(c.L, c.t, a, a, ni) * float(L[c.L].pitch);
      }
      push(run_key(sid(c.L, c.t, c.s), 0), c.L, start, -1, sx, sy, a, fl, fh, c.t, c.s, c.s);
    }
    int64_t budget = search_budget > 0 ? search_budget : opt.max_expand;
    // Keep the second choices outside the distance table until needed.
    // A cheap step beside a trunk must not prune a slightly longer clear
    // path to the same point. Both priorities share one expansion budget.
    struct Deferred {
      int64_t id, from;
      float cost;
      int layer, x, y, entry, fl, fh, track, first, last;
    };
    std::vector<Deferred> deferred;
    float prefer_until = std::numeric_limits<float>::infinity();
    // Leave room for the ordinary route even in a crowded search where
    // many first choices have the same estimated cost.
    const int64_t release_budget = budget / 4;
    bool released = false;
    while (!pq.empty() || !deferred.empty()) {
      if (!deferred.empty() && (pq.empty() || budget <= release_budget || pq.top().priority > prefer_until)) {
        prefer_space = false;
        released = true;
        ++stat["soft_spacing_retries"];
        for (const auto& e : deferred) {
          push(e.id, e.layer, e.cost, e.from, e.x, e.y, e.entry, e.fl, e.fh, e.track, e.first, e.last);
        }
        deferred.clear();
        continue;
      }
      const auto [priority, index, key] = pq.top();
      pq.pop();
      const bool vias = (key & via_phase) != 0;
      const int64_t id = key & ~via_phase;  // the node: position and the far flag
      // Reuse the entry selected at insertion for both phases of the
      // queue. Decode just the stop, avoiding another probe and division.
      Node* current = &node.entry(index).v;
      const Node n = *current;
      const int l = n.layer, t = n.track;
      const auto& ly = L[l];
      const int s = node_stop(id, n);
      int x, y;
      xy(l, t, s, x, y);
      const float g = n.g;
      // Goals and costs stay fixed for this search. Only a better label since insertion can stale the priority.
      if (n.improved) {
        const float expected = vias ? min_via_f(l, t, s, x, y, g) : (g + heur(l, x, y, guide_on ? cell(l, t, s, x, y) : 0));
        if (priority > expected + 0.5f) {
          continue;
        }
      }
      const int a = ly.stops[s];
      if (!vias) {
        if (mark.has(id & id_mask) && !goal_cut_clash(id)) {
          path.clear();
          for (int64_t at = id; at >= 0; at = node.find(at)->parent) {
            path.push_back(at & id_mask);
          }
          if (released) {
            ++stat["soft_spacing_fallbacks"];
          } else if (!deferred.empty()) {
            ++stat["soft_spacing_clear"];
          }
          return true;
        }
        if (--budget < 0) {
          ++stat["budget_exhausted"];
          search_failure = "budget";
          return false;
        }
        ++expansions;
        if (n.closed) {
          ++search_reexpand;
        } else {
          current->closed = true;
        }
        for (int d : {-1, 1}) {  // Outside the signal range, only pin landings and via transitions are legal.
          if (l < first_signal || l >= signal_end) {
            break;
          }
          int s2 = s + d;
          while (l == 0 && s2 >= 0 && s2 < int(ly.stops.size()) && ly.stop_up[s2] < 0 && !mark.has(sid(0, t, s2))) {
            if (ban.has(sid(0, t, s2))) {
              s2 = -1;
              break;
            }
            s2 += d;
          }
          if (s2 < 0 || s2 >= int(ly.stops.size())) {
            continue;
          }
          const int a2 = ly.stops[s2];
          if (a2 < n.fl || a2 > n.fh) {
            continue;
          }
          // Edge costs are nonnegative, so going straight back to the
          // predecessor cannot lower its cost. Compare full keys so a
          // different run length at the same stop remains eligible.
          const int64_t next_id = run_key(sid(l, t, s2), a2 - n.entry);
          if (next_id == n.parent) {
            continue;
          }
          int x2 = x, y2 = y;
          (ly.horiz ? x2 : y2) = a2;
          if (x2 < w.xl || x2 > w.xh || y2 < w.yl || y2 > w.yh) {
            continue;
          }
          // A wire run extends ly.ext past its end stops to cover via landings. Include that metal when checking this step.
          if (ly.wide_pad && !wire_clear_of_pads(l, t, std::min(a, a2) - ly.ext, std::max(a, a2) + ly.ext, ni)) {
            continue;
          }
          if (ly.via_keep && !wire_clear_of_via_keeps(l, t, std::min(a, a2) - ly.ext, std::max(a, a2) + ly.ext)) {
            continue;
          }
          float step = float(std::abs(a2 - a) * wire_cost[l]);
          if (!fill_price.empty() && !nets[ni].clock) {
            step *= fill_price[size_t(l) * size_t(hints->cols) * size_t(hints->rows) + size_t(ly.track_gcell[t] + ly.stop_gcell[s2])];
          }
          if (route_ledger && !nets[ni].clock && ly.stop_gcell[s] != ly.stop_gcell[s2]) {
            const int a_tile = ly.track_gcell[t] + ly.stop_gcell[s], b_tile = ly.track_gcell[t] + ly.stop_gcell[s2];
            for (int tile = std::min(a_tile, b_tile); tile < std::max(a_tile, b_tile); tile += ly.horiz ? 1 : hints->cols) {
              // Crossing a fully reserved edge asks a waiting net to detour out of its row or column and back.
              if (!route_ledger->can_cross(ni, 2 * tile + !ly.horiz, false)) {
                step += 2.0f * float(ly.horiz ? hints->tile_h : hints->tile_w);
              }
            }
          }
          if (in_parts) {
            step += cross_price(ni, l, t, s2);
          } else if (relax_all && opt.neg_cross > 0 && crossed_owner(l, t, a2, ni) >= 0) {
            float h = 0;
            if (const auto it = neg_history.find(sid(l, t, s2)); it != neg_history.end()) {
              h = it->second;
            }
            step += float(opt.neg_cross * neg_pass) * (1.0f + h) * float(ly.pitch);
          }
          if (!sat_pen.empty()) {  // sat_window_repair: states earlier candidates used cost more
            if (const auto h = sat_pen.find(sid(l, t, s2)); h != sat_pen.end()) {
              step += h->second * float(ly.pitch);
            }
          }
          if (!history.empty()) {
            if (const auto h = history.find(sid(l, t, s2)); h != history.end()) {
              step += float(opt.hist_cost) * h->second * float(ly.pitch);
            }
          }
          if (guard_on && l <= 1) {
            if (const float pw = landing_weight(l, t, a, a2, ni); pw > 0) {
              step += float(opt.pin_guard) * pw * float(ly.pitch);
            }
          }
          if (l <= 1 && !tile_cost.empty()) {
            step *= tile_cost[tile_of(x2, y2)];
          }
          if (l <= 1 && use_cell_cost) {
            if (const int cu = cell_unrouted[cbin_of(x2, y2)]; cu > 0) {
              const bool near_src = x2 >= src_xl - 3 * site && x2 <= src_xh + 3 * site && y2 >= src_yl - row_h / 2 && y2 <= src_yh + row_h / 2;
              const bool near_goal = x2 >= goal.xl - 3 * site && x2 <= goal.xh + 3 * site && y2 >= goal.yl - row_h / 2 && y2 <= goal.yh + row_h / 2;
              if (!near_src && !near_goal) {
                step *= float(1.0 + opt.cell_cost * double(std::min(cu, 4)));
              }
            }
          }
          if (prefer_space && beside_protected_run(ni, l, t, std::min(a, a2), std::max(a, a2))) {
            // Spend at most a layer change and back on the preference.
            prefer_until = std::min(prefer_until, priority + 2 * (via_cost + ly.pitch));
            deferred.push_back({next_id, id, g + step, l, x2, y2, n.entry, n.fl, n.fh, t, s, s2});
          } else {
            push(next_id, l, g + step, id, x2, y2, n.entry, n.fl, n.fh, t, s, s2);
          }
        }
        if (const float vf = min_via_f(l, t, s, x, y, g); std::isfinite(vf)) {
          pq.push({vf, index, id | via_phase});
        }
        continue;
      }
      for (int d : {-1, 1}) {
        const int l2 = l + d;
        if (l2 < 0 || l2 >= int(L.size())) {
          continue;
        }
        const int t2 = d > 0 ? ly.stop_up[s] : ly.stop_dn[s];
        const int s2 = d > 0 ? ly.tk_up[t] : ly.tk_dn[t];
        if (t2 < 0 || s2 < 0) {
          continue;
        }
        // A via resets the run length. An equal or cheaper arrival at this state already
        // dominates the move, including its free-range and path-clearance checks.
        const int64_t next_id = run_key(sid(l2, t2, s2), 0);
        if (next_id == n.parent) {
          continue;
        }
        const float next_g = g + via_cost + cross_price(ni, l2, t2, s2);
        if (const Node* reached = node.find(next_id); reached && reached->g <= next_g) {
          continue;
        }
        const int k = std::max(l, l2);  // cut layer index: V(k+1) joins L[k-1] and L[k]
        if (!cut_ok(k, x, y, ni)) {
          continue;
        }
        if (std::abs(a - n.entry) <= clash_reach) {  // the path's own recent cuts on this cut layer; none this far into a run
          bool clash = false;
          int64_t at = id;
          int la = l, xa = x, ya = y;
          int64_t pa = n.parent;
          for (int step = 0; step < 16 && !clash; ++step) {
            if (pa < 0) {  // the source state: the via of the pin access the commit will take sits here
              for (const auto& c : src) {
                if (sid(c.L, c.t, c.s) == (at & id_mask) && cand_ok(ni, c)) {
                  if (c.cut == k && (c.x != x || c.y != y)) {
                    const auto& cl = CL[k];
                    const int64_t dx = std::max(0, std::abs(c.x - x) - 2 * cl.hx), dy = std::max(0, std::abs(c.y - y) - 2 * cl.hy);
                    clash = dx * dx + dy * dy < int64_t(cl.space) * cl.space;
                  }
                  clash = clash || (c.cut >= 0 && pads_notch(c.cut, c.x, c.y, k, x, y)) || jog_notch(c, k, x, y);
                  clash = clash || (c.cut >= 0 && cross_cuts && own_cross_clash(c.cut, c.x, c.y, k, x, y));
                  break;
                }
              }
              break;
            }
            if (std::abs(xa - x) + std::abs(ya - y) > clash_reach) {
              break;
            }
            const auto& prev = *node.find(pa);
            const int lb = prev.layer;
            if (la != lb && std::max(la, lb) == k && (xa != x || ya != y)) {
              const auto& c = CL[k];
              const int64_t dx = std::max(0, std::abs(xa - x) - 2 * c.hx), dy = std::max(0, std::abs(ya - y) - 2 * c.hy);
              clash = dx * dx + dy * dy < int64_t(c.space) * c.space;
            }
            clash = clash || (la != lb && pads_notch(std::max(la, lb), xa, ya, k, x, y));
            clash = clash || (la != lb && cross_cuts && own_cross_clash(std::max(la, lb), xa, ya, k, x, y));
            at = pa;
            pa = prev.parent;
            la = lb;
            xy(lb, prev.track, node_stop(at, prev), xa, ya);
          }
          if (clash) {
            continue;
          }
        }
        int gl, gh;
        const int a2 = L[l2].stops[s2];
        // The landing on the new layer carries this via: down from it when the path went up, up from it otherwise.
        if (!free_range(l2, t2, ni, a2, gl, gh) || gh - gl + 2 * L[l2].ext < (d > 0 ? L[l2].minlen_dn : L[l2].minlen_up)) {
          continue;
        }
        float cost = next_g;
        if (guard_on && opt.clock_stage && l2 <= 1) {
          cost += float(opt.pin_guard) * landing_weight(l2, t2, a2, a2, ni) * float(L[l2].pitch);
        }
        push(next_id, l2, cost, id, x, y, a2, gl, gh, t2, s2, s2);
      }
    }
    return false;
  }

  bool cand_ok(int ni, const Cand& c, bool* already_owned = nullptr) const {
    int fl, fh;
    return cand_clearance(ni, c, fl, fh, already_owned);
  }
  bool cand_clearance(int ni, const Cand& c, int& fl, int& fh, bool* already_owned = nullptr) const {
    const int a = L[c.L].stops[c.s];
    if (!free_range(c.L, c.t, ni, a, fl, fh)) {
      return false;
    }
    const int at = L[c.L].horiz ? c.x : c.y;
    if (at < fl || at > fh || (c.cut >= 0 && !cut_ok(c.cut, c.x, c.y, ni, already_owned))) {
      return false;
    }
    return c.jog == 0 || jog_ok(ni, c);
  }
  unsigned mark_layers = 0;
  Window mark_box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
  std::vector<int64_t> tree_sids;
  void clear_marks() {
    mark.clear();
    mark_layers = 0;
    mark_box = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    tree_sids.clear();
  }
  void mark_state(int l, int t, int s) {
    const int64_t id = sid(l, t, s);
    auto& mv = mark.at(id);
    if (mv) {
      return;
    }
    mv = 1;
    mark_layers |= (1u << l);
    int x, y;
    xy(l, t, s, x, y);
    mark_box.xl = std::min(mark_box.xl, x);
    mark_box.xh = std::max(mark_box.xh, x);
    mark_box.yl = std::min(mark_box.yl, y);
    mark_box.yh = std::max(mark_box.yh, y);
    if (tree_sids.size() < 512) {
      tree_sids.push_back(id);
    }
  }
  bool in_unconn_own(int ni, int l, int t, int pos) const {
    const int m = L[l].e2e + L[l].ext - 1;
    for (const auto& o : own[ni]) {
      if (o.l == l && o.t == t && !nets[ni].pins[o.pin].conn && pos >= o.lo - m && pos <= o.hi + m) {
        return true;
      }
    }
    return false;
  }
  void mark_net(int ni) {
    clear_marks();
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      const int m = ly.e2e + ly.ext - 1;
      for (int t : tracks_for(ni, l)) {
        for (const auto& s : ly.tr[t].s) {
          if (s.net == ni) {  // a piece this close is merged by R1, so reaching it already connects
            auto s0 = std::lower_bound(ly.stops.begin(), ly.stops.end(), s.lo - m);
            for (; s0 != ly.stops.end() && *s0 <= s.hi + m; ++s0) {
              if (!in_unconn_own(ni, int(l), t, *s0)) {
                mark_state(int(l), t, int(s0 - ly.stops.begin()));
              }
            }
          }
        }
      }
    }
  }
  // Relaxed unweighted BFS from `starts` (ignoring search window, self-cut-clash and ban): if the whole connected
  // component of legal track/via states has fewer than `limit` states and none is in `goals`, no retry can ever connect.
  size_t pocket_last = 0;
  size_t pocket_seen_count() const { return pocket_last; }
  // The nets whose metal closes the region the last pocket test explored, on every layer it reached, by how often
  // they bounded it. Rip-up takes them when a pin is closed off: the metal near the pin is not always what closes it
  // (a free met2 column whose via up lands on taken met3).
  std::map<int, int> pocket_owners;
  // Places that closed a region off (opt.hist_cost): the stop where the closing metal starts, per layer and track. A
  // failed pocket test adds one to each; every later search pays for crossing them, so a ripped net does not come back
  // to the same spot and close the region again (the history of negotiated routing, without shared tracks).
  std::vector<int64_t> pocket_cells;
  std::unordered_map<int64_t, float> history;
  void note_cell(int l, int t, int at) {
    if (opt.hist_cost <= 0) {
      return;
    }
    const auto& st = L[l].stops;
    auto it = std::lower_bound(st.begin(), st.end(), at);
    if (it == st.end()) {
      --it;
    }
    pocket_cells.push_back(sid(l, t, int(it - st.begin())));
  }
  void note_bounds(int l, int t, int ni, int a) {
    const auto& T = L[l].tr[t].s;
    auto it = std::upper_bound(T.begin(), T.end(), a, [](int v, const Seg& s) { return v < s.lo; });
    for (auto r = it; r != T.end(); ++r) {
      if (r->net != ni && !own_keep(r->net, ni)) {
        if (r->net >= 0) {
          ++pocket_owners[r->net];
          note_cell(l, t, r->lo);
        }
        break;
      }
    }
    for (auto l2 = it; l2 != T.begin();) {
      --l2;
      if (l2->net != ni && !own_keep(l2->net, ni)) {
        if (l2->net >= 0) {
          ++pocket_owners[l2->net];
          note_cell(l, t, l2->hi);
        }
        break;
      }
    }
  }
  void add_history() {
    std::sort(pocket_cells.begin(), pocket_cells.end());
    pocket_cells.erase(std::unique(pocket_cells.begin(), pocket_cells.end()), pocket_cells.end());
    for (const auto id : pocket_cells) {
      history[id] += 1.0f;
    }
    stat["history_cells"] = int64_t(history.size());
  }
  std::vector<int> pocket_owner_list(int ni) const {
    std::vector<std::pair<int, int>> v;
    for (const auto& [n, hits] : pocket_owners) {
      if (n != ni && !nets[n].clock && nets[n].routed) {
        v.emplace_back(-hits, n);
      }
    }
    std::sort(v.begin(), v.end());
    std::vector<int> out;
    for (const auto& [h, n] : v) {
      out.push_back(n);
    }
    return out;
  }
  bool pocket_trapped(int ni, const std::vector<int64_t>& starts, const Id_map<uint8_t>& goals, int limit = 256) {
    pocket_last = 0;
    pocket_owners.clear();
    pocket_cells.clear();
    if (starts.empty()) {
      return true;
    }
    if (int(starts.size()) >= limit) {
      return false;
    }
    pocket_seen.clear();
    std::vector<int64_t> q;
    q.reserve(size_t(limit));
    for (int64_t id : starts) {
      if (goals.has(id)) {
        return false;
      }
      if (!pocket_seen.has(id)) {
        pocket_seen.at(id) = 1;
        q.push_back(id);
      }
    }
    for (size_t head = 0; head < q.size() && int(q.size()) < limit; ++head) {
      int l, t, s;
      unsid(q[head], l, t, s);
      const auto& ly = L[l];
      const int a = ly.stops[s];
      int fl, fh;
      if (!free_range(l, t, ni, a, fl, fh)) {
        continue;
      }
      note_bounds(l, t, ni, a);
      for (int d : {-1, 1}) {
        const int s2 = s + d;
        if (s2 < 0 || s2 >= int(ly.stops.size()) || ly.stops[s2] < fl || ly.stops[s2] > fh) {
          continue;
        }
        const int64_t id2 = sid(l, t, s2);
        if (goals.has(id2)) {
          return false;
        }
        if (!pocket_seen.has(id2)) {
          pocket_seen.at(id2) = 1;
          q.push_back(id2);
          if (int(q.size()) >= limit) {
            return false;
          }
        }
      }
      int x, y;
      xy(l, t, s, x, y);
      for (int d : {-1, 1}) {
        const int l2 = l + d;
        if (l2 < 0 || l2 >= int(L.size())) {
          continue;
        }
        const int t2 = d > 0 ? ly.stop_up[s] : ly.stop_dn[s];
        const int s2 = d > 0 ? ly.tk_up[t] : ly.tk_dn[t];
        int gl, gh;
        if (t2 < 0 || s2 < 0 || !cut_ok(std::max(l, l2), x, y, ni)) {
          continue;
        }
        if (!free_range(l2, t2, ni, L[l2].stops[s2], gl, gh)) {
          note_bounds(l2, t2, ni, L[l2].stops[s2] - 1);  // the via lands on metal: whoever holds it closes this way out
          const auto& T = L[l2].tr[t2].s;
          const int at = L[l2].stops[s2];
          auto it = std::upper_bound(T.begin(), T.end(), at, [](int v, const Seg& sg) { return v < sg.lo; });
          if (it != T.begin() && (it - 1)->hi >= at && (it - 1)->net >= 0 && (it - 1)->net != ni) {
            pocket_owners[(it - 1)->net] += 2;
            if (opt.hist_cost > 0) {
              pocket_cells.push_back(sid(l2, t2, s2));
            }
          }
          continue;
        }
        if (gh - gl + 2 * L[l2].ext < (d > 0 ? L[l2].minlen_dn : L[l2].minlen_up)) {
          continue;
        }
        const int64_t id2 = sid(l2, t2, s2);
        if (goals.has(id2)) {
          return false;
        }
        if (!pocket_seen.has(id2)) {
          pocket_seen.at(id2) = 1;
          q.push_back(id2);
          if (int(q.size()) >= limit) {
            return false;
          }
        }
      }
    }
    pocket_last = q.size();
    return int(q.size()) < limit;
  }
  // Whether a wire of the net on this track can change to a layer above or below it within `reach` of `at`.
  bool changes_layer(int ni, int l, int t, int at, int reach) const {
    const auto& ly = L[l];
    int lo, hi;
    if (!free_range(l, t, ni, at, lo, hi)) {
      return false;
    }
    for (auto st = std::lower_bound(ly.stops.begin(), ly.stops.end(), std::max(lo, at - reach)); st != ly.stops.end() && *st <= std::min(hi, at + reach);
         ++st) {
      const int s = int(st - ly.stops.begin());
      int x, y;
      xy(l, t, s, x, y);
      for (int d : {-1, 1}) {
        const int l2 = l + d;
        if (l2 < 0 || l2 >= int(L.size())) {
          continue;
        }
        const int t2 = d > 0 ? ly.stop_up[s] : ly.stop_dn[s], s2 = d > 0 ? ly.tk_up[t] : ly.tk_dn[t];
        int from, to;
        if (t2 >= 0 && s2 >= 0 && cut_ok(std::max(l, l2), x, y, ni) && free_range(l2, t2, ni, L[l2].stops[s2], from, to)
            && to - from + 2 * L[l2].ext >= (d > 0 ? L[l2].minlen_dn : L[l2].minlen_up)) {
          return true;
        }
      }
    }
    return false;
  }
  // Flat storage avoids reserving a full mask's worth of track sets for every net.
  std::vector<std::set<int>> touched;
  void resize_touched() { touched.resize(nets.size() * L.size()); }
  std::set<int>& tracks_for(size_t net, size_t layer) { return touched[net * L.size() + layer]; }
  const std::set<int>& tracks_for(size_t net, size_t layer) const { return touched[net * L.size() + layer]; }
  struct Comp_info {
    bool movable = false, clock_sink = false, fixed_wire = false, shared_tracks = false;
    int moves = 0, x0 = 0, y0 = 0, w = 0, macro_w = 0;
    std::vector<std::pair<int, int>> pins;  // net, pin index
    bool settled = true, reserved = false;
    bool flipped = false;  // mirrored about its vertical axis against the orientation of its row
    int reserve_tries = 0;
    int settled_by = -1;                           // the net whose route settled the cell (joint choice)
    std::vector<std::pair<int, int>> joint_tried;  // sites (x, y) a joint retry already left
    int gx = 0, gy = 0;                            // pose of the input DEF
  };
  std::vector<Comp_info> cinfo;
  std::map<int, std::vector<int>> row_cells;  // row y -> components by x
  std::map<int, std::pair<int, int>> row_span;
  std::set<int> pinned;
  std::vector<Ann_place> def_place;
  std::map<int, ph::Orientation> row_orient;
  std::map<std::string, std::set<int>, std::less<>> foreign_rows;  // master -> rows of a site it does not have
  std::vector<int> row_ys;
  std::map<int, std::vector<int>> plan;  // row y -> every cell of the row in left-to-right order, placed or not
  std::vector<int> plan_pos, plan_y;
  std::vector<std::vector<Via_rec>> resv;  // per net: vias of reserved pads
  std::unordered_map<std::string, int> pin_net;

  // Turn a state path into wires and vias. `first` and `last` are the pin candidates at its ends, if any.
  struct Run {
    int l, t, lo, hi;
  };
  // The wires and vias of a search path (target first), with those of the pin accesses at its ends.
  void path_runs(const std::vector<int64_t>& path, const Cand* first, const Cand* last, std::vector<Run>& runs, std::vector<Via_rec>& vias) const {
    int pl = -1, pt = -1;
    for (const auto id : path) {
      int l, t, s;
      unsid(id, l, t, s);
      const int a = L[l].stops[s];
      if (l == pl && t == pt) {
        runs.back().lo = std::min(runs.back().lo, a);
        runs.back().hi = std::max(runs.back().hi, a);
      } else {
        if (pl >= 0) {
          int x, y;
          xy(l, t, s, x, y);
          vias.push_back({std::max(l, pl), x, y});
        }
        runs.push_back({l, t, a, a});
        pl = l;
        pt = t;
      }
    }
    const auto join_pin = [&](const Cand* pin, Run& run) {
      if (pin) {
        const int at = L[run.l].horiz ? pin->x : pin->y;
        run.lo = std::min(run.lo, at);
        run.hi = std::max(run.hi, at);
        if (pin->cut >= 0) {
          vias.push_back({pin->cut, pin->x, pin->y});
        }
      }
    };
    if (!runs.empty()) {
      join_pin(first, runs.back());
      join_pin(last, runs.front());
    }
  }
  bool commit(int ni, const std::vector<int64_t>& path, const Cand* first, const Cand* last, Undo& undo) {
    auto& net = nets[ni];
    std::vector<Run> runs;
    std::vector<Via_rec> vias;
    path_runs(path, first, last, runs, vias);
    for (size_t i = 0; i < vias.size(); ++i) {
      const auto& v = vias[i];
      bool already_owned = false;
      if (!cut_ok(v.cl, v.x, v.y, ni, &already_owned)) {
        ++stat["reject_cut_" + CL[v.cl].name];
        if (opt.explain > 0 && stat["reject_cut_explained"]++ < 12) {
          std::cerr << "commit of " << nets[ni].name << " rejects " << CL[v.cl].name << " at " << v.x << ',' << v.y << ": " << cut_why(v.cl, v.x, v.y, ni)
                    << "; path vias";
          for (const auto& pv : vias) {
            std::cerr << ' ' << CL[pv.cl].name << '@' << pv.x << ',' << pv.y;
          }
          std::cerr << " runs";
          for (const auto& r : runs) {
            std::cerr << ' ' << L[r.l].name << ':' << L[r.l].tc[r.t] << '[' << r.lo << ',' << r.hi << ']';
          }
          std::cerr << '\n';
        }
        for (const auto& r : runs) {  // forbid the runs that meet at this cut
          const int c = L[r.l].horiz ? v.x : v.y, tcoord = L[r.l].horiz ? v.y : v.x;
          if (L[r.l].tc[r.t] == tcoord && r.lo <= c && c <= r.hi && (r.l == v.cl || r.l + 1 == v.cl)) {
            ban_run(r.l, r.t, c, c);
          }
        }
        return false;
      }
      if (already_owned) {
        continue;  // Two branches can meet at one via. Its original owner handles rip-up.
      }
      add_cut(v.cl, v.x, v.y, provisional);  // provisional owner so the path checks against itself
      undo.cuts.push_back(v);
    }
    for (const auto& r : runs) {
      // The vias of this path on the run: their pads count toward its minimum area.
      const auto& ly = L[r.l];
      int min = ly.minlen;
      if (ly.minlen_dn < ly.minlen || ly.minlen_up < ly.minlen) {
        for (const auto& v : vias) {
          const int c = ly.horiz ? v.x : v.y, tcoord = ly.horiz ? v.y : v.x;
          if (ly.tc[r.t] == tcoord && r.lo <= c && c <= r.hi) {
            min = std::min(min, v.cl == r.l ? ly.minlen_dn : v.cl == r.l + 1 ? ly.minlen_up : ly.minlen);
          }
        }
      }
      if (!place(r.l, r.t, r.lo - ly.ext, r.hi + ly.ext, ni, undo, min)) {
        ban_run(r.l, r.t, r.lo, r.hi);
        return false;
      }
      if (ly.wide_pad) {  // the run as placed (merged with the net's own metal, lengthened to its minimum) beside pads
        const auto& T = ly.tr[r.t].s;
        auto it = std::upper_bound(T.begin(), T.end(), r.lo, [](int v, const Seg& sg) { return v < sg.lo; });
        if (it != T.begin() && (--it)->net == ni && !wire_clear_of_pads(r.l, r.t, it->lo, it->hi, ni)) {
          ++stat["reject_wide_pad_run"];
          ban_run(r.l, r.t, r.lo, r.hi);
          return false;
        }
      }
    }
    // A jogged access holds its via's track over the pad, and its piece across the tracks has to fit.
    for (const Cand* c : {first, last}) {
      if (!c || c->jog == 0) {
        continue;
      }
      const int at = L[0].horiz ? c->x : c->y, half = jog_pad_half();
      // Reserve the crossing on the intermediate track in the same
      // transaction. A later run on that track must see the jog.
      const int mid = L[0].w / 2;
      if (!place(0, c->t - c->jog, at - half, at + half, ni, undo, 2 * half)
          || (std::abs(c->jog) == 2 && !place(0, c->t - c->jog / 2, at - mid, at + mid, ni, undo, 2 * mid)) || !rect_clear(0, jog_bar(*c, ni), ni)) {
        ++stat["reject_jog"];
        // The landing can be between stops. Forbid the actual search
        // state, or we rediscover the same rejected jog on every retry.
        ban.at(sid(0, c->t, c->s)) = 1;
        return false;
      }
    }
    for (const Cand* c : {first, last}) {
      if (c && c->jog != 0) {
        const auto bar = jog_bar(*c, ni);
        pad_metal(0, bar, true);
        net.bars.push_back(bar);
        tracks_for(ni, 0).insert(c->t - c->jog);
        if (std::abs(c->jog) == 2) {
          tracks_for(ni, 0).insert(c->t - c->jog / 2);
          ++stat["pin_jogs_two_tracks"];
        }
        ++stat["pin_jogs"];
      }
    }
    for (const auto& v : undo.cuts) {
      del_cut(v.cl, v.x, v.y, provisional);
      add_cut(v.cl, v.x, v.y, ni);
      net.vias.push_back(v);
    }
    undo.cuts.clear();
    for (const auto& r : runs) {
      tracks_for(ni, r.l).insert(r.t);
    }
    return true;
  }

  void ban_run(int l, int t, int lo, int hi) {
    const auto& ly = L[l];
    auto s0 = std::lower_bound(ly.stops.begin(), ly.stops.end(), lo);
    for (; s0 != ly.stops.end() && *s0 <= hi; ++s0) {
      ban.at(sid(l, t, int(s0 - ly.stops.begin()))) = 1;
    }
  }
  std::vector<std::vector<std::pair<int, int>>> keep_tracks;  // per net: layer and track of its keep-outs
  // Keep the tracks next to the long wires of a critical net empty where they still are: less coupling, at the price
  // of two tracks per wire. A later net sees the keep-out as an obstacle; the owner itself may still use it.
  void keep_space(int ni, int from_layer) {
    int64_t kept = 0, wanted = 0;
    for (size_t l = size_t(from_layer); l < L.size(); ++l) {
      const auto& ly = L[l];
      for (int t : tracks_for(ni, l)) {
        std::vector<std::pair<int, int>> mine;
        for (const auto& sg : ly.tr[t].s) {
          if (sg.net == ni && sg.hi - sg.lo >= 8 * ly.pitch) {
            mine.emplace_back(sg.lo, sg.hi);
          }
        }
        for (const auto& [lo, hi] : mine) {
          for (int u : {t - 1, t + 1}) {
            if (!adjacent(int(l), t, u)) {
              continue;
            }
            wanted += hi - lo;
            auto& T = L[l].tr[u].s;
            int at = lo;
            std::vector<Seg> add;
            for (const auto& sg : T) {  // the free stretches of [lo, hi], an end-to-end spacing away from what is there
              if (sg.hi < lo - ly.e2e || sg.lo > hi + ly.e2e) {
                continue;
              }
              if (sg.lo - ly.e2e - at >= ly.minlen) {
                add.push_back({at, sg.lo - ly.e2e, keep_of(ni)});
              }
              at = std::max(at, sg.hi + ly.e2e);
            }
            if (hi - at >= ly.minlen) {
              add.push_back({at, hi, keep_of(ni)});
            }
            for (const auto& k : add) {
              T.insert(std::lower_bound(T.begin(), T.end(), k.lo, [](const Seg& sg, int v) { return sg.lo < v; }), k);
              kept += k.hi - k.lo;
            }
            if (!add.empty()) {
              keep_tracks[ni].emplace_back(int(l), u);
            }
          }
        }
      }
    }
    stat["space_kept_nm"] += kept;
    stat["space_wanted_nm"] += wanted;
    stat["space_nets"] += 1;
  }
  int current_net = -1;  // the net the main loop is routing or repairing, for traces
  const char* rip_reason = "";
  // Count the selected routes as they change. A rip-up pass checks this after each original net
  // in its queue, and a full design can have hundreds of thousands of selected nets.
  int routed_selected = 0;
  void set_routed(Net& net, bool routed) {
    if (net.selected) {
      routed_selected += int(routed) - int(net.routed);
    }
    net.routed = routed;
  }
  void rip(int ni) {
    txn_net(ni);
    if (route_ledger) {
      route_ledger->release(ni, txn ? &txn->global_routes : nullptr);
    }
    if (anim_out && nets[ni].routed) {
      anim(std::format(R"({{"e":"rip","n":{},"why":"{}","for":{}}})", ni, rip_reason, current_net));
    }
    if (!opt.trace.empty() && nets[ni].name == opt.trace && nets[ni].routed) {
      std::cerr << "ripped " << nets[ni].name << " for " << (current_net >= 0 ? nets[current_net].name : std::string("-")) << " (" << rip_reason
                << ") pass_leftovers " << leftovers << " cpu " << int(cpu_s() - run_began) << '\n';
    }
    auto& net = nets[ni];
    net.victim = net.victim || (net.routed && leftovers);
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(ni, l)) {
        auto& T = L[l].tr[t].s;
        if (!L[l].protected_runs.empty()) {
          std::erase_if(L[l].protected_runs[t], [&](const Seg& s) { return s.net == ni; });
        }
        T.erase(std::remove_if(T.begin(), T.end(), [&](const Seg& s) { return s.net == ni; }), T.end());
      }
      tracks_for(ni, l).clear();
    }
    for (const auto& [kl, kt] : keep_tracks[ni]) {
      auto& T = L[kl].tr[kt].s;
      T.erase(std::remove_if(T.begin(), T.end(), [&](const Seg& sg) { return sg.net == keep_of(ni); }), T.end());
    }
    keep_tracks[ni].clear();
    for (const auto& k : pin_keeps[ni]) {  // the landings of its macro pins are kept again
      keep_piece(k.l, k.t, k.lo, k.hi, (k.lo + k.hi) / 2, ni);
    }
    for (const auto& v : net.vias) {
      del_cut(v.cl, v.x, v.y, ni);
    }
    net.vias.clear();
    for (const auto& bar : net.bars) {
      pad_metal(0, bar, false);
    }
    net.bars.clear();
    for (auto& p : net.pins) {
      p.used = -1;
      p.conn = false;
    }
    if (net.routed) {
      cell_grid_net(ni, 1);
      if (!net.gr_on && !net.skip && !gr_h.empty()) {
        gr_net(ni, 1);
        net.gr_on = true;
      }
    }
    set_routed(net, false);
    for (const auto& ts : own[ni]) {
      block(ts.l, ts.t, ts.lo, ts.hi, ni);
    }
    restore_esc_keeps(ni);
  }

  // Whether a wire of the layer's width may run across its direction with the spacing the router keeps.
  bool wrong_way_allowed(const Layer& ly) const {
    const auto& rules = tech.layers.at(ly.name).rules;
    const auto narrowest = rules.narrowest_wrong_way();
    return !(narrowest && ly.w < ph::rule_dbu(*narrowest, fp.dbu)) && !(rules.wrong_way_max_width && ly.w > ph::rule_dbu(*rules.wrong_way_max_width, fp.dbu))
           && std::ranges::none_of(rules.spacing, [&](const auto& s) { return s.wrong_direction && ly.spacing < ph::rule_dbu(s.distance, fp.dbu); });
  }
  // A port walled in on its own track (fixed metal beside the bar leaves no room for a via pad or for the wire to
  // leave) gets a jog: a piece across the layer's direction from the bar to the next track, with a landing there.
  // The jog is metal of the port from then on and is written with the net. At most two per port. A macro pin that can be
  // left only across the tracks has one from the start (side_pin_access).
  struct Jog {
    int net, pin, l, t, ta, at;  // from track t (-1: a macro pin) to the landing on track ta, at `at` along them
    int from;                    // the centre line of its end at the port or pin, across the tracks
  };
  std::vector<Jog> jogs;
  std::unordered_map<int, std::vector<size_t>> port_bridges;
  bool on_jog(int ni, int pi, const Cand& c) const {  // the landing is on the metal beside the pin or port, not in it
    const auto own_jogs = port_bridges.find(ni);
    return own_jogs != port_bridges.end() && std::ranges::any_of(own_jogs->second, [&](size_t i) {
             return jogs[i].pin == pi && jogs[i].l == c.L && jogs[i].ta == c.t;
           });
  }
  bool port_jog(int ni, int pi) {
    const auto made = std::count_if(jogs.begin(), jogs.end(), [&](const Jog& j) { return j.net == ni && j.pin == pi; });
    if (made >= 2) {
      return false;
    }
    const auto bars = own[ni];  // copy: the jog adds to it
    for (const auto& o : bars) {
      if (o.pin != pi) {
        continue;
      }
      auto& ly = L[o.l];
      const auto& rules = tech.layers.at(ly.name).rules;
      if (!wrong_way_allowed(ly)) {
        ++stat["port_jogs_wrong_direction_rule"];
        continue;
      }
      if (ly.rect_only) {
        // A jog between the bar and the landing on the next track forms a nonrectangular polygon. On a RECTONLY layer,
        // leave the port to rip-up repair.
        ++stat["port_jogs_rect_only"];
        continue;
      }
      for (int ta : {o.t + 1, o.t - 1}) {
        if (ta < 0 || ta >= int(ly.tc.size()) || std::abs(ly.tc[ta] - ly.tc[o.t]) > ly.pitch) {
          continue;
        }
        // A second bridge to the same adjacent track can close a sliver of
        // empty space between the two bars. Try a different escape instead.
        if (!rules.min_enclosed_area.empty() && std::ranges::any_of(jogs, [&](const Jog& j) {
              return j.net == ni && j.pin == pi && j.l == o.l && std::min(j.t, j.ta) == std::min(o.t, ta);
            })) {
          continue;
        }
        auto s = std::lower_bound(ly.stops.begin(), ly.stops.end(), o.lo + ly.w / 2);
        for (; s != ly.stops.end() && *s <= o.hi - ly.w / 2; ++s) {
          const int at = *s;
          if (std::any_of(jogs.begin(), jogs.end(), [&](const Jog& j) { return j.net == ni && j.l == o.l && j.at == at; })) {
            continue;
          }
          Undo u;
          int lo = 0, hi = 0;
          bool ok = place(o.l, ta, at - ly.w / 2, at + ly.w / 2, ni, u);
          if (ok) {
            ok = false;
            for (const auto& sg : ly.tr[ta].s) {
              if (sg.net == ni && sg.lo <= at && at <= sg.hi) {
                lo = sg.lo;
                hi = sg.hi;
                ok = true;
              }
            }
          }
          restore(u);
          if (!ok) {
            continue;
          }
          // A port jog stays with the terminal across rip-ups. Check the off-track
          // bridge itself, in addition to the landing interval tested by place().
          const int a = std::min(ly.tc[o.t], ly.tc[ta]) - ly.w / 2;
          const int b = std::max(ly.tc[o.t], ly.tc[ta]) + ly.w / 2;
          const Cut bridge = ly.horiz ? Cut{at - ly.w / 2, a, at + ly.w / 2, b, ni} : Cut{a, at - ly.w / 2, b, at + ly.w / 2, ni};
          if (!rect_clear(o.l, bridge, ni)) {
            ++stat["port_jogs_pad_blocked"];
            continue;
          }
          if (route_ledger && ledger_binds() && !nets[ni].clock) {
            // A waiting net may have to detour. Probe that negotiation, then
            // restore all reservations until the complete route is committed.
            using Ledger = livehd::gcell::Route_ledger;
            Ledger::Path trial;
            const auto add_crossings = [&](bool vertical, int across, int start, int end) {
              const auto tile = [&](int v) { return vertical ? hint_tile(across, v) : hint_tile(v, across); };
              const int last = tile(end);
              for (int g = tile(start); g < last; g += vertical ? hints->cols : 1) {
                trial.push_back(2 * g + vertical);
              }
            };
            add_crossings(ly.horiz, at, a, b);
            add_crossings(!ly.horiz, ly.tc[ta], lo, hi);
            if (!trial.empty()) {
              const auto& path = route_ledger->path(ni);
              trial.insert(trial.end(), path.begin(), path.end());
              Ledger::Journal journal;
              const bool fits = route_ledger->request(ni, std::move(trial), &journal);
              route_ledger->restore(journal);
              if (!fits) {
                ++stat["port_jogs_capacity_blocked"];
                continue;
              }
            }
          }
          block(o.l, ta, lo, hi, ni);
          own[ni].push_back({ni, o.l, ta, lo, hi, pi});
          Cand cd;
          cd.L = o.l;
          cd.t = ta;
          cd.s = int(s - ly.stops.begin());
          xy(cd.L, cd.t, cd.s, cd.x, cd.y);
          nets[ni].pins[pi].cands.push_back(cd);
          port_bridges[ni].push_back(jogs.size());
          jogs.push_back({ni, pi, o.l, o.t, ta, at, ly.tc[o.t]});
          ++stat["port_jogs"];
          return true;
        }
      }
    }
    return false;
  }

  struct Steiner_entry {
    int pin;     // the net's pin, or -1 for a Steiner point
    int parent;  // entry toward the driver, -1 for the driver itself
    int x, y;
  };
  struct Steiner_cached {
    uint64_t key = 0;
    std::vector<Steiner_entry> entries;  // driver first, every entry after its parent; empty: no tree
  };
  std::unordered_map<int, Steiner_cached> steiner_cache;
  // Only failed broadcasts allocate history. Pin indices survive cell moves and tree rebuilds.
  std::unordered_map<int, std::vector<int>> retry_sinks;
  bool route_net(int ni) {
    auto& net = nets[ni];
    const size_t n = net.pins.size();
    if (net.held) {  // the clock stage routes no held net, whatever queued it
      net.fail_why = "held";
      return false;
    }
    const int retry_pin = (net.fail_why == "pocket-blocked" || net.fail_why == "source-blocked") ? net.fail_pin : -1;
    const int retry_other = net.fail_other;
    // The two ends may have very different escape costs. After a budget
    // failure, start at the former goal once before trying the sink again.
    const bool reverse_pair = !dry_run && n == 2 && net.fail_why == "budget" && net.fail_pin == 1;
    net.fail_pocket_owners.clear();
    net.fail_pin = -1;
    net.fail_other = -1;
    net.fail_cell = -1;
    net.trapped_port = -1;
    net.fail_why.clear();
    for (size_t i = 0; i < n; ++i) {  // route-first: a cell takes its site when the first net needs it
      const int c = net.pins[i].comp;
      if (c >= 0 && !cinfo[c].settled && !settle(c, ni)) {
        net.failed = true;
        net.fail_why = "no-site";
        net.fail_cell = c;
        return false;
      }
    }
    for (size_t i = 0; i < n; ++i) {
      if (net.pins[i].cands.empty()) {
        net.fail_pin = int(i);
        net.failed = true;
        net.fail_why = "no-candidates";
        return false;
      }
    }
    // Routing the ancestors of a trapped sink cannot remove foreign metal from its landing tracks.
    // Check the current geometry after seating cells, since a move or a rip may have freed the sink.
    if (opt.retry_failed_branch && !dry_run && !leave_open && retry_pin > 0 && size_t(retry_pin) < n && n > 2) {
      const auto& sink = net.pins[retry_pin];
      if (std::ranges::none_of(sink.cands, [&](const Cand& c) {
            int lo, hi;
            return free_range(c.L, c.t, ni, L[c.L].stops[c.s], lo, hi);
          })) {
        net.failed = true;
        net.fail_why = "source-blocked";
        net.fail_pin = retry_pin;
        net.fail_other = retry_other;
        ++stat["blocked_sink_retries_skipped"];
        return false;
      }
    }
    // Steiner routing (opt.steiner, user 2026-11-29): the net is routed along its Steiner tree on the pin positions,
    // edge by edge from the driver outward: 1 timing_steiner_topology (Prim-Dijkstra alpha 0.3, shared edges), 2 FLUTE.
    // A Steiner point with three or more branches is a target of its own: it joins the net as a temporary pin whose
    // landings are the free states at its position, the trunk reaches it first and its branches then start from it. A
    // point without a free state, or one the trunk cannot reach, is skipped and its branches hang from its parent.
    // Route-first bound to the global route (opt.gcell_bind): the search stays in the net's gcells, plus the gcells of
    // its pins and their landings (a pin whose landing is across a gcell border must still start), widened by
    // gcell_margin. A net the global router could not route, or routed over an edge's limit, is not bound.
    bool hint_net = false;
    Window hint_box{0, 0, 0, 0};
    // When a ledger is present, a repair keeps every window in the guide. The guide can hold no legal path (it ends at the
    // border of the gcell grid, and other nets fill it), so after one such failure only the first window is bound, until the
    // net routes. The request of the final path keeps the edge capacities either way.
    const bool guided_repair = route_ledger && !opt.recovery_only && opt.gcell_bind && leftovers && !net.guide_failed;
    const bool tube_try = guided_repair || (hints && opt.gcell_bind && leftovers && !opt.recovery_only && opt.leftover_tube > 0);
    const int bind_margin = tube_try && opt.leftover_tube > 0 ? opt.leftover_tube : opt.gcell_margin;
    bool tube_net = false;
    if (hint_binding() || tube_try) {
      const auto* hn = size_t(ni) < net_hint.size() ? net_hint[size_t(ni)] : nullptr;
      std::vector<int> reserved;
      if (route_ledger && hn && hn->kind == livehd::gcell::Hints::routed) {
        for (int edge : route_ledger->path(ni)) {
          reserved.push_back(edge / 2);
          reserved.push_back(edge / 2 + (edge % 2 ? hints->cols : 1));
        }
        std::sort(reserved.begin(), reserved.end());
        reserved.erase(std::unique(reserved.begin(), reserved.end()), reserved.end());
      }
      std::vector<int> extensions;
      bool stale = false;
      const bool usable = hn && hn->kind != livehd::gcell::Hints::unresolved && (hn->pressure <= 1.0001f || opt.gcell_bind_overflow);
      if (usable) {
        const int gc = hints->cols;
        for (size_t i = 0; i < n && !stale; ++i) {
          const int g = hint_tile(net.pins[i].cx, net.pins[i].cy);
          int bd = INT32_MAX, nearest = -1;
          for (const int q : reserved.empty() ? hn->gcells : reserved) {
            const int dist = std::max(std::abs(q % gc - g % gc), std::abs(q / gc - g / gc));
            if (dist < bd) {
              bd = dist;
              nearest = q;
            }
          }
          if (bd <= bind_margin + 1) {
            continue;
          }
          if (!route_ledger || nearest < 0) {
            stale = true;
          } else if (extend_pin_guide(ni, nearest, g, extensions)) {
            ++stat["gcell_pin_guide_extensions"];
          } else {
            // No free track near the guide. Search without it: the request of the final path still keeps every edge capacity.
            ++stat["gcell_pin_guide_rejections"];
            stale = true;
          }
        }
      }
      if (stale) {
        ++stat[tube_try ? "tube_unbound_stale" : "gcell_unbound_stale"];
      } else if (usable) {
        hint_mask_clear();
        for (int g : reserved.empty() ? hn->gcells : reserved) {
          hint_mask_add(g, bind_margin);
        }
        for (int g : extensions) {
          hint_mask_add(g, bind_margin);
        }
        for (size_t i = 0; i < n; ++i) {  // the pins; a Steiner point outside the guide is dropped below
          const auto& pp = net.pins[i];
          hint_mask_add(hint_tile(pp.cx, pp.cy), bind_margin);
          for (const auto& cd : pp.cands) {
            hint_mask_add(hint_tile(cd.x, cd.y), 0);
          }
        }
        (tube_try ? tube_net : hint_net) = true;
        hint_box = Window{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        for (int g : hint_set) {
          const int64_t gx = hints->x0 + int64_t(g % hints->cols) * hints->tile_w, gy = hints->y0 + int64_t(g / hints->cols) * hints->tile_h;
          hint_box.xl = int(std::min<int64_t>(hint_box.xl, gx));
          hint_box.yl = int(std::min<int64_t>(hint_box.yl, gy));
          hint_box.xh = int(std::max<int64_t>(hint_box.xh, gx + hints->tile_w));
          hint_box.yh = int(std::max<int64_t>(hint_box.yh, gy + hints->tile_h));
        }
        ++stat[tube_try ? "tube_bound_routes" : "gcell_bound_routes"];
        if (guided_repair && !dry_run) {
          net.guide_failed = true;  // until it routes
        }
      } else if (!tube_try) {
        ++stat[!hn ? "gcell_unbound_no_hint" : hn->kind == livehd::gcell::Hints::unresolved ? "gcell_unbound_unresolved" : "gcell_unbound_overflow"];
      }
    }
    struct Hint_off {
      bool& ref;
      ~Hint_off() { ref = false; }
    } hint_off{hint_on};
    const bool guide_required = hint_net || (tube_net && guided_repair);
    // Keep the bound net's Steiner tree. Search each connection along the global route's walk of gcells between its ends,
    // widened by gcell_margin. A box around the pins can cut off the walk.
    std::vector<int> guide_par, guide_depth;  // the walk from the driver's gcell, per gcell of the net
    const auto guide_local = [&](int g) {     // the net's gcell nearest to g, as an index into its gcell list
      const auto& G = net_hint[size_t(ni)]->gcells;
      const int gc = hints->cols;
      const auto it = std::lower_bound(G.begin(), G.end(), g);
      if (it != G.end() && *it == g) {
        return int(it - G.begin());
      }
      int best = -1, bd = INT32_MAX;
      for (size_t i = 0; i < G.size(); ++i) {
        const int d = std::abs(G[i] % gc - g % gc) + std::abs(G[i] / gc - g / gc);
        if (d < bd) {
          bd = d;
          best = int(i);
        }
      }
      return best;
    };
    if ((hint_net || tube_net) && !net_hint[size_t(ni)]->gcells.empty()) {
      const auto& G = net_hint[size_t(ni)]->gcells;
      const int gc = hints->cols;
      std::vector<int> bfs;
      guide_par.assign(G.size(), -1);
      guide_depth.assign(G.size(), -1);
      const int root = guide_local(hint_tile(net.pins[0].cx, net.pins[0].cy));
      guide_depth[size_t(root)] = 0;
      bfs.push_back(root);
      // the walk follows the global route's tree edges (a file without them: every pair of adjacent gcells)
      const auto& T = net_hint[size_t(ni)]->edges;
      std::vector<std::vector<int>> next(G.size());
      const auto at = [&](int g) {
        const auto it = std::lower_bound(G.begin(), G.end(), g);
        return it != G.end() && *it == g ? int(it - G.begin()) : -1;
      };
      for (size_t e = 0; e + 1 < T.size(); e += 2) {
        const int a = at(T[e]), b = at(T[e + 1]);
        if (a >= 0 && b >= 0) {
          next[size_t(a)].push_back(b);
          next[size_t(b)].push_back(a);
        }
      }
      for (size_t u = 0; T.empty() && u < G.size(); ++u) {
        const int g = G[u];
        for (const int q : {g % gc < gc - 1 ? g + 1 : -1, g + gc}) {
          if (const int v = q < 0 ? -1 : at(q); v >= 0) {
            next[u].push_back(v);
            next[size_t(v)].push_back(int(u));
          }
        }
      }
      for (size_t h = 0; h < bfs.size(); ++h) {
        const int u = bfs[h];
        for (const int v : next[size_t(u)]) {
          if (guide_depth[size_t(v)] < 0) {
            guide_depth[size_t(v)] = guide_depth[size_t(u)] + 1;
            guide_par[size_t(v)] = u;
            bfs.push_back(v);
          }
        }
      }
      // a gcell the tree does not reach (an endpoint the edges leave out) hangs from the nearest reached one
      for (size_t u = 0; u < G.size(); ++u) {
        if (guide_depth[u] >= 0) {
          continue;
        }
        int best = root, bd = INT32_MAX;
        for (size_t v = 0; v < G.size(); ++v) {
          const int d = std::abs(G[v] % gc - G[u] % gc) + std::abs(G[v] / gc - G[u] / gc);
          if (guide_depth[v] >= 0 && guide_par[v] != int(u) && d < bd && v != u) {
            bd = d;
            best = int(v);
          }
        }
        guide_par[u] = best;
        guide_depth[u] = guide_depth[size_t(best)] + 1;
      }
    }
    // the guide's way between two points: its length, and (box) the gcells it crosses
    const auto guide_walk = [&](int ax, int ay, int bx, int by, Window* box) {
      const auto& G = net_hint[size_t(ni)]->gcells;
      const int gc = hints->cols;
      const auto add = [&](int u) {
        if (!box) {
          return;
        }
        const int g = G[size_t(u)];
        const int gx = int(hints->x0 + int64_t(g % gc) * hints->tile_w), gy = int(hints->y0 + int64_t(g / gc) * hints->tile_h);
        box->xl = std::min(box->xl, gx);
        box->yl = std::min(box->yl, gy);
        box->xh = std::max(box->xh, gx + int(hints->tile_w));
        box->yh = std::max(box->yh, gy + int(hints->tile_h));
      };
      int u = guide_local(hint_tile(ax, ay)), v = guide_local(hint_tile(bx, by));
      add(u);
      add(v);
      int64_t length = 0;
      while (u != v) {
        int& deep = guide_depth[size_t(u)] >= guide_depth[size_t(v)] ? u : v;
        const int up = guide_par[size_t(deep)];
        if (up < 0) {
          break;
        }
        length += std::abs(G[size_t(up)] % gc - G[size_t(deep)] % gc) * hints->tile_w + std::abs(G[size_t(up)] / gc - G[size_t(deep)] / gc) * hints->tile_h;
        deep = up;
        add(deep);
      }
      return length;
    };
    // the window of a bound connection: the gcells of the guide's way between its ends, widened by gcell_margin
    const auto guide_window = [&](const Pin& from, const Pin& to, int64_t& length) {
      Window box{std::min(from.cx, to.cx), std::min(from.cy, to.cy), std::max(from.cx, to.cx), std::max(from.cy, to.cy)};
      length = guide_walk(from.cx, from.cy, to.cx, to.cy, &box);
      const int mw = int(hints->tile_w) * bind_margin, mh = int(hints->tile_h) * bind_margin;
      return Window{box.xl - mw, box.yl - mh, box.xh + mw, box.yh + mh};
    };
    // The global route's own tree, for a net whose Steiner tree goes another way than its guide: the walk over the
    // net's gcells from the driver's, cut back to the gcells that lead to a pin. Entries, driver first: the pins (in a
    // gcell with several, each joins the nearest one before it), and a Steiner point in every gcell where the walk
    // branches and no pin stands (at the median of its neighbours, kept inside the gcell).
    Steiner_cached guide_entries;
    const auto guide_tree_build = [&] {
      const auto& G = net_hint[size_t(ni)]->gcells;
      const int gc = hints->cols;
      std::vector<int> bfs(G.size());
      std::iota(bfs.begin(), bfs.end(), 0);
      std::ranges::stable_sort(bfs, {}, [&](int u) { return guide_depth[size_t(u)]; });
      const int root = bfs.front();
      std::vector<std::vector<int>> pins_at(G.size());
      std::vector<int> kids(G.size(), 0);  // branches below a gcell that lead to a pin
      std::vector<char> needed(G.size(), 0);
      needed[size_t(root)] = 1;
      for (size_t i = 1; i < n; ++i) {
        int u = guide_local(hint_tile(net.pins[i].cx, net.pins[i].cy));
        pins_at[size_t(u)].push_back(int(i));
        for (; !needed[size_t(u)]; u = guide_par[size_t(u)]) {
          needed[size_t(u)] = 1;
          ++kids[size_t(guide_par[size_t(u)])];
        }
      }
      const auto centre = [&](int u, int& x, int& y) {
        const int g = G[size_t(u)];
        x = int(hints->x0 + int64_t(g % gc) * hints->tile_w + hints->tile_w / 2);
        y = int(hints->y0 + int64_t(g / gc) * hints->tile_h + hints->tile_h / 2);
      };
      std::vector<std::array<int, 2>> pos(G.size(), {0, 0});
      std::vector<std::vector<std::array<int, 2>>> below(G.size());
      for (size_t h = bfs.size(); h-- > 0;) {
        const int u = bfs[h];
        if (!needed[size_t(u)]) {
          continue;
        }
        std::array<int, 2> at{0, 0};
        if (u == root) {
          at = {net.pins[0].cx, net.pins[0].cy};
        } else if (!pins_at[size_t(u)].empty()) {
          at = {net.pins[size_t(pins_at[size_t(u)].front())].cx, net.pins[size_t(pins_at[size_t(u)].front())].cy};
        } else if (kids[size_t(u)] >= 2) {
          auto pts = below[size_t(u)];
          int px = 0, py = 0;
          centre(guide_par[size_t(u)], px, py);
          pts.push_back({px, py});
          for (int a = 0; a < 2; ++a) {
            std::ranges::nth_element(pts, pts.begin() + pts.size() / 2, {}, [a](const auto& q) { return q[size_t(a)]; });
            at[size_t(a)] = pts[pts.size() / 2][size_t(a)];
          }
          const int g = G[size_t(u)];
          const int gx = int(hints->x0 + int64_t(g % gc) * hints->tile_w), gy = int(hints->y0 + int64_t(g / gc) * hints->tile_h);
          at[0] = std::clamp(at[0], gx, gx + int(hints->tile_w) - 1);
          at[1] = std::clamp(at[1], gy, gy + int(hints->tile_h) - 1);
        } else if (!below[size_t(u)].empty()) {
          at = below[size_t(u)].front();  // a pass-through gcell
        }
        pos[size_t(u)] = at;
        if (u != root) {
          below[size_t(guide_par[size_t(u)])].push_back(at);
        }
      }
      std::vector<int> entry_at(G.size(), -1);
      auto& E = guide_entries.entries;
      E.push_back({0, -1, net.pins[0].cx, net.pins[0].cy});
      for (const int u : bfs) {
        if (!needed[size_t(u)]) {
          continue;
        }
        int at = u == root ? 0 : entry_at[size_t(guide_par[size_t(u)])];
        if (u != root && pins_at[size_t(u)].empty() && kids[size_t(u)] >= 2) {
          E.push_back({-1, at, pos[size_t(u)][0], pos[size_t(u)][1]});
          at = int(E.size()) - 1;
        }
        // the gcell's pins, nearest to what is already in first; each joins the nearest entry of this gcell
        std::vector<int> here{at}, left = pins_at[size_t(u)];
        while (!left.empty()) {
          size_t bi = 0;
          int be = at;
          int64_t bd = INT64_MAX;
          for (size_t i = 0; i < left.size(); ++i) {
            const auto& q = net.pins[size_t(left[i])];
            for (const int e : here) {
              const int64_t d = std::abs(q.cx - E[size_t(e)].x) + std::abs(q.cy - E[size_t(e)].y);
              if (d < bd) {
                bd = d;
                bi = i;
                be = e;
              }
            }
          }
          const int q = left[bi];
          left.erase(left.begin() + std::ptrdiff_t(bi));
          E.push_back({q, be, net.pins[size_t(q)].cx, net.pins[size_t(q)].cy});
          here.push_back(int(E.size()) - 1);
        }
        // what hangs below starts from the gcell's first pin (or its Steiner point)
        entry_at[size_t(u)] = u != root && here.size() > 1 ? here[1] : at;
      }
    };
    // A Steiner topology on this net's pins (its terminals in pin order) as entries: the driver first, every entry
    // after its parent. Empty when the topology does not reach every pin.
    const auto entries_of = [&](const livehd::placement::Steiner_topology& st) {
      std::vector<Steiner_entry> entries;
      const size_t nl = st.locations.size();
      std::vector<std::vector<size_t>> adj(nl);
      for (const auto& [u, v] : st.edges) {
        adj[u].push_back(v);
        adj[v].push_back(u);
      }
      std::vector<std::vector<int>> pins_at(nl);
      for (size_t i = 0; i < n; ++i) {
        pins_at[st.terminals[i]].push_back(int(i));
      }
      const size_t root = st.terminals[0];
      std::vector<int> parent(nl, -1), entry_of(nl, -1);
      std::vector<char> seen(nl, 0);
      std::vector<size_t> bfs{root};
      seen[root] = 1;
      entries.push_back({0, -1, net.pins[0].cx, net.pins[0].cy});
      entry_of[root] = 0;
      for (int q : pins_at[root]) {
        if (q != 0) {
          entries.push_back({q, 0, net.pins[size_t(q)].cx, net.pins[size_t(q)].cy});
        }
      }
      for (size_t h = 0; h < bfs.size(); ++h) {
        const size_t u = bfs[h];
        for (size_t v : adj[u]) {
          if (seen[v]) {
            continue;
          }
          seen[v] = 1;
          parent[v] = int(u);
          bfs.push_back(v);
          const int pe = entry_of[u];
          const int x = int(st.locations[v].first), y = int(st.locations[v].second);
          if (!pins_at[v].empty()) {
            entry_of[v] = int(entries.size());
            entries.push_back({pins_at[v][0], pe, x, y});
            for (size_t j = 1; j < pins_at[v].size(); ++j) {
              entries.push_back({pins_at[v][j], entry_of[v], x, y});
            }
          } else if (adj[v].size() >= 3) {
            entry_of[v] = int(entries.size());
            entries.push_back({-1, pe, x, y});
          } else {
            entry_of[v] = pe;  // a bend: the router chooses how to turn
          }
        }
      }
      size_t pins_in = 0;
      for (const auto& e : entries) {
        pins_in += e.pin >= 0;
      }
      if (pins_in != n) {
        entries.clear();  // a disconnected tree: keep the spanning order
      }
      return entries;
    };
    // One tree for both routers: the Steiner tree the global route followed comes with the hints, and a bound net
    // is routed along it, edge by edge. Its pins are found by component and pin name; a pin is where it is now, a
    // Steiner point where the global router put it. Without it (a maze tree, or no hints) the tree is made here.
    Steiner_cached global_tree;
    const std::vector<Steiner_entry>* entries = nullptr;
    if (hint_net && n >= 3 && net_hint[size_t(ni)]->tree_pins.size() == n) {
      const auto& hn = *net_hint[size_t(ni)];
      livehd::placement::Steiner_topology st;
      for (size_t v = 0; v + 1 < hn.tree_xy.size(); v += 2) {
        st.locations.emplace_back(hn.tree_xy[v], hn.tree_xy[v + 1]);
      }
      for (size_t e = 0; e + 1 < hn.tree_edges.size(); e += 2) {
        if (hn.tree_edges[e] >= 0 && hn.tree_edges[e + 1] >= 0 && size_t(hn.tree_edges[e]) < st.locations.size()
            && size_t(hn.tree_edges[e + 1]) < st.locations.size()) {
          st.edges.emplace_back(size_t(hn.tree_edges[e]), size_t(hn.tree_edges[e + 1]));
        }
      }
      st.terminals.assign(n, 0);
      std::vector<char> taken(n, 0);
      bool found_all = true;
      for (size_t i = 0; i < n && found_all; ++i) {
        const auto& pin = net.pins[i];
        const auto& name = pin.comp >= 0 ? pin.lef : pin.name;
        size_t j = 0;
        for (; j < n; ++j) {
          if (!taken[j] && hn.tree_pins[j].comp == pin.comp && hn.tree_pins[j].name == name) {
            break;
          }
        }
        if (j == n || hn.tree_pins[j].vertex < 0 || size_t(hn.tree_pins[j].vertex) >= st.locations.size()) {
          found_all = false;
          break;
        }
        taken[j] = 1;
        st.terminals[i] = size_t(hn.tree_pins[j].vertex);
        st.locations[st.terminals[i]] = {pin.cx, pin.cy};
      }
      if (found_all) {
        global_tree.entries = entries_of(st);
      }
      if (!global_tree.entries.empty()) {
        entries = &global_tree.entries;
        ++stat["gcell_global_trees"];
      } else {
        ++stat["gcell_global_tree_unusable"];
      }
    }
    const bool tree_from_global = entries != nullptr;
    if (!entries && opt.steiner > 0 && n >= 3 && n <= size_t(std::max(3, opt.steiner_max_pins))) {
      uint64_t pin_key = 1469598103934665603ULL;
      for (const auto& pp : net.pins) {
        pin_key = (pin_key ^ uint64_t(uint32_t(pp.cx))) * 1099511628211ULL;
        pin_key = (pin_key ^ uint64_t(uint32_t(pp.cy))) * 1099511628211ULL;
      }
      auto it = steiner_cache.find(ni);
      if (it == steiner_cache.end() || it->second.key != pin_key) {
        Steiner_cached built;
        built.key = pin_key;
        std::vector<livehd::placement::Steiner_location> locs(n);
        for (size_t i = 0; i < n; ++i) {
          locs[i] = {net.pins[i].cx, net.pins[i].cy};
        }
        try {
          const auto st = opt.steiner == 2 ? livehd::placement::steiner_topology(locs) : livehd::placement::timing_steiner_topology(locs, 0);
          built.entries = entries_of(st);
        } catch (const std::exception&) {
          built.entries.clear();
        }
        stat[built.entries.empty() ? "steiner_fallback" : "steiner_trees"] += 1;
        it = steiner_cache.insert_or_assign(ni, std::move(built)).first;
      }
      if (!it->second.entries.empty()) {
        entries = &it->second.entries;
      }
    }
    std::vector<int> virtual_anchor;  // per temporary pin: the nearest real pin toward the driver
    if (hint_net && n >= 3 && !guide_par.empty() && !tree_from_global) {
      // does the Steiner tree go where the guide goes? An edge whose guide way is much longer than the edge is not in
      // the global route: the net takes the global route's tree instead.
      bool with_guide = entries != nullptr;
      const int64_t slack = 2 * std::max(hints->tile_w, hints->tile_h);
      for (size_t e = 1; with_guide && e < entries->size(); ++e) {
        const auto& a = (*entries)[e];
        const auto& b = (*entries)[size_t(a.parent)];
        with_guide = guide_walk(a.x, a.y, b.x, b.y, nullptr) <= std::abs(a.x - b.x) + std::abs(a.y - b.y) + slack;
      }
      if (!with_guide) {
        guide_tree_build();
        entries = &guide_entries.entries;
        ++stat["gcell_guide_trees"];
      } else {
        ++stat["gcell_steiner_with_guide"];
      }
    }
    const auto drop_virtual = [&net, n, &virtual_anchor] {
      const auto real = [&](int i) { return i >= int(n) ? virtual_anchor[size_t(i) - n] : i; };
      net.fail_pin = real(net.fail_pin);
      net.fail_other = real(net.fail_other);
      if (net.trapped_port >= int(n)) {
        net.trapped_port = -1;
      }
      if (net.pins.size() > n) {
        net.pins.resize(n);
      }
    };
    struct Drop_guard {
      std::function<void()> f;
      ~Drop_guard() { f(); }
    } drop_guard{drop_virtual};
    std::vector<int> order{0}, link{-1};
    if (entries) {
      const auto& E = *entries;
      std::vector<int> pin_of(E.size(), 0);
      std::vector<char> queued(n, 0);  // pins already in the order (a pin that stands in for its Steiner point)
      queued[0] = 1;
      for (size_t e = 1; e < E.size(); ++e) {
        const int up = pin_of[size_t(E[e].parent)];
        if (E[e].pin >= 0) {
          pin_of[e] = E[e].pin;
          if (queued[size_t(E[e].pin)]) {
            continue;  // routed in place of its Steiner point
          }
          queued[size_t(E[e].pin)] = 1;
        } else {
          Pin v;
          v.name = "steiner";
          v.cx = E[e].x;
          v.cy = E[e].y;
          // A trunk ending within a few pitches of a pin can occupy its landings. Bypass that Steiner point.
          // The pin itself is the junction then, when it is a branch of this point: the trunk goes to the pin and
          // the other branches join there. Otherwise the branches hang from the point's parent.
          int64_t near_pin = INT64_MAX;
          int near_e = -1;
          for (size_t c = e + 1; c < E.size(); ++c) {
            if (E[c].parent == int(e) && E[c].pin >= 0 && !queued[size_t(E[c].pin)]) {
              const int64_t d = std::abs(E[c].x - v.cx) + std::abs(E[c].y - v.cy);
              if (d < near_pin) {
                near_pin = d;
                near_e = int(c);
              }
            }
          }
          const int64_t too_near = int64_t(opt.steiner_min_pitches) * L[size_t(std::min<int>(1, int(L.size()) - 1))].pitch;
          if (near_e >= 0 && near_pin < too_near) {
            ++stat["steiner_points_at_pin"];
            const int q = E[size_t(near_e)].pin;
            queued[size_t(q)] = 1;
            pin_of[e] = q;
            order.push_back(q);
            link.push_back(up);
            continue;
          }
          int64_t any_pin = INT64_MAX;
          for (size_t i = 0; i < n; ++i) {
            any_pin = std::min<int64_t>(any_pin, std::abs(net.pins[i].cx - v.cx) + std::abs(net.pins[i].cy - v.cy));
          }
          if (any_pin < too_near) {
            ++stat["steiner_points_near_pin"];
            pin_of[e] = up;
            continue;
          }
          if (guide_required && !hint_mask[size_t(hint_tile(v.cx, v.cy))]) {
            ++stat["steiner_points_off_guide"];  // the global route's tree goes another way: its branches hang from the parent
            pin_of[e] = up;
            continue;
          }
          for (int l = std::max(1, first_signal); l < signal_end && l <= std::max(2, first_signal + 1); ++l) {
            const auto& ly = L[size_t(l)];
            const int across = ly.horiz ? v.cy : v.cx, along = ly.horiz ? v.cx : v.cy;
            const auto near = [](const std::vector<int>& a, int at) {
              auto i = std::lower_bound(a.begin(), a.end(), at);
              if (i == a.end() || (i != a.begin() && at - *(i - 1) < *i - at)) {
                --i;
              }
              return int(i - a.begin());
            };
            if (ly.tc.empty() || ly.stops.empty()) {
              continue;
            }
            const int t0 = near(ly.tc, across), s0 = near(ly.stops, along);
            for (int dt : {0, -1, 1}) {
              const int t = t0 + dt;
              if (t < 0 || t >= int(ly.tc.size())) {
                continue;
              }
              Cand c;
              c.L = l;
              c.t = t;
              c.s = s0;
              xy(l, t, s0, c.x, c.y);
              if (cand_ok(ni, c) && (!guide_required || hint_mask[size_t(hint_tile(c.x, c.y))])) {
                v.cands.push_back(c);
              }
            }
          }
          if (v.cands.empty()) {
            ++stat["steiner_points_no_state"];
            pin_of[e] = up;
            continue;
          }
          pin_of[e] = int(net.pins.size());
          virtual_anchor.push_back(up >= int(n) ? virtual_anchor[size_t(up) - n] : up);
          net.pins.push_back(std::move(v));
          ++stat["steiner_points"];
        }
        order.push_back(pin_of[e]);
        link.push_back(up);
      }
    } else if (n == 2) {
      order.push_back(1);
      link.push_back(0);
    } else if (n > 2) {
      // Prim-Dijkstra order over pin centres from the driver: alpha 0 is the shortest tree, 1 the shortest paths.
      std::vector<int64_t> best(n, INT64_MAX), plen(n, 0);
      std::vector<int> from(n, 0);
      std::vector<char> in(n, 0);
      const double alpha = n >= size_t(opt.pd_min_pins) ? opt.pd_alpha : 0.0;
      in[0] = 1;
      for (size_t i = 1; i < n; ++i) {
        best[i] = std::abs(net.pins[i].cx - net.pins[0].cx) + std::abs(net.pins[i].cy - net.pins[0].cy);
      }
      for (size_t k = 1; k < n; ++k) {
        int b = -1;
        for (size_t i = 0; i < n; ++i) {
          if (!in[i] && (b < 0 || best[i] < best[b])) {
            b = int(i);
          }
        }
        in[b] = 1;
        order.push_back(b);
        link.push_back(from[b]);
        plen[b] = plen[from[b]] + std::abs(net.pins[b].cx - net.pins[from[b]].cx) + std::abs(net.pins[b].cy - net.pins[from[b]].cy);
        for (size_t i = 0; i < n; ++i) {
          const int64_t d = std::abs(net.pins[i].cx - net.pins[b].cx) + std::abs(net.pins[i].cy - net.pins[b].cy) + int64_t(alpha * double(plen[b]));
          if (!in[i] && d < best[i]) {
            best[i] = d;
            from[i] = b;
          }
        }
      }
    }
    if (reverse_pair && order.size() == 2) {
      std::swap(order[0], order[1]);
      link[1] = order[0];
      ++stat["pair_direction_retries"];
    }
    const auto history_it = retry_sinks.find(ni);
    const bool retry_last = opt.retry_failed_branch && retry_pin > 0 && size_t(retry_pin) < n;
    if (n > 2 && (retry_last || history_it != retry_sinks.end())) {
      // Mark remembered sinks and then their ancestors in one backward walk. The
      // forward partition keeps the parent-before-child order of both groups.
      std::vector<char> first(net.pins.size(), false);
      if (retry_last) {
        first[retry_pin] = true;
      }
      if (history_it != retry_sinks.end()) {
        for (int sink : history_it->second) {
          first[sink] = true;
        }
      }
      for (size_t i = order.size(); i-- > 1;) {
        if (first[order[i]]) {
          first[link[i]] = true;
        }
      }
      std::vector<int> next_order{0}, next_link{-1};
      for (bool preferred : {true, false}) {
        for (size_t i = 1; i < order.size(); ++i) {
          if (bool(first[order[i]]) == preferred) {
            next_order.push_back(order[i]);
            next_link.push_back(link[i]);
          }
        }
      }
      order.swap(next_order);
      link.swap(next_link);
    }
    clear_marks();
    const double base_hweight = opt.hweight;
    struct Restore_weight {
      double& ref;
      double value;
      ~Restore_weight() { ref = value; }
    } restore_weight{opt.hweight, base_hweight};
    auto& root = net.pins[order[0]];
    Window tree{root.cx, root.cy, root.cx, root.cy};
    // terminals bring their own metal
    for (const auto& o : own[ni]) {
      tracks_for(ni, o.l).insert(o.t);
    }
    root.conn = true;
    bool tree_started = false;  // a connection is in: the next ones aim at the tree, not at the driver's landings
    bool left_open = false;     // leave_open: some pin has no wire yet
    for (size_t k = 1; k < order.size(); ++k) {
      const bool steiner_point = order[k] >= int(n);
      if (steiner_point) {  // a wire of the net already passes the point: nothing to route
        bool on_tree = false;
        for (const auto& c : net.pins[size_t(order[k])].cands) {
          on_tree = on_tree || mark.has(sid(c.L, c.t, c.s));
        }
        if (on_tree) {
          net.pins[size_t(order[k])].conn = true;
          ++stat["steiner_points_on_tree"];
          continue;
        }
      }
      // One net can hold the whole budget (an unbuffered clock with tens of thousands of sinks): the limit is
      // checked between its pins as well, and the net then stays unrouted like the ones still in the queue.
      if ((k & 15) == 0) {
        watchdog("route_net " + net.name);
        if (work_spent()) {
          net.failed = true;
          net.fail_pin = -1;
          net.fail_why = "work_limit";
          ++stat["nets_cut_short_by_work_limit"];
          return false;
        }
      }
      auto& p = net.pins[order[k]];
      const auto& other = net.pins[link[k]];
      bool ok = false;
      bool tree_trapped = false;
      ban.clear();
      int grow = 0, hw_steps = 0, commit_tries = 0, corridor_state = 0;  // corridor_state: 0 untried, 1 tried
      opt.hweight = base_hweight;
      exact_runs = false;
      int budget_fails = 0;  // searches of this connection that ended on their budget (opt.budget_retry_mult)
      // Route-first gives a connection opt.ladder attempts. Zero enables all twelve.
      const int attempts = ladder_override > 0 ? std::min(12, ladder_override) : !leftovers && opt.ladder > 0 ? std::min(12, opt.ladder) : 12;
      for (int attempt = 0; attempt < attempts && !ok && grow < 3; ++attempt) {
        // A long connection gets a budget and a window in proportion: its direct path alone is one expansion per
        // stop, and a strip as narrow as the default margin can be full over that length.
        const int span = std::abs(p.cx - other.cx) + std::abs(p.cy - other.cy);
        const int m0 = std::max(opt.margin, span / 16);
        const int m = grow == 0 ? m0 : grow == 1 ? m0 * 6 : INT32_MAX / 4;
        const auto span_u = int64_t(span / unit);  // the search counts stops, and a stop is a pitch
        search_budget = opt.max_expand + span_u * 3 / 2;
        // The short search bounds the first attempt even when a higher
        // heuristic weight biases it toward the destination. Otherwise
        // increasing the weight also multiplies every retry's budget.
        const int64_t first_budget = opt.short_search || base_hweight <= 1.15 ? std::min<int64_t>(search_budget, 12000 + span_u / 2) : search_budget;
        if (opt.short_search && attempt > 0 && opt.budget_retry_mult > 1) {
          // Nearly every connection that can be made is found by the first search, and all but a few within ten times its budget. The
          // others have their way closed by other nets: a repair that goes through those costs less than a search of the whole region.
          search_budget = int64_t(double(first_budget) * opt.budget_retry_mult);
        }
        if (attempt == 0 && hw_steps == 0 && !exact_runs) {
          search_budget = first_budget;
        } else if (exact_runs && grow >= 2) {
          search_budget = std::min<int64_t>(search_budget, 60000);
        }
        const int ax = other.cx, ay = other.cy;
        Window w{std::min(p.cx, other.cx) - m, std::min(p.cy, other.cy) - m, std::max(p.cx, other.cx) + m, std::max(p.cy, other.cy) + m};
        const bool bound = guide_required || (tube_net && grow == 0);
        stat["tube_searches"] += tube_net && bound;
        if (bound) {
          // the window is the guide between the two ends (the whole guide on a second try); a guide that goes round
          // is a longer connection, and gets the budget of one
          int64_t way = 0;
          w = !guide_par.empty() && grow == 0 ? guide_window(p, other, way) : hint_box;
          if (way > span) {
            search_budget += (way - span) / unit * 3 / 2;
          }
        }
        if (!opt.short_search && budget_fails > 0 && opt.budget_retry_mult > 1) {  // the connection ran out of search before: more of it
          search_budget = int64_t(double(search_budget) * opt.budget_retry_mult);
          ++stat["budget_retry_searches"];
        }
        // targets: the tree, or the candidates of the first pin while the tree is empty
        const bool first = !tree_started && net.pins[order[0]].used < 0 && net.pins[order[0]].comp >= 0;
        std::vector<const Cand*> seeds;
        if (first) {
          clear_marks();
          for (const auto& c : net.pins[order[0]].cands) {
            if (cand_ok(ni, c)) {
              mark_state(c.L, c.t, c.s);
              seeds.push_back(&c);
            }
          }
          if (seeds.empty()) {
            search_failure = "root-blocked";
            tree_trapped = true;
            ++stat["empty_root_searches_skipped"];
            break;
          }
        } else if (!tree_started) {
          clear_marks();
          for (const auto& c : net.pins[order[0]].cands) {
            mark_state(c.L, c.t, c.s);
          }
        }
        std::vector<int64_t> path;
        goal_cands = first ? seeds : std::vector<const Cand*>{};
        // Aim at the tree parent (a Steiner point, or the tree-side pin this one links to); any piece of the tree met on
        // the way ends the search.
        const Window aim = opt.aim_link ? Window{ax, ay, ax, ay} : tree;
        const int64_t attempt_e0 = expansions;
        const bool corr = !bound && opt.corridor_tiles > 0 && corridor_state == 0
                          && tile_distance(std::abs(p.cx - ax), std::abs(p.cy - ay)) >= opt.corridor_tiles && corridor_build(p.cx, p.cy, other.cx, other.cy);
        corridor_on = corr;
        hint_on = bound;
        guide_on = opt.guide_heur && bound && opt.aim_link && guide_build(ax, ay);
        stat["guide_heur_searches"] += guide_on;
        const std::array<int64_t, 2> branch_span{std::abs(int64_t(p.cx) - ax), std::abs(int64_t(p.cy) - ay)};
        const bool found = search(ni, p.cands, w, aim, path, branch_span, opt.soft_spacing && attempt == 0);
        guide_on = false;
        budget_fails += !found && std::string_view(search_failure) == "budget";
        hint_on = false;
        corridor_on = false;
        goal_cands.clear();
        if (corr) {
          corridor_state = 1;
          ++stat["corridor_searches"];
          stat["corridor_exp"] += expansions - attempt_e0;
          if (found) {
            ++stat["corridor_found"];
          } else if (std::string_view(search_failure) != "commit") {
            ++stat[std::string("corridor_failed_") + search_failure];
            --attempt;  // the corridor was a try of its own: the connection still gets its attempts
            continue;
          }
        }
        {  // which rung of the retry ladder finds paths, and what each rung costs
          const auto rung = std::to_string(std::min(attempt, 6));
          stat["ladder_exp_" + rung] += expansions - attempt_e0;
          ++stat[(found ? "ladder_found_" : "ladder_failed_") + rung];
        }
        if (!found && !opt.trace.empty() && net.name == opt.trace) {  // where a failed search went
          std::vector<int64_t> cnt(L.size());
          int bx0 = INT32_MAX, bx1 = INT32_MIN, by0 = INT32_MAX, by1 = INT32_MIN;
          for (size_t i = 0; i < node.live; ++i) {
            int l2, t2, s2, x, y;
            unsid(node.entry(i).id & id_mask, l2, t2, s2);
            xy(l2, t2, s2, x, y);
            ++cnt[l2];
            bx0 = std::min(bx0, x);
            bx1 = std::max(bx1, x);
            by0 = std::min(by0, y);
            by1 = std::max(by1, y);
          }
          std::cerr << "search-failed k " << k << " pin " << p.name << " (" << p.cx << ' ' << p.cy << ") to " << other.name << " (" << other.cx << ' '
                    << other.cy << ") why " << search_failure << " attempt " << attempt << " grow " << grow << " hweight " << opt.hweight << " budget "
                    << search_budget << " marks " << mark.live << " window " << w.xl << ' ' << w.yl << ' ' << w.xh << ' ' << w.yh << " states";
          for (const auto c : cnt) {
            std::cerr << ' ' << c;
          }
          std::cerr << " bbox " << bx0 << ' ' << by0 << ' ' << bx1 << ' ' << by1 << '\n';
          if (std::string_view(search_failure) == "source-blocked") {
            std::cerr << "source pin " << p.name << " access candidates " << p.cands.size() << '\n';
            for (const auto& c : p.cands) {
              int fl, fh;
              const int stop = L[c.L].stops[c.s];
              const bool clear = free_range(c.L, c.t, ni, stop, fl, fh);
              std::cerr << "  " << L[c.L].name << " at " << c.x << ' ' << c.y << " track " << L[c.L].tc[c.t] << " stop " << stop << " free " << clear
                        << " range " << fl << ' ' << fh << " via " << c.cut << " jog " << c.jog << '\n';
              if (!clear) {
                const auto& ly = L[c.L];
                for (const auto& seg : ly.tr[c.t].s) {
                  if (seg.lo <= stop + ly.e2e + ly.ext && seg.hi >= stop - ly.e2e - ly.ext) {
                    std::cerr << "    occupied " << seg.lo << ' ' << seg.hi << " by " << owner_label(seg.net) << '\n';
                  }
                }
              }
            }
          }
          {  // per layer: the reached state nearest to the aim, and how many reached states are tree states
            for (size_t l = 0; l < L.size(); ++l) {
              int64_t best = -1, bd = INT64_MAX, marked = 0;
              float bg = 0;
              for (size_t i = 0; i < node.live; ++i) {
                const auto& entry = node.entry(i);
                int l2, t2, s2, x, y;
                unsid(entry.id & id_mask, l2, t2, s2);
                if (l2 != int(l)) {
                  continue;
                }
                xy(l2, t2, s2, x, y);
                marked += mark.has(entry.id & id_mask);
                const int64_t d = std::abs(x - other.cx) + std::abs(y - other.cy);
                if (d < bd) {
                  bd = d;
                  best = entry.id;
                  bg = entry.v.g;
                }
              }
              if (best >= 0) {
                int l2, t2, s2, x, y;
                unsid(best & id_mask, l2, t2, s2);  // the key of an exact-run node carries its run offset above the id
                xy(l2, t2, s2, x, y);
                std::cerr << "   " << L[l].name << " nearest " << x << ' ' << y << " dist " << bd << " g " << bg << " tree states reached " << marked << '\n';
                for (const int64_t key : {best}) {  // why it did not step down
                  const Node* nd = node.find(key);
                  if (!nd || l == 0) {
                    continue;
                  }
                  const auto& ly = L[l];
                  const int td = ly.stop_dn[s2], sd = ly.tk_dn[t2];
                  int gl = 0, gh = 0;
                  const bool fr = td >= 0 && sd >= 0 && free_range(int(l) - 1, td, ni, L[l - 1].stops[sd], gl, gh);
                  std::cerr << "      g " << nd->g << " entry " << nd->entry << " down track " << td << " stop " << sd << " cut_ok " << cut_ok(int(l), x, y, ni)
                            << " free " << fr << " [" << gl << ',' << gh << "] marked " << (td >= 0 && sd >= 0 ? mark.has(sid(int(l) - 1, td, sd)) : false)
                            << " banned " << (td >= 0 && sd >= 0 ? ban.has(sid(int(l) - 1, td, sd)) : false) << '\n';
                }
              }
            }
          }
          if (attempt == 0) {  // what the tracks hold around the pin it aims at
            for (size_t l = 2; l < L.size(); ++l) {
              const auto& ly = L[l];
              const int pc = ly.horiz ? other.cy : other.cx, ac = ly.horiz ? other.cx : other.cy;
              auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), pc - u(220));
              for (; b != ly.tc.end() && *b <= pc + u(220); ++b) {
                std::cerr << "  " << ly.name << " track " << *b << ':';
                for (const auto& s : ly.tr[b - ly.tc.begin()].s) {
                  if (s.hi > ac - u(700) && s.lo < ac + u(700)) {
                    std::cerr << " [" << s.lo - ac << ',' << s.hi - ac << ']' << (s.net == ni ? "own" : s.net >= 0 ? "net" : "OBS");
                  }
                }
                std::cerr << '\n';
              }
            }
          }
        }
        if (!found) {
          if (std::string_view(search_failure) == "source-blocked") {
            break;
          }
          if (attempt == 0 && std::string_view(search_failure) != "commit") {
            std::vector<int64_t> src_sids;
            pocket_goal.clear();
            for (const auto& c : p.cands) {
              if (cand_ok(ni, c)) {
                const int64_t id = sid(c.L, c.t, c.s);
                src_sids.push_back(id);
                pocket_goal.at(id) = 1;
              }
            }
            if (pocket_trapped(ni, src_sids, mark, opt.pocket_limit)) {
              if (!steiner_point) {
                net.fail_pocket_owners = pocket_owner_list(ni);
              }
              add_history();
              if (!opt.trace.empty() && net.name == opt.trace) {
                std::cerr << "pocket from " << p.name << ": " << pocket_seen_count() << " states reachable, none on the tree\n";
              }
              search_failure = "pocket-blocked";
              ++stat["pocket_source_aborts"];
              break;
            }
            if (tree_sids.empty() || (int(tree_sids.size()) < opt.pocket_limit && pocket_trapped(ni, tree_sids, pocket_goal, opt.pocket_limit))) {
              if (!tree_sids.empty()) {
                if (!steiner_point) {
                  net.fail_pocket_owners = pocket_owner_list(ni);
                }
                add_history();
              }
              search_failure = "root-blocked";
              tree_trapped = true;
              ++stat["pocket_tree_aborts"];
              break;
            }
          }
          // Two nearby terminals may need a pair of vias on the same cut layer.
          // The cheapest arrival can put the second cut too close to the first.
          // Distinguish its run length while the search still has its local window.
          if (opt.port_access_retry && attempt == 0 && !steiner_point && link[k] < int(n) && p.comp < 0 && other.comp < 0 && span <= clash_reach) {
            exact_runs = true;
            ++stat["terminal_exact_retries"];
            continue;
          }
          if (std::string_view(search_failure) == "budget" && hw_steps < 3) {  // greedier before wider
            ++hw_steps;
            opt.hweight = std::max(1.3, opt.hweight * 1.4);
            ++stat["greedy_retries"];
          } else if (grow < 2) {
            ++grow;
          } else if (!exact_runs) {  // last resort: keep near-via run offsets distinct
            exact_runs = true;
            grow = 1;
            opt.hweight = base_hweight;
            ++stat["exact_run_retries"];
          } else {
            ++grow;
          }
          continue;
        }
        // identify the candidates at both ends
        const Cand* src = nullptr;
        const Cand* dst = nullptr;
        for (const auto& c : p.cands) {
          if (sid(c.L, c.t, c.s) == path.back() && cand_ok(ni, c)) {
            src = &c;
            break;
          }
        }
        if (first) {
          for (const auto* c : seeds) {
            if (sid(c->L, c->t, c->s) == path.front() && (!dst || std::abs(c->jog) < std::abs(dst->jog))) {
              dst = c;
            }
          }
        }
        if (!opt.trace.empty() && net.name == opt.trace) {
          int l, t, s2;
          unsid(path.front(), l, t, s2);
          std::cerr << "pre-commit k " << k << " root " << net.pins[order[0]].name << " seeds " << seeds.size() << " dst " << (dst != nullptr) << " src "
                    << (src != nullptr) << " front layer " << L[l].name << " mark " << mark.has(path.front()) << " own_at " << own_at(l, t, ni, L[l].stops[s2])
                    << '\n';
        }
        if (!src || (first && !dst)) {
          throw std::logic_error("route search returned a path without a selected pin access");
        }
        // The detour of this path: its length over the reference, the larger of the guide's way and the
        // distance between the ends, plus one gcell. Measured always (statistics); with detour_max a longer path fails.
        const int64_t way = !guide_par.empty() ? guide_walk(p.cx, p.cy, other.cx, other.cy, nullptr) : 0;
        const double detour_ratio = detour_of(path, std::max<int64_t>(span, way));
        if (detour_refused(ni, path, detour_ratio)) {
          search_failure = "detour";
          if (opt.hweight > base_hweight * 1.0001 && hw_steps < 4) {  // a greedy search goes round: once more unweighted
            opt.hweight = base_hweight;
            hw_steps = 4;
            continue;
          }
          break;
        }
        if (dry_run) {
          // Nothing is committed: the path only says whose metal is in the way, and its states are the tree the
          // remaining pins aim at.
          if (first) {
            clear_marks();
          }
          int pl = -1, pt = -1, pa = 0;
          for (const auto id : path) {
            int l, t, s2, x, y;
            unsid(id & id_mask, l, t, s2);
            xy(l, t, s2, x, y);
            mark_state(l, t, s2);
            if (opt.neg_cross > 0 && crossed_owner(l, t, L[l].stops[s2], ni) >= 0) {
              dry_crossed.push_back(sid(l, t, s2));
            }
            const int along = L[l].horiz ? x : y;
            if (l == pl && t == pt) {
              const int lo = std::min(pa, along) - L[l].ext, hi = std::max(pa, along) + L[l].ext;
              for (const auto& sg : L[l].tr[t].s) {
                if (sg.net >= 0 && sg.net != ni && sg.hi > lo && sg.lo < hi) {
                  dry_victims.insert(sg.net);
                }
              }
              if (L[l].via_keep) {  // the vias this run would pass beside
                wire_clear_of_via_keeps(l, t, lo, hi, &dry_victims);
              }
            } else if (pl >= 0 && l != pl && CL[std::max(l, pl)].keeps_neighbours_away()) {
              via_keep_clear(std::max(l, pl), x, y, &dry_victims);  // the wires beside this via
            }
            pl = l;
            pt = t;
            pa = along;
            tree.xl = std::min(tree.xl, x);
            tree.xh = std::max(tree.xh, x);
            tree.yl = std::min(tree.yl, y);
            tree.yh = std::max(tree.yh, y);
          }
          for (const Cand* c : {src, dst}) {  // and the wires beside the vias on the pins
            if (c && c->cut >= 0 && CL[c->cut].keeps_neighbours_away()) {
              via_keep_clear(c->cut, c->x, c->y, &dry_victims);
            }
          }
          dry_victims.erase(ni);
          p.conn = true;
          net.pins[order[0]].conn = true;
          tree_started = true;
          ok = true;
          continue;
        }
        Undo undo;
        if (!commit(ni, path, src, dst, undo)) {
          restore(undo);
          ++stat["commit_rejects"];
          search_failure = "commit";
          // The rejected run is banned, so the next search differs. A rejection is cheap and says nothing about the
          // window or the weight, so it draws on its own allowance instead of the attempts. A long connection crosses
          // more periodic obstacles (power-grid via landings every few microns), so its allowance grows with its span.
          if (++commit_tries <= 24 + span_u / 64) {
            --attempt;
          }
          continue;
        }
        count_detour(detour_ratio);
        if (first) {
          // un-mark the seeds that were not used
          clear_marks();
          net.pins[order[0]].used = int(dst - net.pins[order[0]].cands.data());
        }
        p.used = int(src - p.cands.data());
        p.conn = true;
        net.pins[order[0]].conn = true;
        if (!opt.trace.empty() && net.name == opt.trace) {
          std::cerr << "trace " << p.name << " attempt " << attempt << " first " << first << '\n';
          for (const auto id : path) {
            int l, t, s, x, y;
            unsid(id, l, t, s);
            xy(l, t, s, x, y);
            std::cerr << "   " << L[l].name << ' ' << x << ' ' << y << (mark.has(id) ? " marked" : "") << '\n';
          }
        }
        mark_net(ni);
        tree_started = true;
        for (const auto id : path) {
          int l, t, s, x, y;
          unsid(id, l, t, s);
          xy(l, t, s, x, y);
          tree.xl = std::min(tree.xl, x);
          tree.xh = std::max(tree.xh, x);
          tree.yl = std::min(tree.yl, y);
          tree.yh = std::max(tree.yh, y);
        }
        ok = true;
      }
      if (!ok && (steiner_point || leave_open)) {  // the trunk did not reach the point: its branches hang from its parent
        ++stat[steiner_point ? "steiner_points_unreached" : "partial_pins_left_open"];
        left_open = left_open || !steiner_point;
        for (size_t j = k + 1; j < order.size(); ++j) {
          if (link[j] == order[k]) {
            link[j] = link[k];
          }
        }
        continue;
      }
      if (!ok) {
        net.failed = true;
        net.fail_pin = order[k];
        net.fail_other = link[k];
        net.fail_why = search_failure;
        net.detour_fails += std::string_view(search_failure) == "detour" ? 1 : 0;
        if (tree_trapped) {
          int blamed = !tree_started ? order[0] : link[k];
          if (net.pins[blamed].comp < 0) {
            net.trapped_port = blamed;
            for (size_t j = 0; j < k; ++j) {
              if (net.pins[order[j]].comp >= 0) {
                blamed = order[j];
                break;
              }
            }
          }
          if (net.pins[blamed].comp >= 0) {
            net.fail_pin = blamed;
            net.fail_other = order[k];
          }
        } else if (!tree_started && std::string_view(search_failure) == "no-path") {  // was the root reachable at all?
          bool any = false;
          for (const auto& c : net.pins[order[0]].cands) {
            any = any || cand_ok(ni, c);
          }
          if (!any && net.pins[order[0]].comp >= 0) {
            net.fail_why = "root-blocked";
            net.fail_pin = order[0];
          }
        }
        if (!dry_run && opt.retry_branch_history > 0 && n > 2 && net.fail_pin > 0 && size_t(net.fail_pin) < n
            && (net.fail_why == "pocket-blocked" || net.fail_why == "source-blocked")) {
          auto& sinks = retry_sinks[ni];
          std::erase(sinks, net.fail_pin);
          if (sinks.size() >= size_t(opt.retry_branch_history)) {
            sinks.erase(sinks.begin());
          }
          sinks.push_back(net.fail_pin);
        }
        return false;
      }
    }
    drop_virtual();
    if (dry_run) {
      return true;
    }
    return !left_open && finish_route(ni);
  }
  int64_t walked(const std::vector<int64_t>& path) const {
    int64_t sum = 0;
    int px = 0, py = 0;
    for (size_t i = 0; i < path.size(); ++i) {
      int l, t, s, x, y;
      unsid(path[i] & id_mask, l, t, s);
      xy(l, t, s, x, y);
      sum += i ? std::abs(x - px) + std::abs(y - py) : 0;
      px = x;
      py = y;
    }
    return sum;
  }
  double detour_of(const std::vector<int64_t>& path, int64_t direct) const {
    const int64_t pad = hints ? std::max<int64_t>(hints->tile_w, hints->tile_h) : 16 * int64_t(L[size_t(std::min<int>(1, int(L.size()) - 1))].pitch);
    return double(walked(path)) / double(std::max<int64_t>(1, direct + pad));
  }
  bool detour_refused(int ni, const std::vector<int64_t>& path, double ratio) {
    const auto& net = nets[ni];
    if (opt.detour_max <= 0 || ratio <= (opt.detour_slack_ps != 0 && net.slack < opt.detour_slack_ps ? 1 + (opt.detour_max - 1) / 2 : opt.detour_max)) {
      return false;
    }
    // waived for a net that keeps ending on the bound, in the repair passes after the retry (detour_waive_after)
    if (opt.detour_waive_after > 0 && net.detour_fails >= opt.detour_waive_after && route_phase != rb_pass0_first && route_phase != rb_retry) {
      ++stat["detour_waived"];
      return false;
    }
    ++stat["detour_rejects"];
    stat["detour_rejected_nm"] += walked(path) * 1000 / std::max<int64_t>(1, fp.dbu);
    return true;
  }
  void count_detour(double ratio) {  // the committed detours: the largest ratio in thousandths and the connections over 2, 3 and 5 times
    auto& worst = stat["detour_ratio_max_x1000"];
    worst = std::max(worst, int64_t(ratio * 1000));
    stat["detour_conns_over_2"] += ratio > 2;
    stat["detour_conns_over_3"] += ratio > 3;
    stat["detour_conns_over_5"] += ratio > 5;
  }
  // Every pin of the net is connected: its tracks in the global ledger, and the bookkeeping of a routed net.
  bool finish_route(int ni) {
    auto& net = nets[ni];
    if (route_ledger && !net.clock) {
      int over_capacity = -1;
      if (!route_ledger->request(ni, routed_gcell_edges(ni), txn ? &txn->global_routes : nullptr, &over_capacity, !ledger_binds())) {
        denied_edges[ni].insert(over_capacity);
        gcell_fails.push_back({over_capacity / 2, "track_request_rejected", net.name});
        rip(ni);
        net.failed = true;
        net.fail_why = "global-edge-capacity";
        ++stat["gcell_requests_rejected"];
        return false;
      }
      if (over_capacity >= 0) {
        ++stat["gcell_requests_recorded_over_capacity"];
      }
    }
    retry_sinks.erase(ni);
    set_routed(net, true);
    net.guide_failed = false;
    net.routed_by = route_phase == rb_pass0_first && net.calls > 0 ? rb_pass0_retry : route_phase;
    net.victim = false;
    record_used_escapes(ni);
    clear_esc_keeps(ni);
    cell_grid_net(ni, -1);
    return true;
  }
  void build_landings() {
    for (int l = 0; l < 2 && l < int(L.size()); ++l) {
      land[l].resize(L[l].tc.size());
      for (auto& track : land[l]) {
        track.clear();
      }
    }
    const auto nearest_track = [&](int l, int across) {
      const auto& tc = L[l].tc;
      auto it = std::lower_bound(tc.begin(), tc.end(), across);
      if (it == tc.end() || (it != tc.begin() && across - *(it - 1) < *it - across)) {
        --it;
      }
      return int(it - tc.begin());
    };
    std::vector<const Cand*> available;
    int64_t entries = 0;
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      const auto& net = nets[ni];
      if (net.skip || net.routed || net.clock) {
        continue;
      }
      for (const auto& p : net.pins) {
        if (p.conn) {
          continue;
        }
        available.clear();
        int free = 0;
        for (const auto& c : p.cands) {
          if (cand_ok(int(ni), c)) {
            ++free;
            if (c.L < 2) {
              available.push_back(&c);
            }
          }
        }
        if (available.empty()) {
          continue;
        }
        const float w = float(1.0 / std::pow(double(free), opt.pin_guard_power));
        for (const auto* candidate : available) {
          const auto& c = *candidate;
          for (int l = c.L; l < 2 && l < int(L.size()); ++l) {  // the landing, and the via pad above it
            const int across = L[l].horiz ? c.y : c.x, along = L[l].horiz ? c.x : c.y;
            const int t = l == c.L ? c.t : nearest_track(l, across);
            const bool fixed = opt.clock_stage && p.comp >= 0 && (cinfo[p.comp].clock_sink || !cinfo[p.comp].movable);
            land[l][t].push_back({along, int(ni), w, fixed});
            ++entries;
          }
        }
      }
    }
    for (auto& layer : land) {
      for (auto& v : layer) {
        std::sort(v.begin(), v.end(), [](const Landing& a, const Landing& b) { return a.along < b.along; });
      }
    }
    stat["pin_guard_landings"] = entries;
    ++stat["pin_guard_builds"];
  }
  // The guard a wire from a to a2 on track t of layer l pays: the weights of the other nets' landings it crosses.
  float landing_weight(int l, int t, int a, int a2, int ni) const {
    if (l > 1 || size_t(l) >= land.size() || size_t(t) >= land[l].size()) {
      return 0;
    }
    const auto& v = land[l][t];
    const int lo = a2 > a ? a + 1 : a2, hi = a2 > a ? a2 : a - 1;
    // A clock via and its wire stay fixed through data routing. A register cannot
    // move its data pin away from them. Charge the clearance that free_range
    // would take from that pin, including both end extensions. A new run pays
    // for its initial footprint. Each step pays only for newly covered stops.
    const int reach = opt.clock_stage ? std::max(0, L[l].e2e + 2 * L[l].ext - 1) : 0;
    const int shift = a2 > a ? reach : -reach;
    const int fixed_lo = a == a2 ? a - reach : lo + shift;
    const int fixed_hi = a == a2 ? a + reach : hi + shift;
    const int first = std::min(lo, fixed_lo), last = std::max(hi, fixed_hi);
    float w = 0;
    for (auto it = std::lower_bound(v.begin(), v.end(), first, [](const Landing& x, int k) { return x.along < k; }); it != v.end() && it->along <= last; ++it) {
      if (it->along >= (it->fixed_pin ? fixed_lo : lo) && it->along <= (it->fixed_pin ? fixed_hi : hi) && it->net != ni && !nets[it->net].routed) {
        w += it->w;
      }
    }
    return w;
  }
  // Negotiated rip-up: where would this net go if the nets that may be ripped were not there? Returns the nets its
  // path crosses, or nothing when even that route fails or the path is free (then ripping buys nothing).
  std::vector<int> desired_path_victims(int ni, bool wide) {
    auto& net = nets[ni];
    const auto keep_pin = net.fail_pin, keep_other = net.fail_other, keep_port = net.trapped_port;
    const auto keep_why = net.fail_why;
    const auto keep_fail = net.failed;
    const int keep_cell = net.fail_cell;
    auto keep_pocket = std::move(net.fail_pocket_owners);
    rippable.assign(nets.size(), 0);
    for (size_t i = 0; i < nets.size(); ++i) {
      const auto& o = nets[i];
      rippable[i] = int(i) != ni && o.routed && !o.clock && !o.skip && o.rips < opt.ripup && (wide || o.slack > anchor_slack);
    }
    relax_all = true;
    dry_run = true;
    dry_victims.clear();
    dry_crossed.clear();
    const int64_t e0 = expansions;
    const bool ok = route_net(ni);
    relax_all = false;
    dry_run = false;
    stat["negotiate_dry_expansions"] += expansions - e0;
    for (auto& p : net.pins) {  // nothing was committed: only the search's bookkeeping goes back
      p.used = -1;
      p.conn = false;
    }
    clear_marks();
    net.fail_pin = keep_pin;
    net.fail_other = keep_other;
    net.fail_cell = keep_cell;
    net.fail_pocket_owners = std::move(keep_pocket);
    net.trapped_port = keep_port;
    net.fail_why = keep_why;
    net.failed = keep_fail;
    ++stat[ok ? "negotiate_dry_routes" : "negotiate_dry_failed"];
    if (!ok) {
      return {};
    }
    return {dry_victims.begin(), dry_victims.end()};
  }

  // ---------- SAT window repair (opt.sat_repair) ----------
  // A pin that failed in the final passes often fails because of the order the nets around it were routed in, not for
  // lack of room. Take the routed nets with metal in a window around the pin (small ones only; longer nets stay as
  // obstacles), rip them with the failing net, give each a few candidate routes (its old one, then routes found with
  // the others ripped and earlier candidates made dearer), and let a SAT solver pick one route per net with no two on
  // the same track stretch or too-close cuts, shortest total first. Each net is then routed again restricted to the
  // states of its pick; if one fails, everything goes back to the old routes.
  struct Sat_rec {
    std::vector<std::array<int, 4>> segs;  // layer, track, lo, hi
    std::vector<Via_rec> vias;
    int64_t len = 0;
  };
  Sat_rec sat_record(int n) const {
    Sat_rec r;
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(n, l)) {
        for (const auto& s : L[l].tr[t].s) {
          if (s.net == n) {
            r.segs.push_back({int(l), t, s.lo, s.hi});
            r.len += s.hi - s.lo;
          }
        }
      }
    }
    r.vias = nets[n].vias;
    r.len += int64_t(r.vias.size()) * int64_t(opt.via_cost);
    std::sort(r.segs.begin(), r.segs.end());
    return r;
  }
  bool sat_conflict(const Sat_rec& a, const Sat_rec& b) const {
    for (const auto& x : a.segs) {
      const int m = L[x[0]].e2e + L[x[0]].ext;
      for (const auto& y : b.segs) {
        if (x[0] == y[0] && x[1] == y[1] && x[2] <= y[3] + m && y[2] <= x[3] + m) {
          return true;
        }
      }
    }
    for (const auto& u1 : a.vias) {
      const auto& cl = CL[u1.cl];
      const int near = cl.space + 2 * std::max(cl.hx, cl.hy);
      for (const auto& u2 : b.vias) {
        if (u1.cl == u2.cl && std::abs(u1.x - u2.x) < near && std::abs(u1.y - u2.y) < near) {
          return true;
        }
      }
    }
    return false;
  }
  void sat_allow_rec(const Sat_rec& r) {
    sat_allow.clear();
    for (const auto& g : r.segs) {
      const auto& st = L[g[0]].stops;
      for (auto it = std::lower_bound(st.begin(), st.end(), g[2]); it != st.end() && *it <= g[3]; ++it) {
        sat_allow.at(sid(g[0], g[1], int(it - st.begin()))) = 1;
      }
    }
  }
  void reserve_spacing(int n) {
    const auto& net = nets[n];
    if (opt.soft_spacing && (net.clock || net.slack <= soft_slack)) {
      for (int l = first_signal; l < int(L.size()); ++l) {
        for (int t : tracks_for(n, l)) {
          for (const auto& s : L[l].tr[t].s) {
            if (s.net == n) {
              protect_run(l, t, s);
            }
          }
        }
      }
    }
    if (net.spaced) {
      keep_space(n, 0);
    } else if (net.clock && opt.clock_trunk_spacing && net.bbox_hp >= opt.space_min_len) {
      // Leave both local pin-access layers available, including when the signal range starts above layer zero.
      keep_space(n, first_signal + 2);
    } else if (net.slack <= space_slack && net.bbox_hp >= opt.space_min_len && !net.clock) {
      keep_space(n, std::max(0, opt.space_min_layer));
    }
  }
  void after_route(int n) {  // the bookkeeping the main loop does after a net routes
    auto& net = nets[n];
    reserve_spacing(n);
    if (net.gr_on) {
      gr_net(n, -1);
      net.gr_on = false;
    }
  }
  bool route_restricted(int n, const Sat_rec& r) {
    sat_allow_rec(r);
    sat_allow_on = true;
    nets[n].failed = false;
    const bool ok = route_net(n);
    sat_allow_on = false;
    if (ok) {
      after_route(n);
      anim_route(n, "sat");
    } else {
      rip(n);
      nets[n].failed = true;
    }
    return ok;
  }
  // One route per net, no two in conflict (sat_conflict), the least total length a fixed number of bound tightenings
  // finds; nullopt when the picks cannot be made conflict free within the solver's conflict budget.
  std::optional<std::vector<size_t>> sat_choose(const std::vector<std::vector<Sat_rec>>& cands) {
    const size_t n = cands.size();
    livehd::placement::Sat_solver solver(livehd::placement::Sat_backend::cadical);
    std::vector<std::vector<int>> var(n);
    std::vector<std::vector<std::pair<int, uint64_t>>> groups(n);
    for (size_t k = 0; k < n; ++k) {
      for (size_t c = 0; c < cands[k].size(); ++c) {
        var[k].push_back(solver.new_variable());
        groups[k].emplace_back(var[k].back(), uint64_t(std::max<int64_t>(0, cands[k][c].len / std::max(1, L[0].pitch))));
      }
      solver.clause(std::span<const int>(var[k]));
      for (size_t a = 0; a < var[k].size(); ++a) {
        for (size_t b = a + 1; b < var[k].size(); ++b) {
          solver.clause({-var[k][a], -var[k][b]});
        }
      }
    }
    int64_t conflicts = 0;
    for (size_t k = 0; k < n; ++k) {
      for (size_t j = k + 1; j < n; ++j) {
        for (size_t a = 0; a < cands[k].size(); ++a) {
          for (size_t b = 0; b < cands[j].size(); ++b) {
            if (sat_conflict(cands[k][a], cands[j][b])) {
              solver.clause({-var[k][a], -var[j][b]});
              ++conflicts;
            }
          }
        }
      }
    }
    stat["sat_conflict_clauses"] += conflicts;
    stat["sat_candidates"] += std::accumulate(cands.begin(), cands.end(), int64_t(0), [](int64_t s, const auto& v) { return s + int64_t(v.size()); });
    // the solver gets a conflict budget, which alone decides; its time argument is the watchdog (opt.watchdog_s, or
    // ~49 days when off), and a solve that reaches it fails the run instead of returning a quiet 'no pick'
    constexpr unsigned budget = 20000;
    const unsigned guard_ms = opt.watchdog_s > 0 ? unsigned(std::min(opt.watchdog_s * 1000.0, 4.0e9)) : std::numeric_limits<unsigned>::max();
    const auto solve = [&](std::span<const int> assume) {
      const double t0 = now_s();
      const auto st = solver.solve(assume, budget, guard_ms);
      if (st == livehd::placement::Sat_status::unknown && opt.watchdog_s > 0 && now_s() - t0 >= opt.watchdog_s) {
        throw Watchdog_error(
            std::format("route watchdog (watchdog_s {} s of wall) fired in a SAT pick of {} groups "
                        "(conflict budget {}); a livelock guard, not a budget",
                        opt.watchdog_s, n, budget));
      }
      return st;
    };
    if (solve({}) != livehd::placement::Sat_status::satisfiable) {
      ++stat["sat_pick_unsolved"];  // unsatisfiable, or the conflict budget is spent
      return std::nullopt;
    }
    std::vector<size_t> pick(n);
    const auto read_pick = [&] {
      uint64_t total = 0;
      for (size_t k = 0; k < n; ++k) {
        for (size_t c = 0; c < var[k].size(); ++c) {
          if (solver.value(var[k][c])) {
            pick[k] = c;
            total += groups[k][c].second;
          }
        }
      }
      return total;
    };
    {
      uint64_t total = read_pick();
      livehd::placement::Sat_choice_cost cost(solver, groups);
      for (int step = 0; step < 6 && total > 0; ++step) {  // tighten the length bound a fixed number of times
        const int bound = cost.at_most(total - 1);
        if (solve(std::span<const int>(&bound, 1)) != livehd::placement::Sat_status::satisfiable) {
          break;
        }
        total = read_pick();
      }
    }
    return pick;
  }
  std::set<int> sat_tried;
  bool sat_this_pass = true;  // the pass started with few enough leftovers for SAT windows
  int ladder_override = 0;    // search attempts per connection while sat_window_repair works (0: the usual)
  bool sat_window_repair(int ni, const Pin& pin) {
    if (opt.sat_repair <= 0 || !sat_tried.insert(ni).second) {
      return false;
    }
    ++stat["sat_windows"];
    const int half = opt.sat_window * row_h, longest = 4 * half;
    const int xl = pin.cx - half, xh = pin.cx + half, yl = pin.cy - half, yh = pin.cy + half;
    // the routed nets with metal in the window, shortest first
    std::map<int, int> near_nets;
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      const int pl = ly.horiz ? yl : xl, ph = ly.horiz ? yh : xh, al = ly.horiz ? xl : yl, ah = ly.horiz ? xh : yh;
      for (auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), pl); b != ly.tc.end() && *b <= ph; ++b) {
        for (const auto& sg : ly.tr[b - ly.tc.begin()].s) {
          if (sg.net >= 0 && sg.net != ni && sg.net < int(nets.size()) && sg.hi >= al && sg.lo <= ah && nets[sg.net].routed && !nets[sg.net].clock
              && !nets[sg.net].skip && nets[sg.net].bbox_hp <= longest) {
            near_nets.emplace(sg.net, nets[sg.net].bbox_hp);
          }
        }
      }
    }
    std::vector<int> group;
    {
      std::vector<std::pair<int, int>> v;
      for (const auto& [n, hp] : near_nets) {
        v.emplace_back(hp, n);
      }
      std::sort(v.begin(), v.end());
      for (const auto& [hp, n] : v) {
        if (int(group.size()) + 1 >= opt.sat_repair) {
          break;
        }
        group.push_back(n);
      }
    }
    if (group.empty()) {
      ++stat["sat_windows_without_nets"];
      return false;
    }
    group.insert(group.begin(), ni);
    // Even in the main route most late windows have no more sites to
    // choose. Journal their metal and global reservations as in atomic
    // repair. A rejected capacity request also changes the next search
    // and the failure report. Neither change may escape a failed window.
    const double snap_t0 = cpu_s();
    const auto settled = [&](const Pin& p) { return p.comp < 0 || cinfo[p.comp].settled; };
    const bool local = !txn && !opt.retry_branch_history && opt.hist_cost <= 0 && std::ranges::all_of(group, [&](int n) {
      const auto& net = nets[n];
      return !net.clock && !net.spaced && keep_tracks[n].empty() && net.slack > space_slack && std::ranges::all_of(net.pins, settled);
    });
    const size_t failures = gcell_fails.size();
    struct Window_net {
      int n;
      int detours;
      bool victim;
      bool guide_failed;
      int8_t routed_by;
      std::vector<Esc_item> escapes;
      std::set<int> denied;
    };
    std::vector<Window_net> old;
    std::unique_ptr<Router> snap;
    if (local) {
      txn_begin();
      txn_net(ni);  // the failing net tries candidates before its first rip
      for (int n : group) {
        const auto& net = nets[n];
        old.push_back({n, net.detour_fails, net.victim, net.guide_failed, net.routed_by, esc_saved[n], {}});
        if (auto it = denied_edges.find(n); it != denied_edges.end()) {
          old.back().denied = it->second;
        }
      }
      ++stat["sat_local_snapshots"];
    } else {
      snap = std::make_unique<Router>(*this);
    }
    stat["sat_snapshot_ms"] += int64_t((cpu_s() - snap_t0) * 1000);
    // old routes, then rip the group
    std::vector<std::vector<Sat_rec>> cands(group.size());
    for (size_t k = 1; k < group.size(); ++k) {
      cands[k].push_back(sat_record(group[k]));
    }
    rip_reason = "sat window";
    for (size_t k = 1; k < group.size(); ++k) {
      rip(group[k]);
    }
    const auto restore_old = [&] {
      if (local) {
        gcell_fails.resize(failures);
        for (auto& item : old) {
          esc_saved[item.n] = std::move(item.escapes);
          if (item.denied.empty()) {
            denied_edges.erase(item.n);
          } else {
            denied_edges[item.n] = std::move(item.denied);
          }
        }
        txn_undo();
        for (const auto& item : old) {
          auto& net = nets[item.n];
          net.detour_fails = item.detours;
          net.victim = item.victim;
          net.guide_failed = item.guide_failed;
          net.routed_by = item.routed_by;
        }
        restore_esc_keeps(ni);
      } else {
        auto keep_stat = std::move(stat);
        const auto keep_exp = expansions;
        const auto keep_lad = ladder_override;
        *this = *snap;
        stat = std::move(keep_stat);
        expansions = keep_exp;
        ladder_override = keep_lad;
      }
      sat_allow_on = false;
      sat_pen.clear();
      nets[ni].failed = true;
      anim_snapshot("sat window undone");
    };
    // candidates: each net alone among the ripped group, earlier routes made dearer
    sat_pen.clear();
    for (size_t k = 1; k < group.size(); ++k) {
      for (const auto& g : cands[k][0].segs) {
        const auto& st = L[g[0]].stops;
        for (auto it = std::lower_bound(st.begin(), st.end(), g[2]); it != st.end() && *it <= g[3]; ++it) {
          sat_pen[sid(g[0], g[1], int(it - st.begin()))] += 1.0f;
        }
      }
    }
    const auto saved_pen = sat_pen;
    struct Ladder_restore {
      int& ref;
      ~Ladder_restore() { ref = 0; }
    } ladder_restore{ladder_override};
    ladder_override = 2;
    for (size_t k = 0; k < group.size(); ++k) {
      sat_pen = saved_pen;
      for (int c = 0; c < opt.sat_cands && int(cands[k].size()) < opt.sat_cands; ++c) {
        const int n = group[k];
        nets[n].failed = false;
        if (!route_net(n)) {
          rip(n);
          break;
        }
        auto rec = sat_record(n);
        rip(n);
        const bool dup = std::any_of(cands[k].begin(), cands[k].end(), [&](const Sat_rec& o) { return o.segs == rec.segs; });
        for (const auto& g : rec.segs) {
          const auto& st = L[g[0]].stops;
          for (auto it = std::lower_bound(st.begin(), st.end(), g[2]); it != st.end() && *it <= g[3]; ++it) {
            sat_pen[sid(g[0], g[1], int(it - st.begin()))] += 3.0f;
          }
        }
        if (!dup) {
          cands[k].push_back(std::move(rec));
        }
      }
      if (cands.front().empty()) {
        break;  // no choice for the failed net, regardless of the neighbours
      }
    }
    sat_pen.clear();
    if (cands[0].empty()) {  // the failing net does not route even with the group ripped
      ++stat["sat_windows_no_candidate"];
      restore_old();
      return false;
    }
    const auto chosen = sat_choose(cands);
    if (!chosen) {
      ++stat["sat_windows_unsat"];
      restore_old();
      return false;
    }
    const auto& pick = *chosen;
    // route each net on its pick (the failing net first), or put everything back
    bool all = true;
    for (size_t k = 0; k < group.size() && all; ++k) {
      all = route_restricted(group[k], cands[k][pick[k]]);
    }
    if (!all) {
      ++stat["sat_windows_apply_failed"];
      restore_old();
      return false;
    }
    if (local) {
      txn.reset();
    }
    ++stat["sat_windows_repaired"];
    stat["sat_window_nets"] += int64_t(group.size());
    return true;
  }

  // ---------- SAT group routing in route-first (opt.sat_group) ----------
  // Before a small net is routed for the first time, the still unrouted small nets that share a cell with it form a
  // group (they need not be next to each other). Each gets a few candidate routes (found alone, earlier candidates of
  // the group made dearer), a SAT solver picks one per net with no two in conflict and the least total length, and the
  // nets are routed on their picks. A net without a candidate, or whose pick does not route, is left to the normal
  // queue: nothing routed is lost, so no copy of the router is needed.
  std::vector<char> sat_grouped;
  bool sat_group_route(int ni) {
    if (sat_grouped.size() != nets.size()) {
      sat_grouped.assign(nets.size(), 0);
    }
    const auto small = [&](int n) {
      return !nets[n].routed && nets[n].calls == 0 && !nets[n].clock && !nets[n].skip && !sat_grouped[n] && nets[n].pins.size() <= 4
             && nets[n].bbox_hp <= 8 * opt.sat_window * row_h;
    };
    if (!small(ni)) {
      return false;
    }
    std::vector<int> group{ni};
    for (const auto& p : nets[ni].pins) {
      if (p.comp < 0) {
        continue;
      }
      for (const auto& [n2, pi] : cinfo[p.comp].pins) {
        if (int(group.size()) >= opt.sat_group) {
          break;
        }
        if (small(n2) && std::find(group.begin(), group.end(), n2) == group.end()) {
          group.push_back(n2);
        }
      }
    }
    for (int n : group) {
      sat_grouped[n] = 1;
    }
    if (group.size() < 3) {
      return false;
    }
    ++stat["sat_groups"];
    struct Ladder_restore {
      int& ref;
      ~Ladder_restore() { ref = 0; }
    } ladder_restore{ladder_override};
    ladder_override = std::max(1, opt.ladder);
    rip_reason = "sat group";
    std::vector<int> kept;
    std::vector<std::vector<Sat_rec>> cands;
    sat_pen.clear();
    for (int n : group) {
      std::vector<Sat_rec> mine;
      auto pen = sat_pen;
      for (int c = 0; c < opt.sat_cands; ++c) {
        nets[n].failed = false;
        if (!route_net(n)) {
          rip(n);
          break;
        }
        auto rec = sat_record(n);
        rip(n);
        for (const auto& g : rec.segs) {
          const auto& st = L[g[0]].stops;
          for (auto it = std::lower_bound(st.begin(), st.end(), g[2]); it != st.end() && *it <= g[3]; ++it) {
            sat_pen[sid(g[0], g[1], int(it - st.begin()))] += 3.0f;
          }
        }
        if (std::none_of(mine.begin(), mine.end(), [&](const Sat_rec& o) { return o.segs == rec.segs; })) {
          mine.push_back(std::move(rec));
        }
      }
      nets[n].failed = false;
      nets[n].calls = 0;  // the queue still sees a first call
      if (!mine.empty()) {
        kept.push_back(n);
        cands.push_back(std::move(mine));
      }
    }
    sat_pen.clear();
    if (kept.size() < 2) {
      return false;
    }
    stat["sat_group_candidates"] += std::accumulate(cands.begin(), cands.end(), int64_t(0), [](int64_t t, const auto& v) { return t + int64_t(v.size()); });
    const auto chosen = sat_choose(cands);
    if (!chosen) {
      ++stat["sat_groups_unsat"];
      return false;
    }
    for (size_t k = 0; k < kept.size(); ++k) {
      if (route_restricted(kept[k], cands[k][(*chosen)[k]])) {
        ++nets[kept[k]].calls;
        ++stat["sat_group_routed"];
      } else {
        nets[kept[k]].calls = 0;
        nets[kept[k]].failed = false;
        ++stat["sat_group_apply_failed"];
      }
    }
    return nets[ni].routed;
  }

  size_t window_terminal_count(const std::vector<int>& order, size_t limit) const {
    size_t count = 0;
    for (const int ni : order) {
      const auto& net = nets[ni];
      if (net.routed || !net.selected) {
        continue;
      }
      const auto terminals = fp.nets[ni].connections.size();
      if (net.fail_pin < 0 || size_t(net.fail_pin) >= net.pins.size() || terminals > limit - count) {
        return 0;
      }
      count += terminals;
    }
    return count;
  }

  void run(bool resume = false) {
    if (!resume && !anim_out) {
      anim_header();
    }
    const auto base_budget = opt.max_expand;
    leftovers = false;
    const double run_start = cpu_s();
    run_began = run_start;
    run_e0 = expansions;
    watch_t0 = now_s();
    run_popped = 0;
    run_pass = 0;
    int64_t popped = 0;
    int64_t first_retries = 0, repair_retries_used = 0, repair_base = 0;
    resize_touched();
    probe_skip.assign(nets.size(), 0);
    keep_tracks.resize(nets.size());
    std::vector<int> order;
    for (size_t i = 0; i < nets.size(); ++i) {
      if (!nets[i].skip && !nets[i].held) {
        order.push_back(int(i));
      }
    }
    if (!opt.timing.empty() || !pin_slack.empty()) {  // "inst:pin" or port, slack in ps; the net takes its worst pin
      std::unordered_map<std::string, double> slack;
      for (const auto& entry : pin_slack) {  // handed over in memory by the placer
        auto name = entry.pin;
        const auto colon = name.rfind(':');
        if (colon != std::string::npos) {
          name[colon] = '/';
        }
        slack[name] = entry.slack_ps;
      }
      std::ifstream f;
      if (pin_slack.empty()) {
        f.open(opt.timing);
        if (!f) {
          throw std::runtime_error("cannot open pin timing: " + opt.timing);
        }
      }
      std::string line;
      while (pin_slack.empty() && std::getline(f, line)) {
        if (line.empty() || line[0] == '#') {
          continue;
        }
        // The placer writes the label with std::quoted, so a name with a backslash or a quote comes escaped.
        std::istringstream fields(line);
        std::string name, number;
        double value = 0;
        if (!(fields >> std::quoted(name) >> number)) {
          continue;
        }
        try {
          value = std::stod(number);  // also inf and nan, which stream extraction refuses
        } catch (const std::exception&) {
          continue;
        }
        const auto colon = name.rfind(':');
        if (colon != std::string::npos) {
          name[colon] = '/';
        }
        slack[name] = value;
      }
      std::vector<double> all;
      for (int i : order) {
        for (const auto& p : nets[i].pins) {
          const auto it = slack.find(p.name);
          if (it != slack.end()) {
            nets[i].slack = std::min(nets[i].slack, it->second);
          }
        }
        if (nets[i].slack != 1e30) {
          all.push_back(nets[i].slack);
        }
      }
      std::sort(all.begin(), all.end());
      const auto threshold = [&](double fraction) {
        if (all.empty() || fraction == 0) {
          return -std::numeric_limits<double>::infinity();
        }
        return all[static_cast<size_t>(std::ceil(fraction * double(all.size()))) - 1];
      };
      crit_slack = threshold(opt.crit_frac);
      anchor_slack = threshold(opt.anchor_frac);
      space_slack = threshold(opt.space_frac);
      if (!all.empty() && opt.soft_window_ps > 0) {
        soft_slack = all.front() + opt.soft_window_ps;
      }
      stat["nets_with_slack"] = all.size();
    }
    const auto key = [&](int i) -> int64_t {
      const auto& n = nets[i];
      if (opt.order == "short") {
        return n.bbox_hp;
      }
      if (opt.order == "long") {
        return -int64_t(n.bbox_hp);
      }
      if (opt.order == "pins") {
        return -int64_t(n.pins.size()) * 1000000 + int64_t(n.bbox_hp / unit);
      }
      if (opt.order == "fewpins") {
        return int64_t(n.pins.size()) * 1000000 + int64_t(n.bbox_hp / unit);
      }
      return i;
    };
    const auto tie_salt = [&](int i) -> uint64_t {  // splitmix64 of (net index, route.seed)
      uint64_t z = (uint64_t(uint32_t(i)) << 32 | opt.seed) + 0x9e3779b97f4a7c15ULL;
      z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
      z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
      return z ^ (z >> 31);
    };
    std::vector<bool> long_first(nets.size());
    if (opt.long_frac > 0) {
      std::vector<int> data;
      for (int ni : order) {
        if (!nets[ni].clock) {
          data.push_back(ni);
        }
      }
      const size_t count = size_t(std::ceil(opt.long_frac * double(data.size())));
      std::partial_sort(data.begin(), data.begin() + count, data.end(),
                        [&](int a, int b) { return nets[a].bbox_hp != nets[b].bbox_hp ? nets[a].bbox_hp > nets[b].bbox_hp : a < b; });
      for (size_t i = 0; i < count; ++i) {
        long_first[data[i]] = true;
      }
      stat["long_first_nets"] = count;
    }
    std::vector<int> shared_pri;
    if (opt.complex_first) {
      shared_pri.assign(nets.size(), 0);
      int64_t complex_nets = 0;
      for (int ni : order) {
        if (nets[ni].pins.size() > 8 || nets[ni].pins.empty()) {
          continue;
        }
        const auto [xl, yl, xh, yh] = net_box(ni);
        if (tile_distance(xh - xl, yh - yl) > 24) {
          continue;  // global fanouts keep their place; local shared-track pin escapes go ahead
        }
        for (const auto& p : nets[ni].pins) {
          if (p.comp >= 0 && cinfo[p.comp].shared_tracks) {
            shared_pri[ni] = 1;
            ++complex_nets;
            break;
          }
        }
      }
      stat["complex_first_nets"] = complex_nets;
    }
    // Route a net early if it has enough hard pins (one landing track) or its global route needed the maze.
    // This reserves its pin landings before neighbouring traffic closes them.
    std::vector<char> hard_pri;
    if (opt.hard_first > 0) {
      hard_pri.assign(nets.size(), 0);
      if (!hints && (frame_hints || !opt.gcell_hints.empty())) {
        hints_load();
      }
      const auto& low = L[0];
      int64_t flagged = 0;
      for (int ni : order) {
        if (nets[ni].clock) {
          continue;
        }
        int hard = 0;
        for (const auto& p : nets[ni].pins) {
          if (p.comp < 0) {
            continue;
          }
          const auto mit = tech.macros.find(fp.components[p.comp].macro.str());
          if (mit == tech.macros.end() || !mit->second.klass.starts_with("CORE")) {
            continue;
          }
          const auto pit = mit->second.pins.find(p.lef);
          if (pit == mit->second.pins.end() || pit->second.direction != "INPUT" || pit->second.use == "CLOCK" || pit->second.shapes.empty()) {
            continue;
          }
          double lo = 1e18, hi = -1e18;
          for (const auto& shape : pit->second.access_shapes(p.port)) {
            lo = std::min(lo, low.horiz ? shape.rect.yl : shape.rect.xl);
            hi = std::max(hi, low.horiz ? shape.rect.yh : shape.rect.xh);
          }
          hard += (hi - lo) * double(fp.dbu) <= 1.2 * double(low.pitch);
        }
        bool maze = false;
        if (hints) {
          const auto it = hints->nets.find(nets[ni].name);
          maze = it != hints->nets.end() && it->second.no_pattern;
        }
        hard_pri[size_t(ni)] = hard >= opt.hard_first || maze;
        flagged += hard_pri[size_t(ni)];
      }
      stat["hard_first_nets"] = flagged;
    }
    // A broadcast can lose landings at several different cells. Count the sinks on
    // cells with competing pin tracks while they still have their choice of routes.
    if (opt.shared_pin_first > 0) {
      hard_pri.resize(nets.size());
      for (int ni : order) {
        const auto& net = nets[ni];
        if (net.clock || net.pins.size() <= size_t(opt.shared_pin_first)) {
          continue;
        }
        const auto shared
            = std::count_if(net.pins.begin() + 1, net.pins.end(), [&](const auto& pin) { return pin.comp >= 0 && cinfo[pin.comp].shared_tracks; });
        if (shared >= opt.shared_pin_first) {
          hard_pri[ni] = true;
          ++stat["shared_pin_first_nets"];
        }
      }
    }
    // A shared terminal cannot move to a different track without
    // invalidating another worker. Give it the same priority as a
    // hard pin, before the short local nets use its last via landing.
    if (!opt.crossing_pins.empty()) {
      hard_pri.resize(nets.size());
      for (int ni : order) {
        if (std::ranges::any_of(nets[ni].pins, [&](const Pin& pin) { return pin.comp < 0 && opt.crossing_pins.contains(pin.name); })) {
          hard_pri[ni] = true;
          ++stat["worker_crossing_first_nets"];
        }
      }
    }
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
      if (nets[a].clock != nets[b].clock) {
        return nets[a].clock;  // the clock tree takes its tracks before data
      }
      if (nets[a].reset_last != nets[b].reset_last) {
        return !nets[a].reset_last;
      }
      if (!hard_pri.empty() && hard_pri[size_t(a)] != hard_pri[size_t(b)]) {
        return hard_pri[size_t(a)] > hard_pri[size_t(b)];
      }
      if (!interior_pins.empty() && interior_pins[a] != interior_pins[b]) {
        return interior_pins[a] > interior_pins[b];
      }
      const bool la = long_first[a], lb = long_first[b];
      if (la != lb) {
        return la;
      }
      if (la && nets[a].bbox_hp != nets[b].bbox_hp) {
        return nets[a].bbox_hp > nets[b].bbox_hp;
      }
      const bool aa = nets[a].slack <= anchor_slack, ab = nets[b].slack <= anchor_slack;
      if (aa != ab) {
        return aa;
      }
      if (aa && nets[a].slack != nets[b].slack) {
        return nets[a].slack < nets[b].slack;
      }
      if (opt.complex_first) {
        const int sa = shared_pri[a], sb = shared_pri[b];
        if (sa != sb) {
          return sa > sb;
        }
      }
      const bool ca = nets[a].slack <= crit_slack, cb = nets[b].slack <= crit_slack;
      if (ca != cb) {
        return ca;  // the critical share goes ahead, worst slack first
      }
      if (ca && nets[a].slack != nets[b].slack) {
        return nets[a].slack < nets[b].slack;
      }
      if (opt.seed != 0) {
        const auto ka = key(a), kb = key(b);
        if (ka != kb) {
          return ka < kb;
        }
        return tie_salt(a) < tie_salt(b);  // route.seed: a salted order among the nets that tie
      }
      return key(a) < key(b);
    });
    if (opt.limit >= 0 && int(order.size()) > opt.limit) {
      order.resize(opt.limit);
    }
    if (resume) {
      // Preserve the selected cohort and clock priority. Within each group
      // give nets deferred by the work limit one search before retrying failures.
      auto data = std::find_if(order.begin(), order.end(), [&](int i) { return !nets[i].clock; });
      auto deferred = [&](int i) { return nets[i].calls == 0 && nets[i].fail_why == "work_limit"; };
      std::stable_partition(order.begin(), data, deferred);
      std::stable_partition(data, order.end(), deferred);
    }
    if (!resume && opt.upfront_upper == 2) {
      // Cells with metal above the pin layer still settle before any wire, but in net order: the most critical net
      // that uses a cell chooses its site (joint cost), so the guard of their pins is in place for the first wire.
      for (int ni : order) {
        for (const auto& p : nets[ni].pins) {
          if (p.comp >= 0 && !cinfo[p.comp].settled && upper_metal(p.comp)) {
            stat["cells_settled_by_net_order"] += settle(p.comp, ni);
          }
        }
      }
    }
    for (auto& net : nets) {
      net.selected = false;
    }
    routed_selected = 0;
    for (int ni : order) {
      nets[ni].selected = true;
      routed_selected += nets[ni].routed;
      if (!nets[ni].gr_on && !nets[ni].routed) {
        gr_net(ni, 1);
        nets[ni].gr_on = true;
      }
    }
    tiles_report("start");
    hints_bind();
    if (resume && opt.partial_ripup && route_ledger) {  // the plan was read again, but the routed nets are where their wires are
      for (size_t ni = 0; ni < nets.size(); ++ni) {
        if (can_cut(nets[ni])) {
          route_ledger->request(int(ni), routed_gcell_edges(int(ni)), nullptr, nullptr, true);
        }
      }
    }
    tile_costs_init();
    if (opt.legalize_only && !resume) {
      seat_all();
      return;
    }
    std::deque<int> queue(order.begin(), order.end());
    // opt.keep_best: the state after route-first and after every final pass that routed more nets. Repairs rip routed
    // nets that may not come back; the run ends on the kept state, and a pass that routes no more ends the passes (the
    // next one would start from the same state and do the same).
    std::unique_ptr<Router> best, chunk;  // pass-level and in-pass checkpoints (opt.keep_best, opt.keep_every)
    int best_done = -1, chunk_done = -1, keep_misses = 0;
    int64_t chunk_popped = 0;
    const auto back_to_best = [&] {  // the counters and statistics stay those of the whole run
      auto keep_stat = std::move(stat);
      const auto keep_exp = expansions;
      *this = std::move(*best);
      stat = std::move(keep_stat);
      expansions = keep_exp;
      best.reset();
      anim_snapshot("keep_best restored the best pass");
    };
    const auto keep_or_stop = [&](int pass) {  // false: the passes end, on the kept state
      if (opt.keep_best <= 0) {
        return true;
      }
      const int done = routed_selected;
      stat["routed_after_pass_" + std::to_string(pass - 1)] = done;
      if (done > best_done) {
        best_done = done;
        const double t0 = cpu_s();
        best = std::make_unique<Router>(*this);
        stat["keep_best_copy_ms"] += int64_t((cpu_s() - t0) * 1000);
        return true;
      }
      // recovery 1 (retry) cannot lose a net: one that gains nothing still hands over to recovery 2
      const int prev = pass - 1;
      if (prev >= 1 && prev <= opt.retry_passes) {
        return true;
      }
      // When transactions stop gaining nets, try the rip-up queue. keep_best preserves the most complete routing across rip-up chains.
      if (atomic_pass) {
        atomic_pass = false;
        stat["atomic_until_pass"] = prev;
        if (opt.post_atomic_terminals > 0 && best) {
          const auto terminals = best->window_terminal_count(order, size_t(opt.post_atomic_terminals));
          if (terminals > 0) {
            stat["post_atomic_window_terminals"] = terminals;
            back_to_best();
            return false;
          }
        }
        return true;
      }
      // keep_patience: a pass that loses nets may leave them free to come back in the next one (ripped victims that
      // ran out of retries); that many passes run on before the kept state comes back.
      if (++keep_misses <= opt.keep_patience && pass <= opt.final_passes) {
        stat["keep_best_patience_passes"] += 1;
        return true;
      }
      stat["keep_best_restored_after_pass"] = pass - 1;
      stat["keep_best_lost_nets"] = best_done - done;
      back_to_best();
      return false;
    };
    atomic_pass = opt.atomic;
    if (opt.recovery_only) {  // the recovery router alone: every net starts in the repair passes
      queue.clear();
    }
    // opt.recover_expansion_ratio: the repair passes together may expand this many times the states pass 0 expanded
    // (a deterministic count; locals, so the keep_best copies of the router do not reset them)
    const int64_t first_e0 = expansions;
    int64_t repair_pass_start = -1;
    int64_t recover_cap = INT64_MAX;
    const auto recover_out = [&] { return repair_pass_start >= 0 && expansions - repair_pass_start > recover_cap; };
    int64_t atomic_end = -1;  // where the search of the transactions ends (a local too; -1: there were none)
    // opt.post_atomic_stop: the routed count a plain rip-up pass started with, and the nets it started with (unpopped)
    bool post_stop_on = false, post_stop_hit = false;
    int post_stop_start = 0;
    std::vector<char> post_stop_first;
    for (int pass = opt.recovery_only ? 1 : 0; pass <= opt.final_passes; ++pass) {
      run_pass = pass;
      if (pass > 0) {
        stat["pass_" + std::to_string(pass - 1) + "_end_cpu_ms"] = int64_t((cpu_s() - run_start) * 1000);
        stat["pass_" + std::to_string(pass - 1) + "_end_expansions"] = expansions;
      }
      if (pass == 1) {
        const int64_t first = expansions - first_e0;
        repair_pass_start = expansions;
        if (opt.recover_expansion_ratio > 0 && !opt.recovery_only && first > 0 && opt.recover_expansion_after_retry == 0) {
          recover_cap = int64_t(opt.recover_expansion_ratio * double(first));
          stat["recover_expansion_cap"] = recover_cap;
        }
      }
      if (pass == 2 && opt.recover_expansion_after_retry != 0 && opt.recover_expansion_ratio > 0 && !opt.recovery_only) {
        // opt.recover_expansion_after_retry: the retry pass (pass 1) is never capped and counts in the measure; the cap
        // limits the passes after it
        const int64_t first = expansions - first_e0;
        if (first > 0) {
          repair_pass_start = expansions;
          recover_cap = int64_t(opt.recover_expansion_ratio * double(first));
          stat["recover_expansion_cap"] = recover_cap;
        }
      }
      if (pass > 1 && recover_out()) {                   // the repair passes have had their search: the run ends (the check after the
        stat["recover_expansion_stop_pass"] = pass - 1;  // passes goes back to the kept state if this one has fewer)
        break;
      }
      if (pass > 0 && !keep_or_stop(pass)) {
        break;
      }
      chunk.reset();  // in-pass checkpoints start again from the state the pass begins with
      anim(std::format(R"({{"e":"pass","p":{}}})", pass));
      if (pass > 0) {
        // SAT window repair copies the router and tries candidate routes in each window. Limit it to the last max(50, sat_left x nets) nets.
        int left = 0;
        for (int ni : order) {
          left += !nets[ni].routed;
        }
        sat_this_pass = double(left) <= std::max(50.0, opt.sat_left * double(order.size()));
      }
      if (pass > 0) {  // leftovers get a fresh repair allowance
        for (auto& n : nets) {
          n.rips = 0;
        }
        for (auto& c : cinfo) {
          c.moves = 0;
        }
        for (int ni : order) {
          if (!nets[ni].routed && !nets[ni].hopeless) {
            queue.push_back(ni);
          }
        }
        stat["final_pass_nets_" + std::to_string(pass)] = int64_t(queue.size());
        if (pass == 1) {
          repair_base = int64_t(queue.size());
          gcell_snapshot();  // what route-first left, before the recovery passes may leave the gcells
        }
        leftovers = true;
        if (pass == 1) {
          opt.max_expand *= 6;  // the few nets left may search wide
        }
        if (atomic_pass && atomic_e0 >= 0 && expansions - atomic_e0 > atomic_budget) {
          atomic_pass = false;  // the transactions spent their search: the queue has the passes left
          stat["atomic_until_pass"] = pass - 1;
        }
        if (atomic_pass && pass == opt.final_passes && pass > opt.retry_passes + 1) {
          // Transactions that still gain a net or two each pass would hold every pass to the end, and the rip-up chains
          // and SAT windows never run. The last pass is theirs (keep_best returns to the kept state if it loses nets).
          // picorv32 at 700 ps 2026-12-12: 5-7 source-blocked pins left on one seed in 24, that a SAT pass routes.
          atomic_pass = false;
          stat["atomic_until_pass"] = pass - 1;
          stat["atomic_last_pass_handoff"] = 1;
        }
        if (atomic_pass && pass > opt.retry_passes) {
          // Recovery 2 as transactions: the short nets first (their repairs are local and cheap; the long ones mostly
          // fail for capacity), all of them within one budget of search (opt.recover_total).
          std::stable_sort(queue.begin(), queue.end(), [&](int a, int b) { return nets[a].bbox_hp < nets[b].bbox_hp; });
          if (atomic_e0 < 0) {
            atomic_e0 = expansions;
            atomic_budget = opt.recover_total > 0 ? int64_t(opt.recover_total * opt.recover_expand * double(opt.max_expand) * double(queue.size())) : INT64_MAX;
          }
          atomic_end = atomic_budget == INT64_MAX ? INT64_MAX : atomic_e0 + atomic_budget;
        }
        // Remember the original nets to check post_atomic_stop between rip-up chains.
        // On reaching the limit, keep_best restores the best routing so far.
        post_stop_on = opt.post_atomic_stop > 0 && opt.keep_best > 0 && !atomic_pass && pass > opt.retry_passes;
        if (post_stop_on) {
          post_stop_start = routed_selected;
          post_stop_first.assign(nets.size(), 0);
          for (int ni : queue) {
            post_stop_first[ni] = 1;
          }
        }
      }
      route_phase = pass == 0 ? rb_pass0_first : pass <= opt.retry_passes ? rb_retry : atomic_pass ? rb_txn : rb_ripup;
      while (!queue.empty()) {
        if (pass > 0 && opt.keep_best > 0 && opt.keep_every > 0 && (!chunk || popped - chunk_popped >= opt.keep_every)) {
          // Checkpoints inside a repair pass: a stretch of repairs that leaves fewer nets routed is undone (its rip-ups
          // took nets that did not come back); one that does not becomes the new checkpoint.
          const int done = routed_selected;
          if (!chunk || done >= chunk_done) {
            const double t0 = cpu_s();
            chunk = std::make_unique<Router>(*this);
            chunk_done = done;
            chunk_popped = popped;
            stat["keep_best_copy_ms"] += int64_t((cpu_s() - t0) * 1000);
          } else {
            auto keep_stat = std::move(stat);
            const auto keep_exp = expansions;
            *this = *chunk;  // copy-assigned: the containers keep their storage
            stat = std::move(keep_stat);
            expansions = keep_exp;
            chunk_popped = popped;
            ++stat["keep_best_chunk_undone"];
            stat["keep_best_chunk_lost"] += chunk_done - done;
          }
        }
        const int ni = queue.front();
        queue.pop_front();
        auto& net = nets[ni];
        if (net.routed || !net.selected) {
          continue;  // repairs may queue a neighbor outside the selected cohort
        }
        // The recovery router can start its last pass with a single open.
        // There is no next original net at which to check a runaway chain.
        if (post_stop_on && (post_stop_first[ni] || (opt.recovery_only && opt.short_search))) {
          post_stop_first[ni] = 0;
          if (const int now = routed_selected; now + opt.post_atomic_stop <= post_stop_start) {
            stat["post_atomic_stop_pass"] = pass;
            stat["post_atomic_stop_lost"] = post_stop_start - now;
            stat["post_atomic_stop_left"] = int64_t(queue.size()) + 1;
            post_stop_hit = true;
            queue.clear();
            break;
          }
        }
        if (pass == 0 && net.calls > 0 && opt.retry_frac > 0 && double(first_retries + 1) > opt.retry_frac * double(order.size())) {
          // Route-first has spent its retries: what it did not finish goes to the final passes.
          stat["first_phase_deferred"] = int64_t(queue.size()) + 1;
          stat["first_phase_retries"] = first_retries;
          queue.clear();
          break;
        }
        // The budget limits repairs. A net a repair ripped while it was routed still gets plain route calls (no rip-up,
        // no cell move) when the budget is gone, or every rip near the end of a pass is a net lost. Only the passes that
        // run as transactions (recovery 2 with opt.atomic) have their own budget instead; recovery 1 (the retry passes)
        // is held to this one even while atomic_pass waits for recovery 2.
        // Only the transactions of recovery 2 have their own budget; the retry pass (recovery 1) is held to the repair budget
        // even while atomic_pass waits for recovery 2 (the retries of every atomic run were unbudgeted before 2026-12-01; on
        // the ten flow runs the change moves nothing: same unrouted, DRC and frequency).
        const bool txn_pass = atomic_pass && pass > opt.retry_passes;
        const bool over_budget
            = pass > 0 && !txn_pass && net.calls > 0 && opt.repair_retries > 0
              && double(repair_retries_used + 1) > std::max(opt.repair_retries * double(repair_base), opt.repair_floor * double(order.size()));
        if (over_budget && net.victim && opt.victim_calls > 0 && net.victim_calls < opt.victim_calls) {
          ++net.victim_calls;
          net.failed = false;
          current_net = ni;
          ++repair_retries_used;
          const bool back = route_net(ni);
          ++net.calls;
          if (back) {
            anim_route(ni, "repair");
            net.victim = false;
            ++stat["victims_back_after_budget"];
            if (net.gr_on) {
              gr_net(ni, -1);
              net.gr_on = false;
            }
          } else {
            rip(ni);
            net.failed = true;
            ++stat["victims_lost_after_budget"];
          }
          continue;
        }
        if (over_budget) {
          net.failed = true;
          if (net.fail_why.empty()) {
            net.fail_why = "retries";
          }
          ++stat["nets_stopped_by_repair_budget"];
          continue;
        }
        run_popped = popped;
        watchdog(pass == 0 ? "route-first" : "repair pass");
        if (pass == 0 && opt.first_frac > 0 && work_spent(opt.first_frac)) {
          // Route-first has had its share of the work: the nets it did not reach wait for the final passes, with this one.
          stat["first_phase_deferred"] = int64_t(queue.size()) + 1;
          stat["first_phase_expansions"] = expansions - run_e0;
          stat["first_phase_cpu_ms"] = int64_t((cpu_s() - run_start) * 1000);  // stats only
          queue.clear();
          break;
        }
        if (opt.stop_frac > 0 && !stop_hit && (popped & 63) == 0) {
          stop_hit = double(routed_selected) >= opt.stop_frac * double(order.size());
          if (stop_hit) {
            stat["stop_frac_cpu_ms"] = int64_t((cpu_s() - run_start) * 1000);
          }
        }
        if (stop_hit) {  // the share asked for is routed: what is left is for another router
          net.failed = true;
          if (net.fail_why.empty()) {
            net.fail_why = "stopped";
          }
          ++stat["nets_left_by_stop_frac"];
          continue;
        }
        if (work_spent()) {  // the loop has spent opt.work_limit: what is left stays unrouted
          net.failed = true;
          if (net.fail_why.empty()) {
            net.fail_why = "work_limit";
          }
          ++stat["nets_stopped_by_work_limit"];
          continue;
        }
        if (opt.pin_guard > 0 && (popped & 1023) == 0) {  // pins get landings taken and cells move: refresh
          build_landings();
        }
        if ((popped & 1023) == 0) {
          fill_prices();
        }
        if ((++popped & 2047) == 0 && opt.verbose) {
          std::cerr << "progress " << popped << " pops, queue " << queue.size() << ", cpu " << int(cpu_s() - run_start) << " s\n";
        }
        if (pass > 0 && recover_out()) {  // opt.recover_expansion_ratio: the repair passes have had their search
          net.failed = true;
          if (net.fail_why.empty()) {
            net.fail_why = "expansions";
          }
          ++stat["recover_expansion_stops"];
          continue;
        }
        if (pass > opt.retry_passes && atomic_pass) {
          // recovery 2: a net whose last repairs were all undone, with nothing kept near it since, would get the
          // same answer again (same state, deterministic): it waits for a change near it
          if (recover_seen.size() != nets.size()) {
            recover_seen.assign(nets.size(), -1);
          }
          if (expansions - atomic_e0 > atomic_budget) {  // the transactions have had their search: the rest stays
            net.failed = true;
            ++stat["recover_total_stops"];
            continue;
          }
          if (!changed_near(ni)) {
            net.failed = true;
            ++stat["recover_skipped_unchanged"];
            continue;
          }
          recover_seen[ni] = int(kept_boxes.size());
        }
        net.failed = false;
        current_net = ni;
        rip_reason = "route";
        const double ts = cpu_s();
        const int64_t e0 = expansions;
        if (net.calls > 0) {
          ++(pass == 0 ? first_retries : repair_retries_used);
        }
        const bool ok = (pass == 0 && opt.sat_group > 0 && net.calls == 0 && sat_group_route(ni)) || route_net(ni);
        (ok ? time_ok : time_fail) += cpu_s() - ts;
        (ok ? exp_ok : exp_fail) += expansions - e0;
        net.expanded += expansions - e0;
        ++net.calls;
        if (ok) {
          anim_route(ni, pass == 0 ? "first" : "repair");
          reserve_spacing(ni);
          if (net.gr_on) {  // its real wires now count in the tiles
            gr_net(ni, -1);
            net.gr_on = false;
          }
          continue;
        }
        const int pin = net.fail_pin;
        rip(ni);
        net.failed = true;
        if (anim_out) {
          anim(std::format(R"({{"e":"fail","n":{},"why":"{}","pin":{},"pass":{}}})", ni, net.fail_why, pin, pass));
        }
        if (net.trapped_port >= 0 && port_jog(ni, net.trapped_port)) {
          queue.push_front(ni);
          continue;
        }
        if (pass == 0 && pin >= 0 && (joint_resite(ni, net.pins[pin].comp) || (net.fail_other >= 0 && joint_resite(ni, net.pins[net.fail_other].comp)))) {
          queue.push_front(ni);
          continue;
        }
        if (pass == 0 && opt.elastic > 0 && elastic_move(ni)) {  // 2.5: a settled cell moves inside its gcell; ni routed
          continue;
        }
        if (pin < 0) {
          if (pass > opt.retry_passes && atomic_pass && net.fail_why == "no-site" && net.fail_cell >= 0) {
            recover_atomic(ni);  // its cell found no site: the neighbours slide apart to open one
          }
          if (pass > opt.retry_passes && atomic_pass && opt.partial_ripup && net.fail_why == "global-edge-capacity") {
            repair_partial(ni);
          }
          continue;
        }
        if (pass > opt.retry_passes && opt.hopeless_repeats > 0) {
          const auto sig = std::to_string(pin) + ':' + net.fail_why;
          net.same_fails = sig == net.fail_sig ? net.same_fails + 1 : 1;
          net.fail_sig = sig;
          if (net.same_fails >= opt.hopeless_repeats) {
            net.hopeless = true;
            ++stat["hopeless_nets"];
            continue;
          }
        }
        auto& failed_pin = net.pins[pin];
        const bool access_blocked = net.fail_why == "source-blocked" || net.fail_why == "root-blocked" || net.fail_why == "pocket-blocked";
        // A legal first-layer landing may still have no path up between wider via pads.
        const bool trapped = net.fail_why == "no-path" && L[0].bump > 0;
        if (!failed_pin.extra_access && failed_pin.comp >= 0 && (net.fail_why == "no-candidates" || access_blocked || trapped)) {
          const auto& m = tech.macros.at(fp.components[failed_pin.comp].macro.str());
          const auto shapes = m.pins.at(failed_pin.lef).access_shapes(failed_pin.port);
          if (!ph::hard_macro(m) && !shapes.empty() && std::all_of(shapes.begin(), shapes.end(), [&](const auto& s) { return s.layer == pin_layer; })) {
            const auto old = failed_pin.cands.size();
            failed_pin.extra_access = true;
            pin_access(failed_pin, failed_pin.lef);
            if (failed_pin.cands.size() > old
                && std::any_of(failed_pin.cands.begin(), failed_pin.cands.end(), [&](const Cand& cd) { return cand_usable(ni, cd); })) {
              ++stat["pin_access_retries"];
              queue.push_front(ni);
              continue;
            }
          }
        }
        // The first retry_passes repair passes give failed nets the full search without disturbing routed nets.
        // Later passes can rip up nets, move cells and change reservations.
        if (pass > 0 && pass <= opt.retry_passes) {
          continue;
        }
        if (pass > 0 && atomic_pass) {  // recovery 2: repairs as transactions, none loses a net
          recover_atomic(ni);
          continue;
        }
        if (pass > 0 && opt.sat_repair > 0 && sat_this_pass && net.fail_why != "work_limit" && sat_window_repair(ni, net.pins[pin])) {
          continue;
        }
        // A speculative shift would release the pin reservations of the
        // whole cell. Defer it until the move can be undone atomically.
        if (pass == 0 && opt.partial_ripup && !interior_pins.empty() && !esc_saved[ni].empty()) {
          ++stat["deferred_escape_moves"];
          continue;
        }
        if (opt.shift > 0 && (access_blocked || net.fail_why == "no-path")) {
          rip_reason = "cell shift for a blocked pin";
          const auto again = shift_repair(ni, net.pins[pin]);
          if (!again.empty()) {
            for (auto it = again.rbegin(); it != again.rend(); ++it) {
              if (*it != ni) {
                queue.push_front(*it);
              }
            }
            queue.push_front(ni);
            continue;
          }
        }
        if (opt.reserve && pass > 0 && net.pins[pin].comp >= 0 && cinfo[net.pins[pin].comp].reserve_tries < 2 && access_blocked) {
          // Leftover: clear the tracks over the cell, give all its pins a pad at once, then let everything come back.
          const int c = net.pins[pin].comp;
          std::vector<int> again{ni};
          for (const auto& [n2, pi] : cinfo[c].pins) {
            if (can_rip_for_access(n2) && std::find(again.begin(), again.end(), n2) == again.end()) {
              again.push_back(n2);
            }
          }
          for (const auto& [n2, pi] : cinfo[c].pins) {
            for (int b : find_blockers(n2, nets[n2].pins[pi], true)) {
              if (std::find(again.begin(), again.end(), b) == again.end()) {
                again.push_back(b);
              }
            }
          }
          ++cinfo[c].reserve_tries;
          rip_reason = "pin reservation of a neighbour cell";
          std::vector<char> was_routed;
          for (int n2 : again) {
            was_routed.push_back(nets[n2].routed);
            rip(n2);
          }
          stat["reserve_attempts"] += 1;
          esc_trace = opt.explain > 0;
          const bool held = reserve_cell(c);
          esc_trace = false;
          if (opt.explain > 0 && !held) {
            std::cerr << "  (reserve of " << fp.components[c].name.str() << " for " << net.name << " failed)\n";
          }
          for (size_t k = again.size(); k-- > 0;) {  // without pads only the nets that were routed have to come back
            if (held || was_routed[k]) {
              queue.push_front(again[k]);
            }
          }
          if (held) {
            continue;
          }
        }
        if (net.rips >= opt.ripup) {
          continue;
        }
        if (opt.negotiate > 0 && (!opt.negotiate_final || pass > 0)) {
          neg_pass = std::max(1, pass);
          const auto victims = desired_path_victims(ni, pass > 0);
          if (!victims.empty() && int(victims.size()) <= opt.negotiate) {
            for (const auto id : dry_crossed) {  // contested places get dearer for every later repair
              neg_history[id] += 1.0f;
            }
            ++net.rips;
            ++stat["negotiated_rounds"];
            rip_reason = "negotiated rip-up";
            for (auto it = victims.rbegin(); it != victims.rend(); ++it) {
              rip(*it);
              ++nets[*it].rips;
              ++stat["negotiated_rips"];
              queue.push_front(*it);
            }
            queue.push_front(ni);
            continue;
          }
          stat["negotiate_too_many"] += int(victims.size()) > opt.negotiate;
        }
        auto blockers = find_blockers(ni, net.pins[pin], pass > 0);
        if (opt.pocket_rip > 0 && (net.fail_why == "pocket-blocked" || net.fail_why == "root-blocked")) {
          // The metal that closes the region, on any layer, ahead of the metal near the pin.
          std::vector<int> front;
          for (int n : net.fail_pocket_owners) {
            if (int(front.size()) >= opt.pocket_rip) {
              break;
            }
            if (nets[n].routed && nets[n].rips < opt.ripup && (pass > 0 || nets[n].slack > anchor_slack)
                && std::find(blockers.begin(), blockers.end(), n) == blockers.end()) {
              front.push_back(n);
            }
          }
          stat["pocket_rip_victims"] += int64_t(front.size());
          blockers.insert(blockers.begin(), front.begin(), front.end());
        }
        if (net.trapped_port >= 0 && net.fail_why == "root-blocked") {
          // The port at the root is the closed-in end (its jogs are spent): the metal around it is what has to move.
          for (int b : find_blockers(ni, net.pins[net.trapped_port], true)) {
            if (std::find(blockers.begin(), blockers.end(), b) == blockers.end()) {
              blockers.insert(blockers.begin(), b);
            }
          }
          ++stat["port_root_rips"];
        }
        if (net.fail_other >= 0 && (net.fail_why == "budget" || net.fail_why == "no-path" || net.fail_why == "detour")) {
          // The pin could leave but found nothing: the other end may be the enclosed one (a port at the die edge).
          for (int b : find_blockers(ni, net.pins[net.fail_other], true)) {
            if (std::find(blockers.begin(), blockers.end(), b) == blockers.end()) {
              blockers.push_back(b);
            }
          }
        }
        if (pass > 0) {  // leftovers: the nets with the fewest access choices go back first
          const auto scarce = [&](int n) {
            size_t least = SIZE_MAX;
            for (const auto& pp : nets[n].pins) {
              least = std::min(least, pp.cands.size());
            }
            return least;
          };
          std::stable_sort(blockers.begin(), blockers.end(), [&](int a, int b) { return scarce(a) < scarce(b); });
        }
        if (blockers.empty()) {
          continue;
        }
        ++net.rips;
        ++stat["ripup_rounds"];
        rip_reason = "rip-up of blockers";
        for (auto it = blockers.rbegin(); it != blockers.rend(); ++it) {
          rip(*it);
          ++nets[*it].rips;
          ++stat["ripped_nets"];
          queue.push_front(*it);
        }
        queue.push_front(ni);
      }
      if (post_stop_hit) {  // opt.post_atomic_stop: the passes end; the check below goes back to the kept state
        break;
      }
    }
    if (best && routed_selected <= best_done) {  // the last pass ran out of passes without routing more
      if (routed_selected < best_done) {
        stat["keep_best_restored_after_pass"] = opt.final_passes;
        stat["keep_best_lost_nets"] = best_done - routed_selected;
        back_to_best();
      }
    }
    best.reset();
    if (opt.partial_ripup && atomic_end >= 0 && !stop_hit) {
      // the state that keep_best kept may be one from before the repair passes: this is still one of them
      leftovers = true;
      opt.max_expand = 6 * base_budget;
      route_phase = rb_txn;
      const auto spent = [&] { return recover_out() || expansions > atomic_end; };
      for (int ni : order) {
        if (nets[ni].routed || work_spent()) {
          continue;
        }
        if (!spent()) {
          repair_partial(ni);
        }
        // a net that only the plan refused has a way: that is one search, whatever is left for repairs
        if (!nets[ni].routed && (!spent() || nets[ni].fail_why == "global-edge-capacity") && route_over_plan(ni, !spent())) {
          ++stat["partial_over_plan"];
        }
      }
    }
    if (anim_out) {
      for (int ni : order) {
        anim(std::format(R"({{"e":"final","n":{},"routed":{},"why":"{}"}})", ni, nets[ni].routed ? 1 : 0, nets[ni].routed ? "" : nets[ni].fail_why));
      }
    }
    // cells no routed net asked for still need a legal site; the clock stage leaves the cells off the clock where
    // global placement wished them (they take their sites in the route that follows)
    for (size_t c = 0; c < cinfo.size() && !opt.clock_stage; ++c) {
      if (!cinfo[c].settled && !settle(int(c))) {
        ++stat["cells_without_site"];
      }
    }
    if (opt.clock_stage) {
      for (size_t c = 0; c < cinfo.size(); ++c) {
        const bool clocked = cinfo[c].clock_sink || (!cinfo[c].movable && fp.components[c].place.status == ph::Status::PLACED);
        stat["clock_stage_cells"] += clocked && cinfo[c].settled;
        stat["clock_stage_cells_unsited"] += clocked && !cinfo[c].settled;
      }
    }
    tiles_report("end");
    quality_stats();
    gcell_report_write();
    int done = 0, failed = 0;
    for (int ni : order) {
      nets[ni].failed = !nets[ni].routed;
      (nets[ni].routed ? done : failed)++;
      if (!nets[ni].routed) {  // the unrouted nets by the reason of their last failure (stats only)
        ++stat["left_why_" + (nets[ni].fail_why.empty() ? std::string("none") : nets[ni].fail_why)];
      }
      if (!nets[ni].routed && opt.explain > 0 && nets[ni].fail_pin >= 0) {
        --opt.explain;
        explain(ni, nets[ni].pins[nets[ni].fail_pin]);
      }
    }
    if (done != routed_selected) {
      throw std::logic_error("routed count differs from the final selected net states");
    }
    stat["ms_in_routed_calls"] = int64_t(time_ok * 1000);
    stat["ms_in_failed_calls"] = int64_t(time_fail * 1000);
    stat["expansions_routed"] = exp_ok;
    stat["expansions_failed"] = exp_fail;
    stat["search_reopen"] = search_reopen;
    stat["search_reopen_tiny"] = search_reopen_tiny;
    stat["search_reexpand"] = search_reexpand;
    stat["repair_retries"] = repair_retries_used;
    stat["first_retries"] = first_retries;
    stat["nets_routed"] = done;
    stat["nets_failed"] = failed;
    recovery_left = recover_cap == INT64_MAX ? INT64_MAX : recover_cap - (expansions - repair_pass_start);
    opt.max_expand = base_budget;
  }

  // Route-first repair: slide the cell of a blocked pin into free sites where every pin of the cell has an access,
  // and send its nets back to the queue. Returns the nets to reroute (empty when no move helps).
  // The routed nets the cheapest route of ni crosses when crossing costs eight pitches a net (empty: no such route, or
  // a free one). Nothing is committed.
  std::vector<int> crossing_victims(int ni) {
    const auto keep_cross = opt.neg_cross;
    const auto keep_pass = neg_pass;
    opt.neg_cross = 8;
    neg_pass = 1;
    auto v = desired_path_victims(ni, true);
    opt.neg_cross = keep_cross;
    neg_pass = keep_pass;
    return v;
  }
  // Find a single signal whose removal gives a trapped pin a legal way off the
  // access layer. Probing skips that owner's metal without changing the route.
  int landing_owner(int ni, const Pin& pin) {
    const auto usable = [&](const Cand& c) { return cand_usable(ni, c); };
    if (pin.cands.empty() || std::ranges::any_of(pin.cands, usable)) {
      return -1;
    }
    int best = -1;
    for (int b : find_blockers(ni, pin)) {
      const auto& n = nets[b];
      if (!n.routed || n.skip || n.clock || n.held || !n.selected || n.routed_by == rb_adopted || (best >= 0 && n.pins.size() >= nets[best].pins.size())) {
        continue;
      }
      probe_skip[b] = ++probe_tag;
      probing = true;
      if (std::ranges::any_of(pin.cands, usable)) {
        best = b;
      }
      probing = false;
    }
    return best;
  }

  // Recovery 2 for one failed net. Keep a transaction only if it increases the routed count.
  bool recover_atomic(int ni) {
    auto& net = nets[ni];
    const int pin = net.fail_pin;
    const int no_site = net.fail_why == "no-site" && net.fail_cell >= 0 ? net.fail_cell : -1;
    if (pin < 0 && no_site < 0) {
      return false;
    }
    txn_calls_used = 0;
    recover_e0 = expansions;
    if (opt.partial_ripup && pin >= 0 && repair_partial(ni)) {
      return true;
    }
    const auto attempt = [&](const char* kind, auto&& act, bool chain = true) -> bool {
      if (net.routed) {
        return true;
      }
      if (txn_calls_used >= opt.recover_calls || recover_spent()) {  // this net's repairs have had their share
        ++stat["recover_budget_stops"];
        return false;
      }
      txn_begin();
      rip_reason = kind;
      std::vector<int> again = act();
      if (again.empty() && txn->saved.empty() && txn->cells.empty()) {
        txn.reset();
        return false;
      }
      ++stat[std::string("recover_try_") + kind];
      const int gained = txn_end(ni, again, chain);
      // the yield of the transactions: the longest run of them without a gain that a later one ended, and where
      // (in transactions and in expansions since they began) the last gain came
      if (gained > 0) {
        ++stat[std::string("recover_kept_") + kind];
        stat[std::string("recover_gain_") + kind] += gained;
        stat["txn_max_dry_run"] = std::max(stat["txn_max_dry_run"], int64_t(atomic_dry_run));
        stat["txn_last_gain_seq"] = stat["txn_kept"] + stat["txn_undone"];
        stat["txn_last_gain_expansions"] = expansions - atomic_e0;
        atomic_dry_run = 0;
      } else {
        ++atomic_dry_run;
      }
      return net.routed;
    };
    if (pin < 0) {
      // A cell that found no site anywhere near (no stretch of a row is as wide as it): its neighbours slide apart to
      // open one, their nets ripped and routed again. Undone, the cell floats again.
      const int64_t kept0 = stat["txn_kept"];
      const bool ok = attempt("room", [&] {
        auto o = find_opening(no_site, ni, true, size_t(std::max(1, 2 * opt.chain)));
        if (o.cost == INT64_MAX) {
          return std::vector<int>{};
        }
        std::vector<int> out{ni};
        for (const auto& [e, nx] : o.moves) {
          for (const auto& [n2, pi] : cinfo[e].pins) {
            if (nets[n2].routed && std::find(out.begin(), out.end(), n2) == out.end()) {
              rip(n2);
              out.push_back(n2);
            }
          }
        }
        take_opening(no_site, ni, o);
        return out;
      });
      if (stat["txn_kept"] == kept0 && cinfo[no_site].settled) {
        unsettle(no_site);
      }
      return ok;
    }
    const auto why = net.fail_why;
    const bool access_blocked = why == "source-blocked" || why == "root-blocked" || why == "pocket-blocked";
    // Where only the wide access pad is reserved, try the two nets in reverse
    // order before moving either cell. With a reserved path up, this trial
    // spent the cell-move budget without improving completion on SHA3.
    if (esc_pad_only && why == "source-blocked") {
      const int owner = landing_owner(ni, net.pins[pin]);
      if (owner >= 0
          && attempt(
              "landing",
              [&] {
                rip(owner);
                return std::vector<int>{owner};
              },
              false)) {
        return true;
      }
    }
    // The pocket search measures which routed wires actually fence in the reachable region.
    // Try those wires while the failed net still has its repair budget. A failed transaction
    // restores their metal and sites before the ordinary cell moves run.
    if (opt.pocket_rip > 0 && (why == "pocket-blocked" || why == "root-blocked") && !net.fail_pocket_owners.empty()) {
      if (attempt("pocket", [&] {
            std::vector<int> owners;
            for (int owner : net.fail_pocket_owners) {
              if (nets[owner].routed && !nets[owner].held) {
                owners.push_back(owner);
                if (int(owners.size()) == opt.pocket_rip) {
                  break;
                }
              }
            }
            for (int owner : owners) {
              rip(owner);
            }
            return owners;
          })) {
        return true;
      }
    }
    std::vector<int> cells;  // the failed pin's cell, then the cell at the other end of the failed connection
    for (int p : {pin, net.fail_other}) {
      if (p >= 0 && net.pins[p].comp >= 0 && std::find(cells.begin(), cells.end(), net.pins[p].comp) == cells.end()) {
        cells.push_back(net.pins[p].comp);
      }
    }
    // 1. slide the cell along its row where its pins have the most access (shift, chain, tile move)
    if (opt.shift > 0 && attempt("shift", [&] { return shift_repair(ni, net.pins[pin]); })) {
      return true;
    }
    const auto rip_blockers = [&] {
      auto blockers = find_blockers(ni, net.pins[pin], false);
      if (why == "pocket-blocked" || why == "root-blocked") {
        for (int n : net.fail_pocket_owners) {
          if (int(blockers.size()) >= opt.rip_width + std::max(0, opt.pocket_rip)) {
            break;
          }
          if (nets[n].routed && std::find(blockers.begin(), blockers.end(), n) == blockers.end() && !nets[n].clock) {
            blockers.push_back(n);
          }
        }
      }
      for (int b : blockers) {
        rip(b);
      }
      return blockers;
    };
    const int c0 = net.pins[pin].comp;
    const auto try_reserve = [&]() -> bool {
      if (!opt.reserve || !access_blocked || c0 < 0 || cinfo[c0].reserve_tries >= 2) {
        return false;
      }
      ++cinfo[c0].reserve_tries;
      return attempt("reserve", [&] {
        std::vector<int> again;
        for (const auto& [n2, pi] : cinfo[c0].pins) {
          if (n2 != ni && can_rip_for_access(n2) && std::find(again.begin(), again.end(), n2) == again.end()) {
            again.push_back(n2);
          }
        }
        for (int b : find_blockers(ni, net.pins[pin], false)) {
          if (std::find(again.begin(), again.end(), b) == again.end()) {
            again.push_back(b);
          }
        }
        for (int n2 : again) {
          rip(n2);
        }
        reserve_cell(c0);
        return again;
      });
    };
    // An access-blocked pin is fenced in by metal next to its landings, often its own cell's neighbouring pin stubs: clear
    // the cell (3) and its blockers (4) before the site sweep (2), whose moves spend the net's budget first otherwise
    // (cavlc 2026-12-11: a source-blocked AO221 pin left open, and fewer searches on every design measured).
    if (access_blocked) {
      if (try_reserve() || attempt("blockers", rip_blockers)) {
        return true;
      }
    }
    // 2. the nearest free sites of each cell, along the row and one row up or down, each tried on its own
    for (int c : cells) {
      if (!movable_cell(c) || opt.recover_moves <= 0) {
        continue;
      }
      const int x = int(fp.components[c].place.x), y = int(fp.components[c].place.y);
      std::vector<std::tuple<int, int, int>> sites;  // distance, x, y
      for (int dy : {0, -row_h, row_h}) {
        for (int d = -opt.shift_reach; d <= opt.shift_reach; ++d) {
          if ((dy != 0 || d != 0) && site_free(c, x + d * site, y + dy)) {
            sites.emplace_back(std::abs(d) * site + std::abs(dy), x + d * site, y + dy);
          }
        }
      }
      std::sort(sites.begin(), sites.end());
      for (size_t k = 0; k < sites.size() && int(k) < opt.recover_moves; ++k) {
        const auto [d, nx, ny] = sites[k];
        if (attempt("move", [&] {
              std::vector<int> again;
              for (const auto& [n2, pi] : cinfo[c].pins) {
                if (!nets[n2].skip && std::find(again.begin(), again.end(), n2) == again.end()) {
                  rip(n2);
                  again.push_back(n2);
                }
              }
              move_cell(c, nx, ny);
              ++cinfo[c].moves;
              return again;
            })) {
          return true;
        }
      }
    }
    // 3. clear the tracks over the cell and reserve a way out for every pin of it (its second try, after the moves)
    if (try_reserve()) {
      return true;
    }
    // 4. the nets whose metal closes the pin in: next to its landings, and the region's boundary
    if (!access_blocked && attempt("blockers", rip_blockers)) {
      return true;
    }
    // 5. the nets the cheapest crossing route goes through
    if (opt.recover_victims > 0) {
      const auto victims = crossing_victims(ni);
      if (!victims.empty() && int(victims.size()) <= opt.recover_victims && attempt("cross", [&] {
            for (int v : victims) {
              rip(v);
            }
            return victims;
          })) {
        return true;
      }
    }
    // 6. a wide rip around the pin
    if (attempt("wide", [&] {
          auto blockers = find_blockers(ni, net.pins[pin], true);
          for (int b : blockers) {
            rip(b);
          }
          return blockers;
        })) {
      return true;
    }
    return false;
  }
  std::vector<int> shift_repair(int ni, const Pin& pin) {
    const int c = pin.comp;
    // An imported pose can be between rows. There are no planned neighbours
    // to bound a shift there. Keep the pose for the normal off-site check.
    if (c >= 0 && plan_pos[c] < 0) {
      return {};
    }
    if (c < 0 || !cinfo[c].movable || cinfo[c].moves >= opt.shift || pinned.count(c) || (cinfo[c].clock_sink && opt.flop_reach == 0) || anchored(c, ni)) {
      stat["moves_refused_anchored"] += c >= 0 && anchored(c, ni);
      return {};
    }
    const int cap = cinfo[c].clock_sink ? opt.flop_reach : opt.shift_cap;  // total sites away from the input pose
    // Judge new positions with the wires of the cell's nets left out; they are ripped only if a move is found.
    ++probe_tag;
    probing = true;
    for (const auto& [n2, pi] : cinfo[c].pins) {
      probe_skip[n2] = probe_tag;
    }
    const auto take_nets = [&] {
      std::vector<int> out{ni};
      for (const auto& [n2, pi] : cinfo[c].pins) {
        if (std::find(out.begin(), out.end(), n2) == out.end() && !nets[n2].skip) {
          stat["nets_ripped_for_moves"] += nets[n2].routed;
          rip(n2);
          out.push_back(n2);
        }
      }
      return out;
    };
    ++cinfo[c].moves;
    auto& comp = fp.components[c];
    int lo, hi;  // room among the placed neighbours, less the cells still planned in between
    plan_bounds(c, lo, hi);
    const int x = int(comp.place.x);
    int best = 0, best_score = 0;
    // A position is as good as its worst pin: the fewest access points any pin of the cell keeps there.
    const auto score_here = [&] {
      if (!comp_obstacles(c, false)) {
        return 0;
      }
      int score = INT32_MAX;
      for (const auto& [n2, pi] : cinfo[c].pins) {
        Pin tmp = nets[n2].pins[pi];
        pin_access(tmp, tmp.lef);
        int ok = 0;
        for (const auto& cd : tmp.cands) {
          ok += cand_usable(n2, cd);
        }
        score = std::min(score, ok);
      }
      return score;
    };
    for (int k = 1; k <= opt.shift_reach && best_score < 2; ++k) {
      for (int d : {-k, k}) {
        const int nx = x + d * site;
        if (nx < lo || nx + cinfo[c].w > hi || std::abs(nx - cinfo[c].x0) > cap * site) {
          continue;
        }
        comp.place.x = nx;
        if (const int score = score_here(); score > best_score) {
          best_score = score;
          best = d;
        }
      }
    }
    comp.place.x = x;
    if (best == 0) {
      auto more = opt.chain > 0 ? chain_push(ni, c) : std::vector<int>{};
      if (more.empty() && tile_move(ni, c)) {  // no room in this tile: the cheapest nearby tile takes the cell
        more = take_nets();
      }
      probing = false;
      stat["move_probes_without_move"] += more.empty();
      return more;  // nothing was ripped when no move was found
    }
    probing = false;
    const auto out = take_nets();
    count_pins(c, -1);
    cell_grid_update(c, -1);
    clear_cell_keeps(c);
    remove_owner(-10 - c);
    comp.place.x = x + best * site;
    comp_obstacles(c, true);
    anim_cell(c, "shift");
    if (cinfo[c].clock_sink) {
      ++stat["flop_moves"];
    }
    attach_cell(c);
    cell_grid_update(c, 1);
    if (opt.access_patterns && cinfo[c].shared_tracks) {
      reserve_cell(c);
    }
    ++stat["cell_moves"];
    stat["cell_move_sites"] += std::abs(best);
    return out;
  }
  // No free site next to the cell: push the run of cells between it and the nearest gap by one site.
  std::vector<int> chain_push(int ni, int c) {
    const auto& row = row_cells.at(int(fp.components[c].place.y));
    const auto span = row_span.at(int(fp.components[c].place.y));
    const int at = int(std::find(row.begin(), row.end(), c) - row.begin());
    if (plan.at(int(fp.components[c].place.y)).size() != row.size()) {
      return {};  // cells without a site are still planned into this row
    }
    for (int dir : {-1, 1}) {
      std::vector<int> chain;
      bool ok = false;
      for (int i = at; i >= 0 && i < int(row.size()) && int(chain.size()) < opt.chain; i += dir) {
        const int k = row[i];
        const auto& ci = cinfo[k];
        const int nx = int(fp.components[k].place.x) + dir * site;
        if (!ci.movable || pinned.count(k) || anchored(k, ni) || ci.moves >= opt.shift + 1
            || std::abs(nx - ci.x0) > (ci.clock_sink ? opt.flop_reach : opt.shift_cap) * site) {
          break;
        }
        chain.push_back(k);
        const int j = i + dir;
        const int edge = dir > 0 ? (j < int(row.size()) ? int(fp.components[row[j]].place.x) : span.second)
                                 : (j >= 0 ? int(fp.components[row[j]].place.x) + cinfo[row[j]].w : span.first);
        const int gap = dir > 0 ? edge - (int(fp.components[k].place.x) + ci.w) : int(fp.components[k].place.x) - edge;
        if (gap >= site) {
          ok = true;
          break;
        }
      }
      if (!ok) {
        continue;
      }
      // does the blocked cell get an access for every pin at the new site?
      auto& comp = fp.components[c];
      const int x = int(comp.place.x);
      comp.place.x = x + dir * site;
      int score = INT32_MAX;
      for (const auto& [n2, pi] : cinfo[c].pins) {
        Pin tmp = nets[n2].pins[pi];
        pin_access(tmp, tmp.lef);
        int good = 0;
        for (const auto& cd : tmp.cands) {
          good += cand_usable(n2, cd);
        }
        score = std::min(score, good);
      }
      comp.place.x = x;
      if (score < 1) {
        continue;
      }
      bool fits = true;  // upper-layer shapes of every pushed cell must clear the wires that stay
      for (int k : chain) {
        fp.components[k].place.x += dir * site;
        fits = fits && comp_obstacles(k, false);
        fp.components[k].place.x -= dir * site;
      }
      if (!fits) {
        ++stat["chain_refused_by_shapes"];
        continue;
      }
      std::vector<int> out{ni};
      for (int k : chain) {
        for (const auto& [n2, pi] : cinfo[k].pins) {
          if (std::find(out.begin(), out.end(), n2) == out.end() && !nets[n2].skip) {
            rip(n2);
            out.push_back(n2);
          }
        }
      }
      for (int k : chain) {
        count_pins(k, -1);
        cell_grid_update(k, -1);
        clear_cell_keeps(k);
        remove_owner(-10 - k);
        fp.components[k].place.x += dir * site;
      }
      for (int k : chain) {
        anim_cell(k, "chain");
        comp_obstacles(k, true);
        attach_cell(k);
        cell_grid_update(k, 1);
        ++cinfo[k].moves;
        ++stat["cell_moves"];
        ++stat["cell_move_sites"];
        if (cinfo[k].clock_sink) {
          ++stat["flop_moves"];
        }
      }
      if (opt.access_patterns) {
        for (int k : chain) {
          if (cinfo[k].shared_tracks) {
            reserve_cell(k);
          }
        }
      }
      ++stat["chain_pushes"];
      return out;
    }
    return {};
  }
  // ---------- transactions: a repair that does not route more is undone ----------
  // A routed net's route as it is in the tracks and cut layers, to put back exactly after a repair that ripped it did
  // not pay off. Cheap (the net's own pieces), unlike a copy of the router.
  struct Saved_route {
    int net = -1;
    bool routed = false;
    int8_t routed_by = -1;                 // the wire ledger's phase of the saved route
    std::vector<std::array<int, 4>> segs;  // layer, track, lo, hi
    std::vector<Via_rec> vias;
    std::vector<Cut> bars;
    std::vector<std::pair<int, char>> pins;  // used, conn
    int fail_pin = -1, fail_other = -1, fail_cell = -1, trapped_port = -1;
    std::vector<int> fail_pocket_owners;
    std::string fail_why;  // why it failed last, for a net that was not routed
    bool guide_failed = false;
  };
  Saved_route save_route(int n) const {
    Saved_route s;
    s.net = n;
    s.routed = nets[n].routed;
    s.routed_by = nets[n].routed_by;
    s.guide_failed = nets[n].guide_failed;
    if (!s.routed) {
      s.fail_pin = nets[n].fail_pin;
      s.fail_other = nets[n].fail_other;
      s.fail_cell = nets[n].fail_cell;
      s.fail_pocket_owners = nets[n].fail_pocket_owners;
      s.trapped_port = nets[n].trapped_port;
      s.fail_why = nets[n].fail_why;
      return s;
    }
    take_shape(s);
    return s;
  }
  void take_shape(Saved_route& s) const {  // the metal and the pin accesses of s.net as they are, whole or in parts
    const int n = s.net;
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(n, l)) {
        for (const auto& sg : L[l].tr[t].s) {
          if (sg.net == n) {
            s.segs.push_back({int(l), t, sg.lo, sg.hi});
          }
        }
      }
    }
    s.vias = nets[n].vias;
    s.bars = nets[n].bars;
    for (const auto& p : nets[n].pins) {
      s.pins.emplace_back(p.used, char(p.conn));
    }
  }
  // The net is ripped (or never routed since): its saved route goes back in. Keep-outs that came back with the rip give
  // way to it, as they gave way to the route the first time.
  void restore_route(const Saved_route& s) {
    const int n = s.net;
    rip(n);
    if (!s.routed) {
      return;
    }
    auto& net = nets[n];
    for (const auto& [l, t, lo, hi] : s.segs) {
      auto& T = L[l].tr[t].s;
      const int e2e = L[l].e2e;
      T.erase(std::remove_if(T.begin(), T.end(), [&](const Seg& sg) { return is_keep(sg.net) && sg.hi >= lo - e2e && sg.lo <= hi + e2e; }), T.end());
      block(l, t, lo, hi, n);
      tracks_for(n, l).insert(t);
    }
    for (const auto& v : s.vias) {
      add_cut(v.cl, v.x, v.y, n);
    }
    net.vias = s.vias;
    for (const auto& b : s.bars) {
      pad_metal(0, b, true);
    }
    net.bars = s.bars;
    for (size_t i = 0; i < s.pins.size() && i < net.pins.size(); ++i) {
      net.pins[i].used = s.pins[i].first;
      net.pins[i].conn = s.pins[i].second;
    }
    set_routed(net, true);
    net.routed_by = s.routed_by;
    net.failed = false;
    clear_esc_keeps(n);
    cell_grid_net(n, -1);
    after_route(n);
  }
  // A cell (its nets ripped) to a free site; the row plan follows, as in tile_move.
  void move_cell(int c, int nx, int ny) {
    const int x = int(fp.components[c].place.x), y = int(fp.components[c].place.y);
    count_pins(c, -1);
    cell_grid_update(c, -1);
    clear_cell_keeps(c);
    remove_owner(-10 - c);
    auto& v = row_cells[y];
    v.erase(std::find(v.begin(), v.end(), c));
    if (ny != y || nx != x) {
      auto& from = plan[plan_y[c]];
      from.erase(std::find(from.begin(), from.end(), c));
      reindex(plan_y[c]);
      auto& to = plan[ny];
      const auto& rv = row_cells[ny];
      const auto next = std::lower_bound(rv.begin(), rv.end(), nx, [&](int a, int xx) { return fp.components[a].place.x < xx; });
      to.insert(next == rv.end() ? to.end() : to.begin() + plan_pos[*next], c);
      reindex(ny);
    }
    anim_kind = "recover";
    apply_site(c, nx, ny);  // attach_cell accounts for the pins at the new site
    anim_kind = "settle";
  }
  // Is (x, y) a free site for the settled cell c: inside the row, no other cell over it, no cell still waiting for a
  // site planned between its neighbours there, and the cell's own shapes clear the metal that is there.
  bool site_free(int c, int x, int y) {
    const auto sp = row_span.find(y);
    if (sp == row_span.end() || x < sp->second.first || x + cinfo[c].w > sp->second.second || (x - sp->second.first) % site) {
      return false;
    }
    if (!row_takes(c, y)) {
      return false;
    }
    int left = -1, right = -1;
    for (int o : row_cells[y]) {
      if (o == c) {
        continue;
      }
      const int ox = int(fp.components[o].place.x);
      if (ox < x + cinfo[c].w && ox + cinfo[o].w > x) {
        return false;
      }
      if (ox + cinfo[o].w <= x) {
        left = o;
      } else if (right < 0) {
        right = o;
      }
    }
    if (pending_between(y, left, right) > (plan_y[c] == y ? 1 : 0)) {
      return false;
    }
    auto& comp = fp.components[c];
    const auto keep = comp.place;
    comp.place.x = x;
    comp.place.y = y;
    comp.place.orientation = site_orientation(c, y);
    const bool fits = comp_obstacles(c, false);
    comp.place = keep;
    return fits;
  }
  bool movable_cell(int c) const {
    return c >= 0 && cinfo[c].movable && cinfo[c].settled && !pinned.count(c) && !(cinfo[c].clock_sink && opt.flop_reach == 0) && !cinfo[c].fixed_wire;
  }
  // A transaction records the first state of every net a repair rips (rip) and of every cell it moves (remove_owner).
  // It ends with the nets it touched routed again: kept when more of them are routed than before, else undone exactly.
  struct Txn_cell {
    int c, plan_y, moves;
    Ann_place pose;
  };
  struct Txn {
    livehd::gcell::Route_ledger::Journal global_routes;
    std::vector<Saved_route> saved;
    std::vector<Txn_cell> cells;
    std::set<int> seen_nets, seen_cells;
  };
  std::optional<Txn> txn;
  void txn_net(int n) {
    if (txn && txn->seen_nets.insert(n).second) {
      txn->saved.push_back(save_route(n));
    }
  }
  void txn_cell(int c) {
    if (txn && txn->seen_cells.insert(c).second) {
      txn->cells.push_back({c, plan_y[c], cinfo[c].moves, fp.components[c].place});
    }
  }
  bool atomic_pass = false;                           // the current repair pass is recovery 2 as transactions (opt.atomic, until one gains nothing)
  int64_t atomic_e0 = -1, atomic_budget = INT64_MAX;  // expansions when the transactions began, and their budget
  int atomic_dry_run = 0;                             // transactions in a row that gained nothing (the txn_max_dry_run statistic)
  void txn_begin() { txn.emplace(); }
  // Where kept transactions changed the routes (the pin boxes of their nets), in order. A failed net whose repairs were
  // all undone is tried again in a later pass only when something changed near it since its last try: the same state
  // gives the same answer.
  std::vector<std::array<int, 4>> kept_boxes;
  std::vector<int> recover_seen;  // per net: kept_boxes.size() at its last repair attempt (-1: never)
  std::array<int, 4> net_box(int n) const {
    std::array<int, 4> b{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    for (const auto& p : nets[n].pins) {
      b = {std::min(b[0], p.cx), std::min(b[1], p.cy), std::max(b[2], p.cx), std::max(b[3], p.cy)};
    }
    return b;
  }
  bool changed_near(int n) const {
    if (size_t(n) >= recover_seen.size() || recover_seen[n] < 0) {
      return true;
    }
    auto b = net_box(n);
    const int mx = 2 * tile_w, my = 2 * tile_h;
    for (size_t i = size_t(recover_seen[n]); i < kept_boxes.size(); ++i) {
      const auto& k = kept_boxes[i];
      if (k[0] <= b[2] + mx && b[0] - mx <= k[2] && k[1] <= b[3] + my && b[1] - my <= k[3]) {
        return true;
      }
    }
    return false;
  }
  int txn_calls_used = 0;  // route calls the repairs of the current failed net made (budget opt.txn_calls)
  int64_t recover_e0 = 0;  // expansions when the repairs of the current failed net began
  // The repairs of one failed net may search opt.recover_expand times the per-call budget in all (deterministic).
  bool recover_spent() const { return opt.recover_expand > 0 && expansions - recover_e0 > int64_t(opt.recover_expand * double(opt.max_expand)); }
  // Route the nets the repair left unrouted, `first` ahead of the others; the transaction stays when it routed more of
  // its nets than were routed before it, else everything goes back. Returns the nets gained (0 when undone).
  int txn_end(int first, const std::vector<int>& extra, bool chain = true) {
    for (int n : extra) {
      txn_net(n);
    }
    txn_net(first);
    std::vector<int> order{first};
    for (const auto& s : txn->saved) {
      if (s.net != first) {
        order.push_back(s.net);
      }
    }
    int before = 0, after = 0;
    bool first_ok = true;
    // A net that fails inside the transaction (the one the repair is for, or one it ripped) rips what closes it in and
    // tries again (opt.ripup rounds per net); the nets it rips go to the back of the list. The transaction is a whole
    // rip-up chain, bounded by opt.txn_calls route calls, and judged once at the end.
    std::map<int, int> rounds;
    int calls = 0;  // this transaction's route calls (opt.txn_calls); txn_calls_used sums a net's
    for (size_t k = 0; k < order.size(); ++k) {
      const int n = order[k];
      auto& net = nets[n];
      if (net.routed || net.skip || net.held || !first_ok) {
        continue;
      }
      net.failed = false;
      const int64_t e0 = expansions;
      ++calls;
      bool ok = route_net(n);
      while (chain && !ok && net.fail_pin >= 0 && rounds[n] < opt.ripup + opt.shift && calls < opt.txn_calls && !recover_spent()) {
        // what the old queue did with a failed net: slide its cell (shift, chain, tile move), else rip what closes it in
        const auto why = net.fail_why;
        const bool access_blocked = why == "source-blocked" || why == "root-blocked" || why == "pocket-blocked";
        std::vector<int> again;
        rip(n);
        if (opt.shift > 0 && (access_blocked || why == "no-path")) {
          again = shift_repair(n, net.pins[net.fail_pin]);
        }
        if (again.empty() && rounds[n] < opt.ripup + opt.shift) {
          again = find_blockers(n, net.pins[net.fail_pin], false);
          if (why == "pocket-blocked" || why == "root-blocked") {
            for (int b : net.fail_pocket_owners) {
              if (int(again.size()) >= opt.rip_width + std::max(0, opt.pocket_rip)) {
                break;
              }
              if (nets[b].routed && std::find(again.begin(), again.end(), b) == again.end() && !nets[b].clock) {
                again.push_back(b);
              }
            }
          }
          again.erase(std::remove(again.begin(), again.end(), first), again.end());  // the repaired net stays
          for (int b : again) {
            rip(b);
          }
        }
        if (again.empty()) {
          break;
        }
        ++rounds[n];
        for (int b : again) {
          if (b != n && !nets[b].routed) {
            order.push_back(b);
          }
        }
        ++stat["txn_chain_rounds"];
        net.failed = false;
        ++calls;
        ok = route_net(n);
      }
      net.expanded += expansions - e0;
      if (ok) {
        anim_route(n, "recover");
        after_route(n);
      } else {
        rip(n);
        net.failed = true;
        if (n == first) {
          first_ok = false;  // the net the repair was for does not route: the others need not be tried
        }
      }
    }
    txn_calls_used += calls;
    for (const auto& s : txn->saved) {
      before += s.routed;
      after += nets[s.net].routed;
    }
    if (!opt.trace.empty() && nets[first].name == opt.trace) {
      std::cerr << "txn for " << nets[first].name << " (" << rip_reason << "): nets " << txn->saved.size() << " routed before " << before << " after " << after
                << " first " << (nets[first].routed ? "routed" : "failed") << " calls " << calls << " lost:";
      for (const auto& s : txn->saved) {
        if (s.routed && !nets[s.net].routed) {
          std::cerr << ' ' << nets[s.net].name << '(' << nets[s.net].fail_why << ')';
        }
      }
      std::cerr << '\n';
    }
    bool lost_one = false;  // a local transaction must reconnect every net it ripped
    for (const auto& s : txn->saved) {
      lost_one = lost_one || (s.routed && !nets[s.net].routed);
    }
    if (after > before && (chain || !lost_one)) {
      for (const auto& s : txn->saved) {
        kept_boxes.push_back(net_box(s.net));
      }
      stat["txn_kept"] += 1;
      stat["txn_nets_gained"] += after - before;
      txn.reset();
      return after - before;
    }
    txn_undo();
    return 0;
  }
  // Everything back as it was when the transaction began. in_parts: also nets that are routed in part have metal.
  void txn_undo() {
    auto t = std::move(*txn);
    txn.reset();
    for (const auto& s : t.saved) {
      if (nets[s.net].routed || in_parts) {
        rip(s.net);
      }
    }
    for (auto it = t.cells.rbegin(); it != t.cells.rend(); ++it) {  // cells back where they were
      const auto& tc = *it;
      if (int(fp.components[tc.c].place.x) != int(tc.pose.x) || int(fp.components[tc.c].place.y) != int(tc.pose.y)) {
        move_cell(tc.c, int(tc.pose.x), int(tc.pose.y));
      }
      cinfo[tc.c].moves = tc.moves;
    }
    for (const auto& s : t.saved) {
      if (s.routed) {
        restore_route(s);
      } else {  // a net that was not routed fails as it did before the transaction
        auto& n2 = nets[s.net];
        n2.failed = true;
        n2.fail_pin = s.fail_pin;
        n2.fail_other = s.fail_other;
        n2.fail_cell = s.fail_cell;
        n2.fail_pocket_owners = s.fail_pocket_owners;
        n2.trapped_port = s.trapped_port;
        n2.fail_why = s.fail_why;
      }
    }
    for (const auto& s : t.saved) {
      if (in_parts) {
        nets[s.net].guide_failed = s.guide_failed;
        if (!s.routed) {
          rip(s.net);  // without metal: it puts back the keep-outs of an open net that the others were in the way of
        }
      }
    }
    if (route_ledger) {
      route_ledger->restore(t.global_routes);
    }
    stat[in_parts ? "partial_undone" : "txn_undone"] += 1;
  }

  // ---------- repair in parts (opt.partial_ripup) ----------
  // A net that finds no way of its own may go through the wires of others. Only the metal in its way is taken out. What is
  // left of a crossed net stays where it is, and short searches join its parts again. They may cross other nets in turn, and
  // a place that was taken gets dearer each time. It is one transaction: every net it touched ends connected, or everything
  // goes back. The idea is from Agentic-EDA (docs/acknowledgement.html).
  static int wire_at(const Saved_route& s, int l, int t, int at) {  // segments are in order of layer, track and start
    auto it = std::upper_bound(s.segs.begin(), s.segs.end(), std::array<int, 4>{l, t, at, INT32_MAX});
    return it != s.segs.begin() && (*--it)[0] == l && (*it)[1] == t && (*it)[3] >= at ? int(it - s.segs.begin()) : -1;
  }
  int wire_at_xy(const Saved_route& s, int l, int x, int y) const {
    const int t = l < 0 || l >= int(L.size()) ? -1 : find(L[l].tc, L[l].horiz ? y : x);
    return t < 0 ? -1 : wire_at(s, l, t, L[l].horiz ? x : y);
  }
  int along(const Cand& c) const { return L[c.L].horiz ? c.x : c.y; }
  bool pin_metal_only(int n, const std::array<int, 4>& w) const {
    return std::ranges::any_of(own[n], [&](const Own& o) { return o.l == w[0] && o.t == w[1] && o.lo <= w[2] && w[3] <= o.hi; });
  }
  // The connected parts of a route: one number per wire, then one per pin.
  std::vector<int> parts_of(const Saved_route& s) const {
    const int n = s.net, wires = int(s.segs.size());
    std::vector<int> up(s.segs.size() + nets[n].pins.size());
    std::iota(up.begin(), up.end(), 0);
    const auto root = [&](int i) {
      while (up[i] != i) {
        i = up[i] = up[up[i]];
      }
      return i;
    };
    const auto join = [&](int a, int b) {
      if (a >= 0 && b >= 0) {
        up[root(a)] = root(b);
      }
    };
    for (const auto& v : s.vias) {
      join(wire_at_xy(s, v.cl, v.x, v.y), wire_at_xy(s, v.cl - 1, v.x, v.y));
    }
    for (size_t p = 0; p < nets[n].pins.size(); ++p) {
      if (s.pins[p].first >= 0) {
        const auto& c = nets[n].pins[p].cands[s.pins[p].first];
        join(wires + int(p), wire_at(s, c.L, c.t, along(c)));
        if (c.jog != 0) {
          join(wires + int(p), wire_at(s, 0, c.t - c.jog, along(c)));
          if (std::abs(c.jog) == 2) {
            join(wires + int(p), wire_at(s, 0, c.t - c.jog / 2, along(c)));
          }
        }
      }
    }
    for (const auto& o : own[n]) {
      join(wires + o.pin, wire_at(s, o.l, o.t, (o.lo + o.hi) / 2));
    }
    if (const auto it = port_bridges.find(n); it != port_bridges.end()) {
      for (size_t i : it->second) {
        join(wires + jogs[i].pin, wire_at(s, jogs[i].l, jogs[i].t, jogs[i].at));
        join(wires + jogs[i].pin, wire_at(s, jogs[i].l, jogs[i].ta, jogs[i].at));
      }
    }
    for (size_t i = 0; i < up.size(); ++i) {
      up[i] = root(int(i));
    }
    return up;
  }
  // A ripped net gets back what still fits of its route `s`, without the loose ends. True when nothing is missing.
  bool put_back(const Saved_route& s) {
    struct Wire {
      int l, t, lo, hi;
      bool changed = false, trimmed = false;
    };
    const int n = s.net;
    auto& net = nets[n];
    std::vector<Wire> wires;
    for (const auto& [l, t, lo, hi] : s.segs) {
      wires.push_back({l, t, lo, hi});
    }
    auto vias = s.vias;
    std::vector<int> used;
    for (const auto& p : s.pins) {
      used.push_back(p.first);
    }
    const auto at = [&](int l, int t, int a) {
      auto it = std::upper_bound(wires.begin(), wires.end(), a, [&](int v, const Wire& w) { return std::tie(l, t, v) < std::tie(w.l, w.t, w.lo); });
      if (it == wires.begin() || (--it)->l != l || it->t != t || it->hi < a) {
        return -1;
      }
      const int room = it->trimmed ? L[l].ext : 0;  // a cut end leaves the pad of a via no metal to sit on
      return it->lo + room <= a && a + room <= it->hi ? int(it - wires.begin()) : -1;
    };
    const auto at_xy = [&](int l, int x, int y) {
      const int t = l < 0 || l >= int(L.size()) ? -1 : find(L[l].tc, L[l].horiz ? y : x);
      return t < 0 ? -1 : at(l, t, L[l].horiz ? x : y);
    };
    for (int round = 0;; ++round) {
      std::vector<Wire> fit;  // the stretches others leave free
      for (const auto& w : wires) {
        const auto& ly = L[w.l];
        int from = w.lo;
        bool hit = false;
        for (const auto& sg : ly.tr[w.t].s) {
          if (sg.net == n || own_keep(sg.net, n) || sg.hi <= w.lo - ly.e2e || sg.lo >= w.hi + ly.e2e) {
            continue;
          }
          hit = true;
          if (sg.lo - ly.e2e > from) {
            fit.push_back({w.l, w.t, from, sg.lo - ly.e2e, true, true});
          }
          from = std::max(from, sg.hi + ly.e2e);
        }
        if (!hit) {
          fit.push_back(w);
        } else if (from < w.hi) {
          fit.push_back({w.l, w.t, from, w.hi, true, true});
        }
      }
      wires.swap(fit);
      std::erase_if(vias, [&](const Via_rec& v) { return !cut_ok(v.cl, v.x, v.y, n); });
      struct Ends {
        int count = 0, lo = INT32_MAX, hi = INT32_MIN;
        bool pin = false;
      };
      std::vector<Ends> ends;
      for (bool again = true; again;) {  // from the loose ends inwards
        again = false;
        ends.assign(wires.size(), {});
        // A cut can strand a loop whose wires still have two ends each.
        // Keep every component with a pin, even if its other pins need
        // reconnecting later. The extra index represents any pin contact.
        const size_t contact = wires.size();
        ph::Index_union_find attached(contact + 1);
        const auto attach = [&](int w, int lo, int hi, bool pin) {
          if (w >= 0) {
            auto& e = ends[w];
            ++e.count;
            e.lo = std::min(e.lo, lo);
            e.hi = std::max(e.hi, hi);
            e.pin = e.pin || pin;
            if (pin) {
              attached.merge(contact, w);
            }
          }
        };
        for (size_t p = 0; p < used.size(); ++p) {
          if (used[p] < 0) {
            continue;
          }
          const auto& c = net.pins[p].cands[used[p]];
          const int a = along(c), w = at(c.L, c.t, a), w2 = c.jog != 0 ? at(0, c.t - c.jog, a) : w;
          const bool cut = c.cut < 0 || std::ranges::any_of(vias, [&](const Via_rec& v) { return v.cl == c.cut && v.x == c.x && v.y == c.y; });
          const int mid = std::abs(c.jog) == 2 ? at(0, c.t - c.jog / 2, a) : w;
          if (w < 0 || w2 < 0 || mid < 0 || !cut) {
            std::erase_if(vias, [&](const Via_rec& v) { return v.cl == c.cut && v.x == c.x && v.y == c.y; });
            for (int e : {w, w2, mid}) {
              if (e >= 0) {
                wires[e].changed = true;
              }
            }
            used[p] = -1;
            again = true;
            continue;
          }
          attach(w, a, a, true);
          if (c.jog != 0) {
            attach(w2, a, a, true);
            if (std::abs(c.jog) == 2) {
              attach(mid, a, a, true);
            }
          }
        }
        for (const auto& o : own[n]) {
          attach(at(o.l, o.t, (o.lo + o.hi) / 2), o.lo, o.hi, true);
        }
        if (const auto it = port_bridges.find(n); it != port_bridges.end()) {
          for (size_t i : it->second) {
            attach(at(jogs[i].l, jogs[i].t, jogs[i].at), jogs[i].at, jogs[i].at, true);
            attach(at(jogs[i].l, jogs[i].ta, jogs[i].at), jogs[i].at, jogs[i].at, true);
          }
        }
        for (size_t i = vias.size(); i-- > 0;) {
          const auto v = vias[i];
          int pin_layer_of = -2;  // the layer of the wire a pin's own via lands on
          for (size_t p = 0; p < used.size(); ++p) {
            if (used[p] >= 0) {
              const auto& c = net.pins[p].cands[used[p]];
              pin_layer_of = c.cut == v.cl && c.x == v.x && c.y == v.y ? c.L : pin_layer_of;
            }
          }
          const int up = at_xy(v.cl, v.x, v.y), down = at_xy(v.cl - 1, v.x, v.y);
          if ((up < 0 && pin_layer_of != v.cl - 1) || (down < 0 && pin_layer_of != v.cl)) {
            for (int e : {up, down}) {
              if (e >= 0) {
                wires[e].changed = true;
              }
            }
            vias.erase(vias.begin() + std::ptrdiff_t(i));
            again = true;
            continue;
          }
          if (up >= 0 && down >= 0) {
            attached.merge(up, down);
          }
          for (int e : {up, down}) {
            if (e >= 0) {
              const int a = L[wires[e].l].horiz ? v.x : v.y;
              attach(e, a, a, false);
            }
          }
        }
        for (size_t i = wires.size(); i-- > 0;) {
          if ((ends[i].count == 1 && !ends[i].pin) || attached.find(i) != attached.find(contact)) {
            wires.erase(wires.begin() + std::ptrdiff_t(i));
            ends.erase(ends.begin() + std::ptrdiff_t(i));
            again = true;
          }
        }
      }
      bool fits = true;
      for (const auto& o : own[n]) {
        tracks_for(n, o.l).insert(o.t);
      }
      std::vector<char> gone(wires.size(), 0);
      for (size_t i = 0; i < wires.size(); ++i) {
        const auto& w = wires[i];
        const auto& ly = L[w.l];
        int lo = w.lo, hi = w.hi, min = w.hi - w.lo;
        if (pin_metal_only(n, {w.l, w.t, std::max(lo, ends[i].lo), std::min(hi, ends[i].hi)}) && (w.changed || pin_metal_only(n, {w.l, w.t, lo, hi}))) {
          continue;  // the rip put the pin's own metal back
        }
        if (w.changed) {
          lo = std::max(lo, ends[i].lo - ly.ext);
          hi = std::min(hi, ends[i].hi + ly.ext);
          min = ly.minlen;
          for (const auto& v : vias) {
            const int a = ly.horiz ? v.x : v.y, across = ly.horiz ? v.y : v.x;
            if (ly.tc[w.t] == across && lo <= a && a <= hi) {
              min = std::min(min, v.cl == w.l ? ly.minlen_dn : v.cl == w.l + 1 ? ly.minlen_up : ly.minlen);
            }
          }
        }
        Undo undo;
        bool placed = place(w.l, w.t, lo, hi, n, undo, min);
        if (placed && ly.wide_pad) {
          const auto& T = ly.tr[w.t].s;
          auto it = std::upper_bound(T.begin(), T.end(), lo, [](int v, const Seg& sg) { return v < sg.lo; });
          placed = it == T.begin() || (--it)->net != n || wire_clear_of_pads(w.l, w.t, it->lo, it->hi, n);
        }
        if (!placed) {
          restore(undo);
          gone[i] = 1;
          fits = false;
          continue;
        }
        tracks_for(n, w.l).insert(w.t);
      }
      std::vector<Via_rec> kept;
      for (const auto& v : vias) {
        if (!cut_ok(v.cl, v.x, v.y, n)) {
          fits = false;
          continue;
        }
        add_cut(v.cl, v.x, v.y, n);
        net.vias.push_back(v);
        kept.push_back(v);
      }
      for (size_t p = 0; p < used.size(); ++p) {
        if (used[p] >= 0 && net.pins[p].cands[used[p]].jog != 0) {
          const auto bar = jog_bar(net.pins[p].cands[used[p]], n);
          if (!rect_clear(0, bar, n)) {
            used[p] = -1;
            fits = false;
            continue;
          }
          pad_metal(0, bar, true);
          net.bars.push_back(bar);
        }
      }
      if (fits) {
        break;
      }
      rip(n);
      clear_esc_keeps(n);
      vias.swap(kept);
      if (round == 6) {
        wires.clear();
        vias.clear();
        std::fill(used.begin(), used.end(), -1);
        for (const auto& o : own[n]) {
          tracks_for(n, o.l).insert(o.t);
        }
        break;
      }
      std::vector<Wire> left;
      for (size_t i = 0; i < wires.size(); ++i) {
        if (!gone[i]) {
          left.push_back(wires[i]);
        }
      }
      wires.swap(left);
    }
    for (size_t p = 0; p < used.size(); ++p) {
      net.pins[p].used = used[p];
    }
    const bool whole = parts_left(n) == 1;
    for (auto& p : net.pins) {
      p.conn = whole || p.used >= 0;  // a pin with metal on a track can be joined there, without an access
    }
    return whole;
  }
  int parts_left(int n) const {
    Saved_route s;
    s.net = n;
    take_shape(s);
    auto part = parts_of(s);
    part.erase(part.begin(), part.begin() + std::ptrdiff_t(s.segs.size()));
    std::ranges::sort(part);
    return int(std::unique(part.begin(), part.end()) - part.begin());
  }
  // The nets with metal in the way of a path. `wide`: also those next to it, which the fitted wires may reach.
  std::set<int> in_the_way(int ni, const std::vector<Run>& runs, const std::vector<Via_rec>& vias, bool wide) const {
    std::set<int> out;
    const auto metal = [&](int l, int t, int lo, int hi) {
      const auto& T = L[l].tr[t].s;
      for (auto it = std::lower_bound(T.begin(), T.end(), lo, [](const Seg& sg, int v) { return sg.hi <= v; }); it != T.end() && it->lo < hi; ++it) {
        if (const int o = owner_net(it->net); o >= 0 && o != ni && rippable[o]) {
          out.insert(o);
        }
      }
    };
    for (const auto& r : runs) {
      const auto& ly = L[r.l];
      const int reach = ly.e2e + ly.ext + (wide ? ly.minlen + 2 * ly.pitch : 0);
      for (int t : {r.t, r.t - 1, r.t + 1}) {
        if (t == r.t || (wide && adjacent(r.l, r.t, t))) {
          metal(r.l, t, r.lo - reach, r.hi + reach);
        }
      }
    }
    for (const auto& v : vias) {
      if (!wide && cut_ok(v.cl, v.x, v.y, ni)) {
        continue;
      }
      const auto& cl = CL[v.cl];
      for (int l : {v.cl - 1, v.cl}) {
        if (l < 0) {
          continue;
        }
        const auto& ly = L[l];
        const int c = ly.horiz ? v.y : v.x, a = ly.horiz ? v.x : v.y;
        const int across = std::max(2 * ly.pitch, (l == v.cl ? cl.upper_keep_across : cl.lower_keep_across) + ly.pitch);
        const int reach = std::max(ly.e2e + ly.ext, cl.space + 2 * std::max(cl.hx, cl.hy)) + (l == v.cl ? cl.upper_keep_along : cl.lower_keep_along);
        for (auto t = std::lower_bound(ly.tc.begin(), ly.tc.end(), c - across); t != ly.tc.end() && *t <= c + across; ++t) {
          metal(l, int(t - ly.tc.begin()), a - reach, a + reach);
        }
      }
    }
    return out;
  }
  // Joins the parts of net n, or gives up, at the latest after expansion `end`. `own_way`: look for a free way before
  // crossing others. `cut`: the nets that lost metal.
  bool join_parts(int n, bool own_way, int64_t end, std::vector<int>& cut) {
    auto& net = nets[n];
    for (size_t left = 2 * net.pins.size() + 4; left-- > 0;) {
      Saved_route s;
      s.net = n;
      take_shape(s);
      const auto part = parts_of(s);
      const size_t W = s.segs.size();
      std::map<int, std::pair<int64_t, int>> size;  // per part with a pin: its routed wire and one of its pins
      for (size_t p = 0; p < net.pins.size(); ++p) {
        size.try_emplace(part[W + p], 0, int(p));
      }
      if (size.size() == 1) {
        for (auto& p : net.pins) {
          p.conn = true;
        }
        return true;
      }
      for (size_t i = 0; i < W; ++i) {
        if (const auto it = size.find(part[i]); it != size.end() && !pin_metal_only(n, s.segs[i])) {
          it->second.first += s.segs[i][3] - s.segs[i][2] + 1;
        }
      }
      // from the part with the least wire (a bare pin first) to the nearest wire of the others, or to the nearest bare pin
      int from = -1;
      bool wires_left = false;
      for (const auto& [id, q] : size) {
        if (from < 0 || q.first < size[from].first) {
          from = id;
        }
      }
      for (const auto& [id, q] : size) {
        wires_left = wires_left || (id != from && q.first > 0);
      }
      const bool bare = size[from].first == 0;
      auto& pin = net.pins[size[from].second];
      const auto box = [&](size_t i) {
        const auto& [l, t, lo, hi] = s.segs[i];
        const int c = L[l].tc[t];
        return L[l].horiz ? Window{lo, c, hi, c} : Window{c, lo, c, hi};
      };
      std::vector<Window> here;
      for (size_t i = 0; i < W && !bare; ++i) {
        if (part[i] == from) {
          here.push_back(box(i));
        }
      }
      if (bare) {
        here.push_back({pin.cx, pin.cy, pin.cx, pin.cy});
      }
      int64_t near = INT64_MAX;
      Window a{}, b{};  // the nearest pair: where it starts, where it aims
      int other = -1;   // a bare pin to aim at
      const auto aim_at = [&](const Window& to, int to_pin) {
        for (const auto& h : here) {
          const auto gap = [](int l1, int h1, int l2, int h2, int& p1, int& p2) {
            p1 = l2 > h1 ? h1 : h2 < l1 ? l1 : std::max(l1, l2);
            p2 = l2 > h1 ? l2 : h2 < l1 ? h2 : std::max(l1, l2);
            return std::abs(int64_t(p1) - p2);
          };
          int x1, x2, y1, y2;
          const int64_t d = gap(h.xl, h.xh, to.xl, to.xh, x1, x2) + gap(h.yl, h.yh, to.yl, to.yh, y1, y2);
          if (d < near) {
            near = d;
            a = {x1, y1, x1, y1};
            b = {x2, y2, x2, y2};
            other = to_pin;
          }
        }
      };
      for (size_t i = 0; i < W && wires_left; ++i) {
        if (const auto it = size.find(part[i]); it != size.end() && it->first != from && it->second.first > 0) {
          aim_at(box(i), -1);
        }
      }
      for (const auto& [id, q] : size) {
        if (!wires_left && id != from) {
          const auto& p = net.pins[q.second];
          aim_at({p.cx, p.cy, p.cx, p.cy}, q.second);
        }
      }
      const auto stops = [&](const std::array<int, 4>& w, auto&& f) {  // where a wire that ends there is one with w
        const auto& ly = L[w[0]];
        const int m = ly.e2e + ly.ext - 1;
        for (auto k = std::lower_bound(ly.stops.begin(), ly.stops.end(), w[2] - m); k != ly.stops.end() && *k <= w[3] + m; ++k) {
          f(w[0], w[1], int(k - ly.stops.begin()));
        }
      };
      std::vector<Cand> starts;
      if (bare) {
        starts = pin.cands;
      } else {
        for (size_t i = 0; i < W; ++i) {
          if (part[i] == from) {
            stops(s.segs[i], [&](int l, int t, int k) {
              Cand c;
              c.L = l;
              c.t = t;
              c.s = k;
              xy(l, t, k, c.x, c.y);
              starts.push_back(c);
            });
          }
        }
        if (starts.size() > 400) {
          const auto far = [&](const Cand& c) { return std::abs(c.x - a.xl) + std::abs(c.y - a.yl); };
          std::ranges::stable_sort(starts, {}, far);
          starts.resize(400);
        }
      }
      // two tries among free tracks, then through the others
      const int m0 = std::max(opt.margin, int(near / 16));
      struct Try {
        bool relax;
        int margin;
        int64_t budget;
      };
      const std::array<Try, 5> tries{
          {{false, m0, 12000 + int64_t(double(near) / unit)},
           {false, 6 * m0, 40000},
           {true, m0, 40000},
           {true, 6 * m0, 80000},
           {true, INT32_MAX / 4, 2000000}}
      };
      bool joined = false;
      ban.clear();
      for (size_t k = own_way ? 0 : 2, commits = 0; k < tries.size() && !joined && expansions < end;) {
        const auto& y = tries[k];
        const Window w{std::min(a.xl, b.xl) - y.margin, std::min(a.yl, b.yl) - y.margin, std::max(a.xh, b.xh) + y.margin, std::max(a.yh, b.yh) + y.margin};
        rippable[n] = 0;
        relax_all = y.relax;
        clear_marks();
        std::vector<const Cand*> seeds;
        if (other >= 0) {
          for (const auto& c : net.pins[other].cands) {
            if (cand_ok(n, c)) {
              mark_state(c.L, c.t, c.s);
              seeds.push_back(&c);
            }
          }
        } else {
          for (size_t i = 0; i < W; ++i) {
            if (const auto it = size.find(part[i]); it != size.end() && it->first != from && it->second.first > 0) {
              stops(s.segs[i], [&](int l, int t, int q) { mark_state(l, t, q); });
            }
          }
        }
        goal_cands = seeds;
        search_budget = std::min(y.budget, end - expansions);
        exact_runs = commits > 3;
        std::vector<int64_t> path;
        const int64_t e0 = expansions;
        const double weight = opt.hweight;
        opt.hweight *= y.relax ? part_greed : 1;
        const bool any = mark_layers != 0 && search(n, starts, w, b, path, {std::abs(int64_t(a.xl) - b.xl), std::abs(int64_t(a.yl) - b.yl)});
        const double ratio = any ? detour_of(path, near) : 0;
        const bool found = any && !detour_refused(n, path, ratio);
        opt.hweight = weight;
        stat[y.relax ? "partial_cross_expansions" : "partial_free_expansions"] += expansions - e0;
        const Cand *src = nullptr, *dst = nullptr;
        if (found) {
          for (const auto& c : starts) {
            if (sid(c.L, c.t, c.s) == path.back() && cand_ok(n, c)) {
              src = &c;
              break;
            }
          }
          for (const auto* c : seeds) {
            if (sid(c->L, c->t, c->s) == path.front() && (!dst || std::abs(c->jog) < std::abs(dst->jog))) {
              dst = c;
            }
          }
        }
        std::vector<int64_t> crossed;
        for (const auto id : path) {
          int l, t, q;
          unsid(id, l, t, q);
          if (y.relax && cross_price(n, l, t, q) > 0) {
            crossed.push_back(id);
          }
        }
        goal_cands.clear();
        relax_all = false;
        rippable[n] = 1;
        exact_runs = false;
        if (!found) {
          ++k;
          continue;
        }
        joined = y.relax ? take_way(n, path, src, dst, cut) : commit_or_undo(n, path, src, dst);
        if (!joined) {
          k += ++commits % 8 == 0;
          continue;
        }
        count_detour(ratio);
        ++stat[!y.relax ? "partial_joins_free" : crossed.empty() ? "partial_joins_beside" : "partial_joins_through"];
        for (const auto id : crossed) {
          part_history[id] += 1.0F;
        }
        if (bare) {
          pin.used = int(src - starts.data());
          pin.conn = true;
        }
        if (dst) {
          net.pins[other].used = int(dst - net.pins[other].cands.data());
          net.pins[other].conn = true;
        }
      }
      if (!joined) {
        ++stat["partial_joins_failed"];
        return false;
      }
    }
    ++stat["partial_joins_unseen"];
    return false;
  }
  bool commit_or_undo(int ni, const std::vector<int64_t>& path, const Cand* src, const Cand* dst) {
    Undo undo;
    if (commit(ni, path, src, dst, undo)) {
      return true;
    }
    restore(undo);
    return false;
  }
  // A DEF carries the metal but not the access candidate for each pin.
  // Recover direct via contacts from the delivered shape on demand. A pin
  // without a matching contact must be reconnected by the partial router.
  void recover_contacts(Saved_route& saved) const {
    const auto& pins = nets[saved.net].pins;
    for (size_t p = 0; p < pins.size(); ++p) {
      const auto& candidates = pins[p].cands;
      for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (c.cut < 0 || c.jog || c.stub >= 0 || wire_at(saved, c.L, c.t, along(c)) < 0) {
          continue;
        }
        if (std::ranges::any_of(saved.vias, [&](const Via_rec& v) { return v.cl == c.cut && v.x == c.x && v.y == c.y; })) {
          saved.pins[p] = {int(i), true};
          break;
        }
      }
    }
  }
  // The nets in the way step aside, the path goes in, and they get back what still fits.
  bool take_way(int ni, const std::vector<int64_t>& path, const Cand* src, const Cand* dst, std::vector<int>& cut) {
    std::vector<Run> runs;
    std::vector<Via_rec> vias;
    path_runs(path, src, dst, runs, vias);
    std::vector<Saved_route> aside;
    bool ok = false;
    for (const bool wide : {false, true}) {
      for (int o : in_the_way(ni, runs, vias, wide)) {
        if (std::ranges::contains(aside, o, &Saved_route::net)) {
          continue;  // only the metal of its pins is left
        }
        aside.emplace_back().net = o;
        take_shape(aside.back());
        if (nets[o].routed && nets[o].routed_by == rb_adopted) {
          recover_contacts(aside.back());
          ++stat["partial_adopted_signals"];
        }
        rip(o);
        clear_esc_keeps(o);
      }
      ok = commit_or_undo(ni, path, src, dst);
      if (ok) {
        break;
      }
    }
    for (const auto& s : aside) {
      if (!put_back(s) && std::ranges::find(cut, s.net) == cut.end()) {
        cut.push_back(s.net);
      }
    }
    return ok;
  }
  // A net these repairs may take on. Every cell of it has a site: one that found its site in a transaction would keep it when
  // the transaction is undone, and the cells that made room for it would not.
  bool repairable(int ni) const {
    const auto& net = nets[ni];
    return !net.clock && !net.skip && !net.held && std::ranges::all_of(net.pins, [&](const Pin& p) { return p.comp < 0 || cinfo[p.comp].settled; });
  }
  // The expansion at which a repair that starts now gives up: its own bound, or less when the net (opt.recover_expand) or the
  // run (opt.work_limit) has less left.
  int64_t part_end() const {
    int64_t end = expansions + part_budget;
    if (opt.recover_expand > 0) {
      end = std::min(end, recover_e0 + int64_t(opt.recover_expand * double(opt.max_expand)));
    }
    if (opt.work_limit > 0 && run_e0 >= 0) {
      end = std::min(end, run_e0 + opt.work_limit);
    }
    return end;
  }
  // The repairs of opt.partial_ripup for a net that failed. Where the plan refused it, not only wires, others move in the plan first.
  bool repair_partial(int ni) {
    recover_e0 = expansions;
    const bool refused = denied_edges.contains(ni), local = nets[ni].fail_pin >= 0;
    return (refused && repair_by_plan(ni)) || (local && repair_in_parts(ni)) || (!refused && repair_by_plan(ni));
  }
  bool repair_in_parts(int ni) {
    if (!repairable(ni)) {
      return false;
    }
    txn_begin();
    return connect_all(ni, {}, part_end());
  }
  // The path of net n in the plan, as a guide to route it by.
  livehd::gcell::Hints::Net guide_of(int n) const {
    livehd::gcell::Hints::Net guide;
    for (int edge : route_ledger->path(n)) {
      guide.edges.insert(guide.edges.end(), {edge / 2, edge / 2 + (edge % 2 ? hints->cols : 1)});
    }
    guide.gcells = guide.edges;
    if (guide.gcells.empty()) {
      guide.gcells.push_back(hint_tile(nets[n].pins[0].cx, nets[n].pins[0].cy));
    }
    std::ranges::sort(guide.gcells);
    guide.gcells.erase(std::unique(guide.gcells.begin(), guide.gcells.end()), guide.gcells.end());
    return guide;
  }
  // Connects net ni and the nets `moved` (ripped, with new paths in the plan) in the open transaction, or undoes it: at the
  // latest after expansion `end`.
  bool connect_all(int ni, const std::vector<int>& moved, int64_t end) {
    const int64_t e0 = expansions;
    const auto keep_ladder = ladder_override;
    txn_net(ni);
    rip_reason = "parts";
    in_parts = true;
    const std::string kind = moved.empty() ? "partial" : "plan";
    ++stat[kind + "_tried"];
    rippable.assign(nets.size(), 0);
    std::ranges::transform(nets, rippable.begin(), [](const Net& net) {
      return can_cut(net) || (net.adopted_signal && net.routed && !net.held && !net.skip && !net.clock);
    });
    std::deque<int> work;
    leave_open = true;
    ladder_override = 1;
    by_plan = !moved.empty();
    std::vector<int> first{ni};
    first.insert(first.end(), moved.begin(), moved.end());
    for (int n : first) {
      rippable[n] = 1;
      for (const auto& o : own[n]) {
        tracks_for(n, o.l).insert(o.t);
      }
      if ((!by_plan && nets[n].pins.size() == 2) || expansions >= end) {  // a net of two pins has just failed: its only way is through others
        work.push_back(n);
        continue;
      }
      const auto* guide = by_plan ? net_hint[n] : nullptr;
      const auto planned = by_plan ? guide_of(n) : livehd::gcell::Hints::Net{};
      if (by_plan) {
        net_hint[n] = &planned;
        nets[n].guide_failed = false;
      }
      if (!route_net(n)) {
        work.push_back(n);
      }
      if (by_plan) {
        net_hint[n] = guide;
        ++stat[nets[n].routed ? "plan_paths_routed" : "plan_paths_failed"];
      }
    }
    leave_open = false;
    by_plan = false;
    ladder_override = keep_ladder;
    std::unordered_map<int, int> rounds;
    bool good = true;
    while (good && !work.empty()) {
      const int n = work.front();
      work.pop_front();
      if (++rounds[n] > 8) {
        ++stat["partial_stopped_by_rounds"];
        good = false;
        break;
      }
      std::vector<int> cut;
      // A failed branch on a many-pin net may now reach a branch that
      // was routed later. Try that connection before cutting neighbours.
      good = join_parts(n, n != ni || rounds[n] > 1 || (opt.recovery_only && nets[n].pins.size() > 2), end, cut);
      stat["partial_stopped_by_search"] += !good && expansions >= end;
      stat["partial_nets_cut"] += int64_t(cut.size());
      for (int o : cut) {
        if (std::ranges::find(work, o) == work.end()) {
          work.push_back(o);
        }
      }
    }
    if (good) {
      for (const auto& s : txn->saved) {
        nets[s.net].failed = false;
        if (!nets[s.net].routed) {
          finish_route(s.net);
        }
        kept_boxes.push_back(net_box(s.net));
      }
      for (const auto& s : txn->saved) {
        after_route(s.net);
      }
      ++stat[kind + "_kept"];
      stat[kind + "_nets_touched"] += int64_t(txn->saved.size());
      txn.reset();
    } else {
      txn_undo();
    }
    in_parts = false;
    stat[kind + "_expansions"] += expansions - e0;
    return nets[ni].routed;
  }
  // The local repairs push the same wires around in the tiles they have. Where tile edges are packed, this one first rips in the
  // plan: a few routed nets of each packed edge give up their tracks in a window around, and they and net ni take new ones there
  // together (Route_ledger::spread). If the plan has no room for that, it tries more nets in a wider window, and rips no metal.
  // Else the nets that moved route again along their new paths, as one transaction.
  bool repair_by_plan(int ni) {
    if (!route_ledger || !repairable(ni)) {
      return false;
    }
    const auto packed = packed_edges(ni);
    if (packed.empty()) {
      ++stat["plan_nothing_packed"];
      return false;
    }
    const int64_t end = part_end();
    for (int reach : {2, 4, 8}) {
      if (expansions >= end) {
        break;
      }
      txn_begin();
      rip_reason = "plan";
      if (const auto moved = replan(ni, packed, reach, end); !moved.empty()) {
        stat["plan_nets_moved"] += int64_t(moved.size());
        return connect_all(ni, moved, end);
      }
      route_ledger->restore(txn->global_routes);
      txn.reset();
    }
    ++stat["plan_without_room"];
    return false;
  }
  // The full tile edges that may be what stops net ni: those that refused it, those on its path, and those around the pin it
  // did not reach, which are in the way before they are quite full.
  std::vector<int> packed_edges(int ni) const {
    std::vector<int> packed;
    const auto look = [&](int edge, double full) {
      const int room = route_ledger->capacity(edge);
      if (room > 0 && route_ledger->usage(edge) >= full * room && std::ranges::find(packed, edge) == packed.end()) {
        packed.push_back(edge);
      }
    };
    if (const auto it = denied_edges.find(ni); it != denied_edges.end()) {
      std::ranges::for_each(it->second, [&](int edge) { look(edge, 1); });
    }
    std::ranges::for_each(route_ledger->path(ni), [&](int edge) { look(edge, 1); });
    if (const int p = nets[ni].fail_pin; p >= 0) {
      const int cols = hints->cols, tile = hint_tile(nets[ni].pins[p].cx, nets[ni].pins[p].cy);
      for (int edge : {2 * tile, 2 * tile + 1, tile % cols > 0 ? 2 * (tile - 1) : -1, 2 * (tile - cols) + 1}) {
        if (edge >= 0) {
          look(edge, 0.8);
        }
      }
    }
    return packed;
  }
  // Moves nets off the packed edges in the plan, net ni onto them, and rips the nets that moved. Empty: there is no room
  // `reach` tiles around, or nobody has to move, or it took too long. The tiles visited count as expansions, up to `end`.
  std::vector<int> replan(int ni, const std::vector<int>& packed, int reach, int64_t end) {
    const int cols = hints->cols, rows = hints->rows;
    livehd::gcell::Route_ledger::Window window{cols - 1, rows - 1, 0, 0, hints->tile_w, hints->tile_h};
    for (int edge : packed) {
      const int c = edge / 2 % cols, r = edge / 2 / cols;
      window.left = std::min(window.left, std::max(0, c - reach));
      window.right = std::max(window.right, std::min(cols - 1, c + 1 + reach));
      window.low = std::min(window.low, std::max(0, r - reach));
      window.high = std::max(window.high, std::min(rows - 1, r + 1 + reach));
    }
    std::vector<int> movers{ni};
    for (int edge : packed) {
      std::vector<int> users;
      for (int n : route_ledger->users(edge)) {
        if (can_cut(nets[n]) && !std::ranges::contains(movers, n)) {
          users.push_back(n);
        }
      }
      // the nets with time to spare first, and of those the small ones
      std::ranges::sort(users, {}, [&](int n) { return std::tuple(nets[n].slack < 0, nets[n].pins.size(), nets[n].bbox_hp, n); });
      users.resize(std::min(users.size(), size_t(reach)));
      movers.insert(movers.end(), users.begin(), users.end());
    }
    std::vector<livehd::gcell::Route_ledger::Mover> all;
    std::vector<livehd::gcell::Route_ledger::Path> before;
    for (int n : movers) {
      auto& mover = all.emplace_back();
      mover.net = n;
      for (const auto& pin : nets[n].pins) {  // wires begin at the access they use, which may be across a border from the pin
        const auto* access = pin.used >= 0 ? &pin.cands[pin.used] : nullptr;
        mover.pins.push_back(access ? hint_tile(access->x, access->y) : hint_tile(pin.cx, pin.cy));
      }
      before.push_back(route_ledger->path(n));
    }
    std::vector<int> moved;
    const int64_t most = plan_tiles * (end - expansions);
    int64_t work = most;
    const bool fits = route_ledger->spread(all, window, packed, txn->global_routes, work);
    stat["plan_tiles_visited"] += most - work;
    expansions += (most - work) / plan_tiles;
    if (fits) {
      for (size_t i = 1; i < movers.size(); ++i) {
        if (route_ledger->path(movers[i]) != before[i]) {
          moved.push_back(movers[i]);
          rip(movers[i]);
          clear_esc_keeps(movers[i]);
        }
      }
    }
    return moved;
  }

  // The last resort for a net that no repair within the plan could route: its wires, and those of the nets cut for it, may take
  // more tracks of a tile edge than the plan has, which are an estimate. The ledger records the excess. `repair`: it may cut others.
  bool route_over_plan(int ni, bool repair) {
    auto& net = nets[ni];
    net.failed = false;
    current_net = ni;
    rip_reason = "over plan";
    over_plan = true;
    if (route_net(ni)) {
      after_route(ni);
    } else {
      const int pin = net.fail_pin;
      rip(ni);
      net.failed = true;
      if (repair && pin >= 0) {
        repair_in_parts(ni);
      }
    }
    over_plan = false;
    return net.routed;
  }

  // ---------- post-route via reduction (opt.via_reduce) ----------
  // The wire of a routed net on the tracks, DBU (what write_def counts, less the pin jogs and the macro edge stubs).
  int64_t net_wire(int n) const {
    int64_t sum = 0;
    for (size_t l = 0; l < L.size(); ++l) {
      for (int t : tracks_for(n, l)) {
        for (const auto& sg : L[l].tr[t].s) {
          sum += sg.net == n ? sg.hi - sg.lo : 0;
        }
      }
    }
    return sum;
  }
  // A completed route has both the timing and the actual coupling partners.
  // Try a neighbour once, even if it runs beside several critical signals.
  // The old wire is still in the input DEF. Only successful trials replace it.
  std::set<std::string> coupling_changed;
  void separate_neighbors(const std::map<std::string, std::set<std::string>>& pairs) {
    std::vector<bool> protect(nets.size());
    std::set<std::string> candidates;
    for (size_t i = 0; i < nets.size(); ++i) {
      if (const auto it = pairs.find(nets[i].name); it != pairs.end()) {
        protect[i] = true;
        candidates.insert(it->second.begin(), it->second.end());
      }
    }
    struct Coupling_run {
      int layer, track, lo, hi, owner;
    };
    // Count all adjacent runs after a move, including coupling to a
    // different protected net. Only long, extracted runs merit a search.
    const auto parallel = [&](int n, std::vector<Coupling_run>* block) {
      int64_t total = 0;
      for (int l = 0; l < int(L.size()); ++l) {
        const auto& ly = L[l];
        for (int t : tracks_for(n, l)) {
          for (const auto& s : ly.tr[t].s) {
            if (s.net != n) {
              continue;
            }
            for (int u : {t - 1, t + 1}) {
              if (!adjacent(l, t, u)) {
                continue;
              }
              const auto& row = ly.tr[u].s;
              auto other = std::lower_bound(row.begin(), row.end(), s.lo, [](const Seg& x, int pos) { return x.hi < pos; });
              for (; other != row.end() && other->lo < s.hi; ++other) {
                const int owner = other->net;
                if (owner < 0 || !protect[owner]) {
                  continue;
                }
                const int lo = std::max(s.lo, other->lo), hi = std::min(s.hi, other->hi);
                total += hi - lo;
                if (block && hi - lo >= 8 * ly.pitch && pairs.at(nets[owner].name).contains(nets[n].name)) {
                  block->push_back({l, t, lo, hi, owner});
                }
              }
            }
          }
        }
      }
      return total;
    };
    ladder_override = 1;
    for (int i : adopted) {
      auto& net = nets[i];
      if (protect[i] || net.clock || net.spaced || net.held || !net.routed || net.pins.size() < 2 || !candidates.contains(net.name)
          || std::ranges::any_of(fp.nets[i].wires, [](const auto& wire) { return wire.type != "ROUTED"; })) {
        continue;
      }
      std::vector<Coupling_run> runs;
      const auto before = parallel(i, &runs);
      if (runs.empty()) {
        continue;
      }
      const auto original = save_route(i);
      const auto length = net_wire(i);
      rip_reason = "signal spacing";
      rip(i);
      std::erase_if(runs, [&](const Coupling_run& r) { return !keep_piece(r.layer, r.track, r.lo, r.hi, std::midpoint(r.lo, r.hi), r.owner); });
      if (!runs.empty()) {
        ++stat["coupling_attempts"];
        net.failed = false;
        const bool connected = route_net(i);
        for (const auto& r : runs) {
          std::erase_if(L[r.layer].tr[r.track].s, [&](const Seg& s) { return s.net == keep_of(r.owner) && r.lo <= s.lo && s.hi <= r.hi; });
        }
        if (connected) {
          const auto saved = before - parallel(i, nullptr);
          // Allow one excursion to another layer. A longer detour than
          // the removed parallel run is unlikely to reduce delay.
          if (saved > 0 && net_wire(i) <= length + saved && net.vias.size() <= original.vias.size() + 2) {
            after_route(i);
            coupling_changed.insert(net.name);
            stat["coupling_parallel_saved_dbu"] += saved;
            continue;
          }
        }
      }
      restore_route(original);
    }
  }
  // A net the via reduction may route again: a routed signal net of the run with two to via_reduce_max_pins pins. Clock
  // nets, nets with fixed wires (skip: the PCRS structures and every other wire of the frame), adopted wires and held
  // nets are never ripped.
  std::vector<char> via_reduce_frozen;   // per net: left as it is (a net the verify found at fault in an earlier round)
  std::vector<char> via_reduce_changed;  // per net: a route the pass kept
  bool via_reduce_candidate(int n) const {
    const auto& net = nets[n];
    if (size_t(n) < via_reduce_frozen.size() && via_reduce_frozen[n]) {
      return false;
    }
    return net.routed && net.selected && !net.skip && !net.clock && !net.held && net.routed_by != rb_adopted && net.pins.size() >= 2
           && net.pins.size() <= size_t(std::max(2, opt.via_reduce_max_pins)) && double(net.vias.size()) >= opt.via_reduce_min_vias * double(net.pins.size());
  }
  // Re-route the candidates one at a time, every other net fixed, with vias at via_reduce_cost times their price (the
  // search bound uses the same price, so it stays consistent). Each try is a transaction: the new route stays only when
  // it routes, has fewer vias, adds at most via_reduce_wire plain via costs of wire per removed via (no wire at all on
  // a net with pin slack below via_reduce_slack_ps), moved no cell and got its global-route edges; else the old route,
  // its global-route edges and keep-outs go back exactly. Candidates are taken by vias per pin, most first, then by net
  // index, and all passes share a budget of search expansions (via_reduce_work times the route's): deterministic. A
  // pass that keeps nothing ends the passes.
  void via_reduce() {
    if (opt.via_reduce <= 0) {
      return;
    }
    const double w0 = now_s(), c0 = cpu_s();
    const int64_t e_begin = expansions;
    const int64_t work = opt.via_reduce_work > 0 ? int64_t(opt.via_reduce_work * double(std::max<int64_t>(1, expansions))) : INT64_MAX;
    const double plain_via = opt.via_cost;  // DBU of wire one via is worth to the router (scaled in setup)
    struct Restore {
      Router& r;
      double via;
      int ladder;
      ~Restore() {
        r.opt.via_cost = via;
        r.ladder_override = ladder;
      }
    } restore{*this, opt.via_cost, ladder_override};
    opt.via_cost = plain_via * std::max(1.0, opt.via_reduce_cost);
    ladder_override = 1;  // one search attempt a connection: a try that does not route at once keeps its old route
    int64_t vias_before = 0, wire_before = 0;
    for (const auto& net : nets) {
      if (net.routed && !net.skip) {
        vias_before += int64_t(net.vias.size());
      }
    }
    for (size_t n = 0; n < nets.size(); ++n) {
      wire_before += nets[n].routed && !nets[n].skip ? net_wire(int(n)) : 0;
    }
    via_reduce_changed.assign(nets.size(), 0);
    stat["via_reduce_vias_before"] = vias_before;
    stat["via_reduce_wire_before_dbu"] = wire_before;
    bool out_of_work = false;
    for (int pass = 0; pass < opt.via_reduce && !out_of_work; ++pass) {
      std::vector<std::pair<int64_t, int>> order;  // vias per pin (x1000, negated: most first), net
      for (size_t n = 0; n < nets.size(); ++n) {
        if (via_reduce_candidate(int(n))) {
          order.emplace_back(-int64_t(nets[n].vias.size()) * 1000 / int64_t(nets[n].pins.size()), int(n));
        }
      }
      std::sort(order.begin(), order.end());
      int kept = 0;
      for (const auto& [key, ni] : order) {
        if (expansions - e_begin >= work) {
          out_of_work = true;
          ++stat["via_reduce_work_stops"];
          break;
        }
        auto& net = nets[ni];
        const int64_t v0 = int64_t(net.vias.size()), l0 = net_wire(ni);
        const auto by = net.routed_by;
        const bool victim = net.victim;
        ++stat["via_reduce_tried"];
        txn_begin();
        rip_reason = "via reduction";
        rip(ni);
        net.failed = false;
        const int64_t e0 = expansions;
        const bool ok = route_net(ni);
        net.expanded += expansions - e0;
        const int64_t v1 = ok ? int64_t(net.vias.size()) : v0, l1 = ok ? net_wire(ni) : l0;
        const bool critical = net.slack < opt.via_reduce_slack_ps;  // 1e30 without timing
        const double allowance = critical ? 0.0 : double(v0 - v1) * opt.via_reduce_wire * plain_via;
        const bool better = ok && txn->cells.empty() && v1 < v0 && double(l1 - l0) <= allowance;
        if (better) {
          after_route(ni);
          via_reduce_changed[ni] = 1;
          net.routed_by = by;
          net.victim = victim;
          txn.reset();
          ++kept;
          ++stat["via_reduce_kept"];
          stat["via_reduce_vias_removed"] += v0 - v1;
          stat[l1 >= l0 ? "via_reduce_wire_added_dbu" : "via_reduce_wire_removed_dbu"] += std::abs(l1 - l0);
          stat["via_reduce_kept_critical"] += critical;
          continue;
        }
        ++stat[!ok ? "via_reduce_failed" : !txn->cells.empty() ? "via_reduce_moved" : v1 >= v0 ? "via_reduce_no_gain" : "via_reduce_too_long"];
        auto t = std::move(*txn);
        txn.reset();
        for (auto it = t.cells.rbegin(); it != t.cells.rend(); ++it) {  // a cell the search seated or moved goes back
          if (int(fp.components[it->c].place.x) != int(it->pose.x) || int(fp.components[it->c].place.y) != int(it->pose.y)) {
            move_cell(it->c, int(it->pose.x), int(it->pose.y));
          }
          cinfo[it->c].moves = it->moves;
        }
        for (const auto& s : t.saved) {
          if (s.routed) {
            restore_route(s);  // rips what the try left first
          }
        }
        if (route_ledger) {
          route_ledger->restore(t.global_routes);
        }
        net.routed_by = by;
        net.victim = victim;
        net.failed = false;
      }
      stat["via_reduce_passes"] += 1;
      if (kept == 0) {
        break;
      }
    }
    int64_t vias_after = 0, wire_after = 0;
    for (size_t n = 0; n < nets.size(); ++n) {
      if (nets[n].routed && !nets[n].skip) {
        vias_after += int64_t(nets[n].vias.size());
        wire_after += net_wire(int(n));
      }
    }
    stat["via_reduce_vias_after"] = vias_after;
    stat["via_reduce_wire_after_dbu"] = wire_after;
    stat["via_reduce_expansions"] += expansions - e_begin;
    stat["via_reduce_ms"] += int64_t((now_s() - w0) * 1000);
    stat["via_reduce_cpu_ms"] += int64_t((cpu_s() - c0) * 1000);
  }

  // ---------- diagnosis of the nets left unrouted (opt.diagnose) ----------
  // For each net the run left unrouted, on copies of the final state (the result is not changed): does a plain retry
  // route it; does a route exist with every other signal net gone (else: fixed metal, cells or the pin itself); which
  // routed nets that route crosses, and whether ripping them lets the net and all of them route; whether moving the
  // failed pin's cell (a few sites, one row) lets the cell's nets route; whether moving a row neighbour does.
  // Rip the nets of the cells, move them, route ni then the ripped nets; true when every one of them routes.
  bool probe_moves(int ni, const std::vector<std::array<int, 3>>& moves, int& lost) {
    std::vector<int> again{ni};
    for (const auto& m : moves) {
      for (const auto& [n2, pi] : cinfo[m[0]].pins) {
        if (!nets[n2].skip && std::find(again.begin(), again.end(), n2) == again.end()) {
          again.push_back(n2);
        }
      }
    }
    std::vector<char> was(again.size());
    for (size_t k = 0; k < again.size(); ++k) {
      was[k] = nets[again[k]].routed;
      rip(again[k]);
    }
    for (const auto& m : moves) {
      move_cell(m[0], m[1], m[2]);
    }
    lost = 0;
    bool all = true;
    for (size_t k = 0; k < again.size(); ++k) {
      nets[again[k]].failed = false;
      const bool ok = route_net(again[k]);
      if (!ok) {
        rip(again[k]);
        all = false;
        lost += was[k];
      }
    }
    return all;
  }
  void diagnose_all(std::string path) {
    int part = 0, parts = 1;  // FILE@k/N: the k-th of N slices of the unrouted nets (runs side by side)
    if (const auto at = path.rfind('@'); at != std::string::npos && path.find('/', at) != std::string::npos) {
      part = std::stoi(path.substr(at + 1));
      parts = std::max(1, std::stoi(path.substr(path.find('/', at) + 1)));
      path = path.substr(0, at);
    }
    std::ofstream out(path);
    out << "net\twhy\tpin\tcell\tmacro\tx\ty\ttile_util\tretry\tfree_route\tcrossed\trip_result\tmove_result\tnbr_result\tcrossed_"
           "nets\n";
    const auto keep_budget = opt.max_expand;
    opt.max_expand *= 6;  // what the recovery passes search with
    leftovers = true;
    const auto snap = std::make_unique<Router>(*this);
    const auto back = [&] {
      auto keep_stat = std::move(stat);
      *this = *snap;
      stat = std::move(keep_stat);
    };
    std::vector<int> failed;
    for (size_t ni = 0; ni < nets.size(); ++ni) {
      if (!nets[ni].skip && !nets[ni].held && !nets[ni].routed) {
        failed.push_back(int(ni));
      }
    }
    for (size_t fi = size_t(part); fi < failed.size(); fi += size_t(parts)) {
      const int ni = failed[fi];
      const auto why = nets[ni].fail_why;
      const int fp_ = nets[ni].fail_pin;
      const Pin pin = fp_ >= 0 ? nets[ni].pins[fp_] : Pin{};
      const int c = pin.comp;
      std::string retry, free_route, rip_result = "-", move_result = "-", nbr_result = "-", crossed_names;
      int crossed = -1;
      // 1. plain retry
      nets[ni].failed = false;
      retry = route_net(ni) ? "ok" : nets[ni].fail_why;
      back();
      // 2. the route with every other routed signal net rippable (crossing allowed)
      std::vector<int> victims;
      {
        // desired_path_victims returns nothing both when the dry route fails and when its path is free
        nets[ni].failed = false;
        rippable.assign(nets.size(), 0);
        for (size_t i = 0; i < nets.size(); ++i) {
          rippable[i] = int(i) != ni && nets[i].routed && !nets[i].clock && !nets[i].skip;
        }
        relax_all = true;
        dry_run = true;
        dry_victims.clear();
        const auto keep_cross = opt.neg_cross;
        opt.neg_cross = 8;  // a crossing costs eight pitches: the route that crosses the fewest nets
        neg_pass = 1;
        const bool ok = route_net(ni);
        opt.neg_cross = keep_cross;
        relax_all = false;
        dry_run = false;
        victims.assign(dry_victims.begin(), dry_victims.end());
        free_route = ok ? "yes" : nets[ni].fail_why;
        back();
      }
      if (free_route == "yes") {
        crossed = int(victims.size());
        for (size_t k = 0; k < victims.size() && k < 8; ++k) {
          crossed_names += (k ? "," : "") + nets[victims[k]].name;
        }
        // 3. rip what the free route crosses, route the net, then the ripped nets
        if (!victims.empty() && victims.size() <= 12) {
          for (int v : victims) {
            rip(v);
          }
          nets[ni].failed = false;
          const bool ok = route_net(ni);
          int lost = 0;
          for (int v : victims) {
            nets[v].failed = false;
            if (!route_net(v)) {
              rip(v);
              ++lost;
            }
          }
          rip_result = ok ? (lost == 0 ? "ok" : "lost" + std::to_string(lost)) : "net-fails";
          back();
        }
      }
      // 4. move the failed pin's cell: sites along the row, then one row up or down
      if (movable_cell(c)) {
        const int x = int(fp.components[c].place.x), y = int(fp.components[c].place.y);
        int tries = 0;
        move_result = "none";
        for (int d = 1; d <= 8 && tries < 8 && move_result.rfind("ok", 0) != 0; ++d) {
          for (int dy : {0, -row_h, row_h}) {
            for (int sx : {-1, 1}) {
              if (tries >= 8 || move_result.rfind("ok", 0) == 0) {
                continue;
              }
              const int nx = x + sx * d * site, ny = y + dy;
              if (!site_free(c, nx, ny)) {
                continue;
              }
              ++tries;
              int lost = 0;
              const bool ok = probe_moves(ni,
                                          {
                                              {c, nx, ny}
              },
                                          lost);
              if (ok) {
                move_result = "ok" + std::to_string(sx * d) + (dy ? (dy > 0 ? "u" : "d") : "");
              } else if (move_result == "none") {
                move_result = "fail";
              }
              back();
            }
          }
        }
      }
      // 5. move a row neighbour of the cell (two on each side) away by 1 to 4 sites
      if (c >= 0) {
        const int y = int(fp.components[c].place.y);
        const auto& rv = row_cells[y];
        const int at = int(std::find(rv.begin(), rv.end(), c) - rv.begin());
        nbr_result = "none";
        for (int off : {-1, 1, -2, 2}) {
          const int i = at + off;
          if (i < 0 || i >= int(rv.size()) || nbr_result.rfind("ok", 0) == 0) {
            continue;
          }
          const int o = rv[i];
          if (!movable_cell(o)) {
            continue;
          }
          const int ox = int(fp.components[o].place.x);
          for (int d = 1; d <= 4 && nbr_result.rfind("ok", 0) != 0; ++d) {
            const int nx = ox + (off < 0 ? -1 : 1) * d * site;
            if (!site_free(o, nx, y)) {
              break;
            }
            int lost = 0;
            const bool ok = probe_moves(ni,
                                        {
                                            {o, nx, y}
            },
                                        lost);
            if (ok) {
              nbr_result = "ok" + std::to_string(off) + ":" + std::to_string(d);
            } else if (nbr_result == "none") {
              nbr_result = "fail";
            }
            back();
          }
        }
      }
      const int tx = tile_x(pin.cx), ty = tile_y(pin.cy);
      out << nets[ni].name << '\t' << why << '\t' << pin.name << '\t' << (c >= 0 ? fp.components[c].name.str() : "-") << '\t'
          << (c >= 0 ? fp.components[c].macro.str() : "-") << '\t' << pin.cx << '\t' << pin.cy << '\t' << std::format("{:.2f}", tile_util(tx, ty)) << '\t'
          << retry << '\t' << free_route << '\t' << crossed << '\t' << rip_result << '\t' << move_result << '\t' << nbr_result << '\t' << crossed_names << '\n';
      out.flush();
    }
    back();
    opt.max_expand = keep_budget;
  }
  void explain(int ni, const Pin& pin) {
    std::cerr << "FAIL " << nets[ni].name << ' ' << pin.name << ' ' << nets[ni].fail_why << " at " << pin.cx << ',' << pin.cy << " cands " << pin.cands.size()
              << '\n';
    if (pin.comp >= 0) {
      const int c = pin.comp;
      std::cerr << "  cell " << fp.components[c].name.str() << " reserved " << cinfo[c].reserved << " tries " << cinfo[c].reserve_tries << " rips "
                << nets[ni].rips << " blockers";
      for (int b : find_blockers(ni, pin, true)) {
        std::cerr << ' ' << nets[b].name << '(' << nets[b].rips << ')';
      }
      esc_trace = true;
      const bool ok = check_cell_escapes_at_pose(c);
      esc_trace = false;
      std::cerr << " joint escapes " << (ok ? "exist" : "none") << '\n';
    }
    for (const auto& c : pin.cands) {
      std::cerr << "  cand track y " << c.y << " x " << c.x << " stop " << L[c.L].stops[c.s] << (cand_ok(ni, c) ? " ok" : " BLOCKED")
                << (c.v1 && !cut_ok(0, c.x, c.y, ni) ? " cut" : "") << '\n';
    }
    {  // how far can the pin reach with nothing to find?
      clear_marks();
      ban.clear();
      const int64_t before = expansions;
      std::vector<int64_t> path;
      const Window all{INT32_MIN / 2, INT32_MIN / 2, INT32_MAX / 2, INT32_MAX / 2}, here{pin.cx, pin.cy, pin.cx, pin.cy};
      search(ni, pin.cands, all, here, path);
      std::cerr << "  reach " << expansions - before << " states (" << search_failure << ")";
      if (expansions - before < 5000) {  // stamp marks what the search touched
        std::vector<int> cnt(L.size());
        int bx0 = INT32_MAX, bx1 = INT32_MIN, by0 = INT32_MAX, by1 = INT32_MIN;
        for (size_t i = 0; i < node.live; ++i) {
          int l2, t2, s2, x, y;
          unsid(node.entry(i).id & id_mask, l2, t2, s2);
          xy(l2, t2, s2, x, y);
          ++cnt[l2];
          bx0 = std::min(bx0, x);
          bx1 = std::max(bx1, x);
          by0 = std::min(by0, y);
          by1 = std::max(by1, y);
        }
        std::cerr << " per layer";
        for (int count : cnt) {
          std::cerr << ' ' << count;
        }
        std::cerr << " bbox dx " << bx0 - pin.cx << ".." << bx1 - pin.cx << " dy " << by0 - pin.cy << ".." << by1 - pin.cy;
      }
      std::cerr << '\n';
    }
    for (int l = 0; l < 2; ++l) {
      const auto& ly = L[l];
      const int pc = ly.horiz ? pin.cy : pin.cx, ac = ly.horiz ? pin.cx : pin.cy;
      const int rp = l == 0 ? u(200) : u(130), ra = l == 0 ? u(300) : u(400);
      auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), pc - rp);
      for (; b != ly.tc.end() && *b <= pc + rp; ++b) {
        std::cerr << "  " << ly.name << " track " << *b << ':';
        for (const auto& s : ly.tr[b - ly.tc.begin()].s) {
          if (s.hi > ac - ra && s.lo < ac + ra) {
            std::cerr << " [" << s.lo - ac << ',' << s.hi - ac << ']' << owner_label(s.net);
          }
        }
        std::cerr << '\n';
      }
    }
  }
  // Nets whose metal or cuts keep `pin` from being reached: owners of whatever makes its candidates illegal, else the
  // owners of the lower-metal pieces around it.
  std::vector<int> find_blockers(int ni, const Pin& pin, bool wide = false) {
    std::map<int, int> score;
    bool any_ok = false;
    for (const auto& c : pin.cands) {
      if (cand_ok(ni, c)) {
        any_ok = true;
        continue;
      }
      const auto& ly = L[c.L];
      const int m = ly.e2e + ly.ext;
      const int along = ly.horiz ? c.x : c.y;
      for (const auto& s : ly.tr[c.t].s) {
        if (s.net >= 0 && s.net != ni && s.hi > along - m && s.lo < along + m) {
          score[s.net] += 4;
        }
      }
      if (c.v1) {
        const auto& cl = CL[0];
        // Cuts close enough to forbid this one: the spacing plus a cut, with a little slack.
        const int near = cl.space + 2 * std::max(cl.hx, cl.hy) + u(4);
        for (int bx = (c.x - near - u(24)) / bucket; bx <= (c.x + near + u(24)) / bucket; ++bx) {
          for (int by = (c.y - near - u(24)) / bucket; by <= (c.y + near + u(24)) / bucket; ++by) {
            auto it = cl.buckets.find(bkey(bx, by));
            if (it == cl.buckets.end()) {
              continue;
            }
            for (const auto& o : it->second) {
              if (o.net >= 0 && o.net != ni && std::abs((o.xl + o.xh) / 2 - c.x) < near && std::abs((o.yl + o.yh) / 2 - c.y) < near) {
                score[o.net] += 4;
              }
            }
          }
        }
      }
      // A via whose pad is wider than the wire can also be stopped by the pad of another net's via beside it.
      if (c.cut >= 0) {
        for (int l : {c.cut, c.cut - 1}) {
          if (l < 0 || L[l].bump == 0) {
            continue;
          }
          const auto p = pad_rect(c.cut, l, c.x, c.y, ni);
          const int r = L[l].spacing;
          for (int bx = (p.xl - r) / bucket; bx <= (p.xh + r) / bucket; ++bx) {
            for (int by = (p.yl - r) / bucket; by <= (p.yh + r) / bucket; ++by) {
              const auto it = pads[l].find(bkey(bx, by));
              if (it == pads[l].end()) {
                continue;
              }
              for (const auto& o : it->second) {
                const int64_t dx = std::max({0, o.xl - p.xh, p.xl - o.xh}), dy = std::max({0, o.yl - p.yh, p.yl - o.yh});
                if (o.net >= 0 && o.net != ni && dx * dx + dy * dy < int64_t(r) * r) {
                  score[o.net] += 4;
                }
              }
            }
          }
        }
      }
    }
    if (any_ok || score.empty() || wide) {  // enclosed: whoever holds metal next to the pin on its access layers
      const int l0 = pin.cands.empty() ? 0 : pin.cands[0].L;
      for (int l = l0; l < std::min<int>(l0 + 2, int(L.size())); ++l) {
        const auto& ly = L[l];
        const int pc = ly.horiz ? pin.cy : pin.cx, ac = ly.horiz ? pin.cx : pin.cy;
        const int rp = 4 * ly.pitch + ly.pitch / 2, ra = 8 * ly.pitch;
        auto b = std::lower_bound(ly.tc.begin(), ly.tc.end(), pc - rp);
        for (; b != ly.tc.end() && *b <= pc + rp; ++b) {
          for (const auto& sg : ly.tr[b - ly.tc.begin()].s) {
            if (sg.net >= 0 && sg.net != ni && sg.hi > ac - ra && sg.lo < ac + ra) {
              score[sg.net] += 1;
            }
          }
        }
      }
    }
    std::vector<std::pair<int, int>> v;
    for (const auto& [n, sc] : score) {
      if (can_rip_for_access(n) && nets[n].rips < opt.ripup && (wide || nets[n].slack > anchor_slack)) {  // anchored nets stay in the main pass
        v.emplace_back(-sc, n);
      }
    }
    std::sort(v.begin(), v.end());
    std::vector<int> out;
    for (size_t i = 0; i < v.size() && int(i) < (wide ? opt.wide_rip * opt.rip_width : opt.rip_width); ++i) {
      out.push_back(v[i].second);
    }
    return out;
  }

  // ---------- native check ----------
  void write_verify_report() const {
    if (!opt.verify_report.empty()) {
      std::ofstream f(opt.verify_report);
      f << "kind\tlayer\tnets\txl\tyl\txh\tyh\n";
      for (const auto& x : verify_found) {
        f << x.kind << '\t' << x.layer << '\t' << x.nets << '\t' << x.xl << '\t' << x.yl << '\t' << x.xh << '\t' << x.yh << '\n';
      }
    }
  }

  // Re-read the written DEF to check the delivered geometry. `read`: the caller's parse of the same text, read the same
  // way (the setup of a check that has just read it).
  void verify(const std::string& def, ph::Floorplan* routed = nullptr, std::shared_ptr<ph::Floorplan> read = nullptr) {
    const double check_t0 = now_s(), check_c0 = cpu_s();  // vcheck_ms: the verify's own time (not a verify_* finding)
    const bool read_full_def = routed && fp.snapshot_ndr.net_rules.empty() && fp.snapshot_ndr.library_rules.empty();
    auto parsed = std::move(read);
    if (!parsed && !routed) {
      parsed = kept_parse(def);  // a round that delivered the same text again
    }
    if (!parsed) {
      drop_parse();  // a kept parse of another text is freed before the new read, not after it
      parsed = std::make_shared<ph::Floorplan>(read_delivered(def, read_full_def));
    }
    const ph::Floorplan& out = *parsed;
    // Every finding names its nets and its geometry, so a count can be traced to a place in the layout.
    verify_found.clear();
    auto& found = verify_found;
    const auto net_name = [&](int n) { return n > 0 ? out.nets[n - 1].name.str() : std::string("fixed"); };
    const auto note = [&](const char* kind, const std::string& layer, const std::string& names, int xl, int yl, int xh, int yh) {
      found.push_back({kind, layer, names, xl, yl, xh, yh});
    };
    const auto on_track = [&](const char* kind, size_t l, int t, int lo, int hi, const std::string& names) {
      const auto& ly = L[l];
      const int c = ly.tc[t];
      ly.horiz ? note(kind, ly.name, names, lo, c - ly.w / 2, hi, c + ly.w / 2) : note(kind, ly.name, names, c - ly.w / 2, lo, c + ly.w / 2, hi);
    };
    struct Piece {
      int lo, hi, net;
    };
    std::vector<std::map<int, std::vector<Piece>>> on(L.size());  // layer -> track -> pieces
    struct Loose {
      int l;
      ph::Rect r;
      int net;
      bool routed = false;   // written by the route (a pad or a jog), not a port, pin, obstruction or power shape
      int as_wide = INT32_MAX;  // the rules read it as no wider than this (obs_width)
    };
    std::vector<Loose> loose;  // wide or off-track metal
    std::map<std::string, int64_t> cut_bounds;
    for (const auto& c : CL) {
      cut_bounds.emplace(c.name, c.space);
    }
    ph::Via_checks via_checks(tech, out.dbu, 2 * bucket, std::move(cut_bounds),
                              ph::has_enclosure_rules(tech.cut_layers.at(CL[0].name)) ? pin_layer : std::string{});
    // Minimum area of a hole: of every hole (width 0), or of a hole with some metal wider than the width around it.
    struct Hole_rule {
      long double area = 0;
      double width = 0;
    };
    std::map<std::string, std::vector<Hole_rule>> hole_rules;
    for (const auto& [layer, model] : tech.layers) {
      Hole_rule every;
      std::vector<Hole_rule> rules;
      for (const auto& [area, width] : model.rules.min_enclosed_area) {
        const auto dbu2 = static_cast<long double>(area) * out.dbu * out.dbu;
        if (width) {
          rules.push_back({dbu2, ph::rule_dbu(*width, out.dbu)});
        } else {
          every.area = std::max(every.area, dbu2);
        }
      }
      if (every.area > 0) {
        rules.push_back(every);
      }
      if (!rules.empty()) {
        hole_rules.emplace(layer, std::move(rules));
      }
    }
    int64_t small_holes = 0;
    // The layers with a minimum enclosed area, in hole_rules' (name) order: a net's metal on them is gathered by layer.
    std::vector<const std::string*> hole_layers;
    for (const auto& [layer, rules] : hole_rules) {
      hole_layers.push_back(&layer);
    }
    const auto hole_of = [&](const std::string& layer) {
      for (size_t h = 0; h < hole_layers.size(); ++h) {
        if (*hole_layers[h] == layer) {
          return int(h);
        }
      }
      return -1;
    };
    // A port's metal on those layers with its net, in the order of the ports (grouped by net, in that order, below).
    struct Terminal_metal {
      int net, hole;
      ph::Rect rect;
    };
    std::vector<Terminal_metal> terminal_metal;
    const auto add = [&](const ph::Shape& sh, int net, bool from_route = false, int as_wide = INT32_MAX) {
      for (size_t l = 0; l < L.size(); ++l) {
        const auto& ly = L[l];
        if (ly.name != sh.layer) {
          continue;
        }
        const int plo = int(ly.horiz ? sh.rect.yl : sh.rect.xl), phi = int(ly.horiz ? sh.rect.yh : sh.rect.xh);
        const int alo = int(ly.horiz ? sh.rect.xl : sh.rect.yl), ahi = int(ly.horiz ? sh.rect.xh : sh.rect.yh);
        const int t = phi - plo == ly.w ? find(ly.tc, (plo + phi) / 2) : -1;
        if (t >= 0 && plo == ly.tc[t] - ly.w / 2) {
          on[l][t].push_back({alo, ahi, net});
        } else {
          loose.push_back({int(l), sh.rect, net, from_route, as_wide});
        }
      }
    };
    int id = 0;
    ph::Route_via_cache vias;  // `out` is not edited below: each via is decoded once for all nets
    const auto visit_net = [&](const ph::Net& n, bool special, const auto& consume) {
      ph::visit_route_pieces(
          tech, out, n,
          [&](const ph::Shape& sh) {
            if (via_checks.needs_metal(sh.layer)) {
              via_checks.add(sh, n.name.str());
            }
            consume(sh);
          },
          [&](std::span<const ph::Shape> shapes, const ph::Route_point& at) {
            via_checks.via(shapes, at, n.name.str(), !special);
            for (const auto& s : shapes) {
              consume(ph::Shape{s.layer, s.rect.translated(at.x, at.y)});
            }
          },
          special, nullptr, &vias);
    };
    for (const auto& n : out.special_nets) {
      visit_net(n, true, [&](const ph::Shape& sh) { add(sh, -1); });
    }
    // The keys view the names in `out`, which outlives both maps.
    std::unordered_map<std::string_view, int> net_id;
    std::unordered_map<std::string_view, const ph::Component*> cell_of;
    cell_of.reserve(out.components.size());
    net_id.reserve(out.nets.size());
    for (const auto& c : out.components) {
      cell_of.emplace(c.name.str(), &c);
    }
    for (size_t i = 0; i < out.nets.size(); ++i) {
      net_id.emplace(out.nets[i].name.str(), int(i) + 1);
    }
    for (const auto& t : out.terminals) {  // a port's metal belongs to its net
      const auto it = net_id.find(t.net);
      for (const auto& sh : t.shapes) {
        ph::Shape shape{sh.layer, ph::orient_rect(sh.rect, 0, 0, t.orientation).translated(t.x, t.y)};
        if (const int h = it == net_id.end() ? -1 : hole_of(sh.layer); h >= 0) {
          terminal_metal.push_back({it->second, h, shape.rect});
        }
        add(shape, it == net_id.end() ? -1 : it->second);
        via_checks.add(shape, t.net);
      }
    }
    std::stable_sort(terminal_metal.begin(), terminal_metal.end(), [](const Terminal_metal& a, const Terminal_metal& b) { return a.net < b.net; });
    size_t next_terminal = 0;  // the first port metal of a net the loop below has not reached
    const ph::Route_components cells(out);
    int64_t open_nets = 0, bare_nets = 0, off_pin = 0;
    // A macro pin sits at the macro edge inside the macro's own blockage: the wire that continues the pin outwards
    // touches that blockage by construction. Such a piece is recognised by the pin of its net that it covers.
    std::unordered_map<int, std::vector<Loose>> edge_pins;
    // The net of each connected cell pin, for the pin metal on routed layers (the metal spacing check below): gathered
    // in net order, grouped by cell in that order below.
    struct Pin_net {
      uint32_t cell;  // index in out.components
      int net;
      std::string_view pin;
    };
    std::vector<Pin_net> pin_nets;
    {
      size_t connections = 0;
      for (const auto& n : out.nets) {
        connections += n.connections.size();
      }
      pin_nets.reserve(connections);
    }
    // A net's metal on the layers with a minimum enclosed area, by layer, and the pin metal on the pin layer: buffers
    // kept from one net to the next.
    std::vector<std::vector<ph::Rect>> contours(hole_layers.size());
    std::vector<char> routed_layers(hole_layers.size());  // a hole in pin metal alone belongs to the library, not to this route
    std::vector<ph::Rect> pin_m1;                         // M1 metal of the pins this net connects
    for (const auto& n : out.nets) {
      ++id;
      for (const auto& c : n.connections) {
        if (const auto it = cell_of.find(c.instance.str()); it != cell_of.end()) {
          pin_nets.push_back({uint32_t(it->second - out.components.data()), id, c.pin.str()});
        }
      }
      if (n.wires.empty()) {
        if (cells.needs_route(tech, n)) {  // a count of zero violations must not hide a net that was never wired
          ++bare_nets;
          note("no-wires", "", n.name.str(), 0, 0, 0, 0);
        }
        continue;
      }
      for (auto& rects : contours) {
        rects.clear();
      }
      std::fill(routed_layers.begin(), routed_layers.end(), 0);
      pin_m1.clear();
      for (; next_terminal < terminal_metal.size() && terminal_metal[next_terminal].net <= id; ++next_terminal) {
        if (const auto& term = terminal_metal[next_terminal]; term.net == id) {
          contours[size_t(term.hole)].push_back(term.rect);
        }
      }
      for (const auto& c : n.connections) {
        const auto it = cell_of.find(c.instance.str());
        if (it == cell_of.end()) {
          continue;
        }
        const auto& mc = tech.macros.at(it->second->macro.str());
        const auto pp = mc.pins.find(c.pin.str());
        if (pp != mc.pins.end()) {
          for (const auto& sh : pp->second.shapes) {
            if (const int h = hole_of(sh.layer); h >= 0 && !sh.rect.empty()) {
              contours[size_t(h)].push_back(ph::placed_rect(mc, it->second->place, out.dbu, sh.rect));
            }
            if (sh.layer == pin_layer) {
              pin_m1.push_back(ph::placed_rect(mc, it->second->place, out.dbu, sh.rect));
            } else if (mc.klass.starts_with("BLOCK")) {
              for (size_t l = 0; l < L.size(); ++l) {
                if (L[l].name == sh.layer) {
                  edge_pins[id].push_back({int(l), ph::placed_rect(mc, it->second->place, out.dbu, sh.rect), id});
                }
              }
            }
          }
        }
      }
      visit_net(n, false, [&](const ph::Shape& sh) {
        add(sh, id, true);
        if (const int h = hole_of(sh.layer); h >= 0) {
          contours[size_t(h)].push_back(sh.rect);
          routed_layers[size_t(h)] = 1;
        }
        if (sh.layer == pin_layer && !ph::rect_union_covers(sh.rect, pin_m1)) {  // a via must land inside the pin it reaches
          ++off_pin;
          note("v1-off-pin", pin_layer, n.name.str(), int(sh.rect.xl), int(sh.rect.yl), int(sh.rect.xh), int(sh.rect.yh));
        }
      });
      for (size_t h = 0; h < hole_layers.size(); ++h) {
        if (!routed_layers[h]) {
          continue;
        }
        const auto& layer = *hole_layers[h];
        std::set<std::array<double, 4>> holes;  // one finding per hole, however many rules it breaks
        for (const auto& rule : hole_rules.at(layer)) {
          for (const auto& r : ph::small_enclosed_areas(contours[h], rule.area)) {
            const auto wide = [&](const ph::Rect& metal) {
              return std::min(metal.xh - metal.xl, metal.yh - metal.yl) > rule.width && metal.xl <= r.xh && metal.xh >= r.xl && metal.yl <= r.yh
                     && metal.yh >= r.yl;
            };
            if ((rule.width > 0 && std::ranges::none_of(contours[h], wide)) || !holes.insert({r.xl, r.yl, r.xh, r.yh}).second) {
              continue;
            }
            ++small_holes;
            note("minimum-enclosed-area", layer, n.name.str(), int(r.xl), int(r.yl), int(r.xh), int(r.yh));
          }
        }
      }
      if (cells.needs_route(tech, n)) {
        const auto r = ph::check_route_connectivity(tech, out, n, &cells, nullptr, &vias);
        if (!r.connected) {
          ++open_nets;
          note("open", "", n.name.str() + " (" + std::to_string(r.components) + " parts: " + r.reason + ")", 0, 0, 0, 0);
        }
      }
    }
    for (const auto& c : out.components) {  // cell obstructions above M1 are fixed metal too
      const auto& mc = tech.macros.at(c.macro.str());
      for (const auto& o : mc.obstructions) {
        if (above_pins(o.layer) || tech.cut_layers.contains(o.layer)) {
          const ph::Shape shape{o.layer, ph::placed_rect(mc, c.place, out.dbu, o.rect), o.obstruction_rule};
          via_checks.add(shape, {});
          add(shape, -1, false, obs_width(o, out.dbu));
        }
      }
    }
    std::vector<std::unordered_map<int, std::vector<ph::Rect>>> pin_areas(L.size());
    std::vector<Loose> pin_metal;  // cell pin metal on routed layers, with the pin's net (-1: unconnected or power)
    // pin_nets by cell, each cell's pins from pins_at[cell] to pins_at[cell + 1] in net order (a counting sort)
    std::vector<uint32_t> pins_at(out.components.size() + 1, 0);
    for (const auto& p : pin_nets) {
      ++pins_at[p.cell + 1];
    }
    std::partial_sum(pins_at.begin(), pins_at.end(), pins_at.begin());
    std::vector<std::pair<std::string_view, int>> cell_pins(pin_nets.size());
    {
      auto at = pins_at;
      for (const auto& p : pin_nets) {
        cell_pins[at[p.cell]++] = {p.pin, p.net};
      }
      std::vector<Pin_net>().swap(pin_nets);  // not held beside its grouped copy
    }
    for (const auto& c : out.components) {
      const auto& mc = tech.macros.at(c.macro.str());
      const auto cell = size_t(&c - out.components.data());
      const std::span<const std::pair<std::string_view, int>> conns(cell_pins.data() + pins_at[cell], pins_at[cell + 1] - pins_at[cell]);
      for (const auto& [pin_name, pin] : mc.pins) {
        int net = -1;
        for (const auto& [p, n] : conns) {
          net = p == pin_name ? n : net;
        }
        for (const auto& sh : pin.shapes) {
          if (via_checks.needs_metal(sh.layer) && !sh.rect.empty() && tech.layers.contains(sh.layer)) {
            via_checks.add({sh.layer, ph::placed_rect(mc, c.place, out.dbu, sh.rect)}, net > 0 ? net_name(net) : std::string{});
          }
          for (size_t l = 0; l < L.size(); ++l) {
            if (L[l].name == sh.layer && !sh.rect.empty()) {
              const auto r = ph::placed_rect(mc, c.place, out.dbu, sh.rect);
              pin_metal.push_back({int(l), r, net});
              if (net > 0) {
                pin_areas[l][net].push_back({std::round(r.xl), std::round(r.yl), std::round(r.xh), std::round(r.yh)});
              }
            }
          }
        }
      }
    }
    int64_t shorts = 0, end_to_end = 0, facing = 0, uneven = 0, die_edge = 0, min_len = 0, wide = 0;
    // The pads that vias of the route have on a track, where they stick out beside the wire and a rule looks at their corners.
    std::vector<std::map<int, std::vector<Piece>>> wide_pads(L.size());
    for (const auto& w : loose) {
      const auto& ly = L[w.l];
      if (!w.routed || !ly.legal) {
        continue;
      }
      const auto [plo, phi, alo, ahi] = ly.horiz ? std::array{w.r.yl, w.r.yh, w.r.xl, w.r.xh} : std::array{w.r.xl, w.r.xh, w.r.yl, w.r.yh};
      const auto track = std::lower_bound(ly.tc.begin(), ly.tc.end(), int(plo) + ly.w / 2);
      if (track != ly.tc.end() && *track + ly.w / 2 <= phi) {
        wide_pads[w.l][int(track - ly.tc.begin())].push_back({int(alo), int(ahi), w.net});
      }
    }
    for (auto& layer : wide_pads) {
      for (auto& [t, v] : layer) {
        std::ranges::sort(v, {}, &Piece::hi);
      }
    }
    // Via pads wider than the wire are loose metal of their net. They count toward the minimum area of the piece
    // they sit on.
    std::unordered_map<int64_t, std::vector<size_t>> pads_of;  // layer and net -> loose shapes
    for (size_t i = 0; i < loose.size(); ++i) {
      if (loose[i].net > 0 && L[loose[i].l].min_area > 0) {
        pads_of[int64_t(loose[i].l) << 40 | loose[i].net].push_back(i);
      }
    }
    std::vector<Piece> merged;  // reused: each track's merged pieces swap with its old list
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      for (auto& [t, v] : on[l]) {  // merge what touches inside one net
        std::sort(v.begin(), v.end(), [](const Piece& a, const Piece& b) { return std::tie(a.net, a.lo) < std::tie(b.net, b.lo); });
        merged.clear();
        for (const auto& p : v) {
          if (!merged.empty() && merged.back().net == p.net && merged.back().hi >= p.lo) {
            merged.back().hi = std::max(merged.back().hi, p.hi);
          } else {
            merged.push_back(p);
          }
        }
        v.swap(merged);
        std::sort(v.begin(), v.end(), [](const Piece& a, const Piece& b) { return a.lo < b.lo; });
        for (size_t i = 0; i < v.size(); ++i) {
          int64_t beside = 0;  // largest pad area outside the strip of this piece
          if (v[i].net > 0 && v[i].hi - v[i].lo < ly.minlen) {
            if (const auto mine = pads_of.find(int64_t(l) << 40 | v[i].net); mine != pads_of.end()) {
              const int low = ly.tc[t] - ly.w / 2, high = ly.tc[t] + ly.w / 2;
              for (size_t k : mine->second) {
                const auto& r = loose[k].r;
                const int64_t plo = std::lround(ly.horiz ? r.yl : r.xl), phi = std::lround(ly.horiz ? r.yh : r.xh);
                const int64_t alo = std::lround(ly.horiz ? r.xl : r.yl), ahi = std::lround(ly.horiz ? r.xh : r.yh);
                if (plo <= low && phi >= high && alo >= v[i].lo && ahi <= v[i].hi) {
                  beside = std::max(beside, (phi - plo - ly.w) * (ahi - alo));
                }
              }
              // A pin jog leaves the piece across the tracks: its metal outside the strip is area of the same shape.
              for (size_t k : mine->second) {
                const auto& r = loose[k].r;
                const int64_t plo = std::lround(ly.horiz ? r.yl : r.xl), phi = std::lround(ly.horiz ? r.yh : r.xh);
                const int64_t alo = std::lround(ly.horiz ? r.xl : r.yl), ahi = std::lround(ly.horiz ? r.xh : r.yh);
                const int64_t in = std::min<int64_t>(phi, high) - std::max<int64_t>(plo, low);
                if (in > 0 && !(plo <= low && phi >= high) && alo >= v[i].lo && ahi <= v[i].hi) {
                  beside += (phi - plo - in) * (ahi - alo);
                }
              }
            }
          }
          if (v[i].net > 0 && v[i].hi - v[i].lo < ly.minlen && (beside == 0 || ly.whole_minlen || int64_t(v[i].hi - v[i].lo) * ly.w + beside < ly.min_area)) {
            // Metal already inside the net's LEF pin adds no new short wire. Check its full footprint, including seams between pin rectangles.
            const auto pins = pin_areas[l].find(v[i].net);
            const double low = ly.tc[t] - ly.w / 2, high = ly.tc[t] + ly.w / 2;
            const double lo = v[i].lo, hi = v[i].hi;
            const ph::Rect footprint = ly.horiz ? ph::Rect{lo, low, hi, high} : ph::Rect{low, lo, high, hi};
            if (pins == pin_areas[l].end() || !ph::rect_union_covers(footprint, pins->second)) {
              ++min_len;
              on_track("min-length", l, t, v[i].lo, v[i].hi, net_name(v[i].net));
            }
          }
          for (const int inset : {v[i].lo - ly.die_lo, ly.die_hi - v[i].hi}) {
            if (v[i].net > 0 && std::ranges::any_of(ly.end_bands, [&](const auto& band) { return inset >= band.first && inset < band.second; })) {
              ++die_edge;
              on_track("die-edge", l, t, v[i].lo, v[i].hi, net_name(v[i].net));
            }
          }
          for (size_t j = i + 1; j < v.size() && v[j].lo - v[i].hi < ly.e2e; ++j) {
            const auto both = net_name(v[i].net) + " " + net_name(v[j].net);
            if (v[j].lo <= v[i].hi) {
              if (v[i].net != v[j].net) {
                ++shorts;
                on_track("short", l, t, v[j].lo, std::min(v[i].hi, v[j].hi), both);
              }
            } else {
              ++end_to_end;
              on_track("end-to-end", l, t, v[i].hi, v[j].lo, both);
            }
          }
        }
      }
      for (const auto& [t, v] : wide_pads[l]) {  // via pads beside the line ends and the pads on the next tracks
        for (const int u : {t - 1, t + 1}) {
          if (u < 0 || u >= int(ly.tc.size()) || std::abs(ly.tc[u] - ly.tc[t]) > ly.pitch) {
            continue;
          }
          // Both lists are sorted by their high end. No pad is longer than two wire ends.
          const auto check = [&](const std::map<int, std::vector<Piece>>& metal, const livehd::routing::Pad_gap& gap) {
            const auto there = metal.find(u);
            if (there == metal.end()) {
              return;
            }
            for (const auto& pad : v) {
              auto other = std::ranges::lower_bound(there->second, pad.lo - gap.apart, {}, &Piece::hi);
              for (; other != there->second.end() && other->lo <= pad.hi + gap.apart + 2 * ly.ext; ++other) {
                if (!gap.ok(pad.lo, pad.hi, other->lo, other->hi)) {
                  ++facing;
                  on_track("facing-ends", l, t, std::min(pad.lo, other->hi), std::max(pad.hi, other->lo), net_name(pad.net) + " " + net_name(other->net));
                }
              }
            }
          };
          check(on[l], ly.pad_end);
          if (u > t) {  // each pair of pads once
            check(wide_pads[l], ly.pad_pad);
          }
        }
      }
      for (const auto& [t, v] : on[l]) {  // facing ends on the next track
        const auto up = on[l].find(t + 1);
        if (up == on[l].end() || ly.tc[t + 1] - ly.tc[t] > ly.pitch) {
          continue;
        }
        // Both lists are sorted by their low end: the pieces that start just past an end are found by a search.
        const auto ends = [&](const std::vector<Piece>& first, const std::vector<Piece>& second, bool swapped) {
          for (const auto& a : first) {
            auto b = std::lower_bound(second.begin(), second.end(), a.hi - ly.overlap + 1, [](const Piece& x, int at) { return x.lo < at; });
            for (; b != second.end() && b->lo - a.hi < ly.cs; ++b) {
              if (ly.facing_ok(int64_t(b->lo) - a.hi) || b->hi <= a.hi || b->lo <= a.lo) {
                continue;  // a short piece beside the other one does not face it
              }
              ++facing;
              on_track("facing-ends", l, t, a.hi, b->lo, swapped ? net_name(b->net) + " " + net_name(a.net) : net_name(a.net) + " " + net_name(b->net));
            }
          }
        };
        ends(v, up->second, false);
        ends(up->second, v, true);
        if (ly.step == 0 && ly.level) {
          continue;
        }
        // Wires of two nets beside each other: their ends that point the same way are level or a step apart.
        for (const auto& a : v) {
          auto b = std::lower_bound(up->second.begin(), up->second.end(), a.lo, [](const Piece& x, int at) { return x.hi <= at; });
          for (; b != up->second.end() && b->lo < a.hi; ++b) {
            if (a.net <= 0 || b->net <= 0 || a.net == b->net) {
              continue;
            }
            for (const auto& [mine, other] : {
                     std::pair{a.lo, b->lo},
                     std::pair{a.hi, b->hi}
            }) {
              if (!ly.step_ok(int64_t(other) - mine)) {
                ++uneven;
                on_track("uneven-ends", l, t, std::min(mine, other), std::max(mine, other), net_name(a.net) + " " + net_name(b->net));
              }
            }
          }
        }
      }
    }
    // Signal wires against wide or off-track metal: the spacing the LEF asks, and the end spacing where a wire end
    // faces the shape.
    for (const auto& w : loose) {
      const auto& ly = L[w.l];
      const int plo = int(ly.horiz ? w.r.yl : w.r.xl), phi = int(ly.horiz ? w.r.yh : w.r.xh);
      const int alo = int(ly.horiz ? w.r.xl : w.r.yl), ahi = int(ly.horiz ? w.r.xh : w.r.yh);
      const int reach = int(std::max<int64_t>(rule_spacing_max(ly), ly.e2e));
      const int thick = std::max(ly.w, std::min({phi - plo, ahi - alo, w.as_wide}));
      const int first = int(std::lower_bound(ly.tc.begin(), ly.tc.end(), plo - reach - ly.w / 2) - ly.tc.begin());
      for (auto it = on[w.l].lower_bound(first); it != on[w.l].end(); ++it) {
        const int t = it->first;
        const auto& v = it->second;
        const int c = ly.tc[t];
        if (c - ly.w / 2 - phi >= reach) {
          break;
        }
        const int64_t across = std::max({0, plo - (c + ly.w / 2), (c - ly.w / 2) - phi});
        if (across >= reach) {
          continue;
        }
        auto p = std::lower_bound(v.begin(), v.end(), alo - reach, [](const Piece& x, int at) { return x.hi <= at; });
        for (; p != v.end() && p->lo < ahi + reach; ++p) {
          if (p->net != w.net && p->net > 0) {
            const int64_t along = std::max({0, alo - p->hi, p->lo - ahi});
            const int64_t run = across == 0  ? std::min(phi, c + ly.w / 2) - std::max(plo, c - ly.w / 2)
                                : along == 0 ? std::min(ahi, p->hi) - std::max(alo, p->lo)
                                             : 0;
            int64_t need = rule_spacing(ly, thick, run);
            if (across == 0 && run > 0) {
              need = std::max<int64_t>(need, ly.e2e);
            }
            if (across * across + along * along >= need * need) {
              continue;
            }
            if (w.net < 0) {
              // A port's own bar is input metal like the shape beside it: only what the route added is checked.
              if (size_t(p->net) <= own.size()
                  && std::ranges::any_of(own[p->net - 1], [&](const Own& ts) { return ts.l == int(w.l) && ts.t == t && ts.lo <= p->lo && p->hi <= ts.hi; })) {
                continue;
              }
              const auto pins = edge_pins.find(p->net);
              bool overlaps_pin = false;
              if (pins != edge_pins.end()) {
                for (const auto& e : pins->second) {
                  const int elo = int(std::lround(ly.horiz ? e.r.xl : e.r.yl)), ehi = int(std::lround(ly.horiz ? e.r.xh : e.r.yh));
                  const int ec = int(std::lround(ly.horiz ? e.r.yl + e.r.yh : e.r.xl + e.r.xh)) / 2;
                  overlaps_pin = overlaps_pin || (e.l == w.l && std::abs(ec - c) <= 1 && p->lo <= ehi && p->hi >= elo);
                }
              }
              if (overlaps_pin) {
                continue;
              }
            }
            ++wide;
            on_track("wide-spacing", w.l, t, p->lo, p->hi, net_name(p->net) + " " + net_name(w.net));
          }
        }
      }
    }
    // Check off-track metal, including wide via pads and jogs, against other nets' pads, ports, obstructions, power and cell pins.
    // Check cell pin shapes on a routed layer against track wires. Use the spacing for the wider shape and enforce it diagonally
    // where the shapes have no common run. The wide-spacing check covers pads beside track wires. A wire may continue a macro
    // pin out of the macro's obstruction. Touching shapes of one net on a RECTONLY layer must form a rectangle.
    // On a layer with a minimum step, or an area rule for metal that is no rectangle, the same shapes make one outline.
    int64_t metal_space = 0, metal_short = 0, rect_only = 0, min_step = 0, polygon_area = 0;
    auto& bends_at_pins = stat["macro_pin_bends_on_rect_only_layers"] = 0;
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      const auto& layer_rules = tech.layers.at(ly.name).rules;
      const bool outlines = !layer_rules.min_step.empty() || ly.polygon_area > 0;
      struct Metal {
        int64_t xl, yl, xh, yh;
        int net;
        uint8_t kind;  // 0 written by the route off the tracks, 1 other off-track metal, 2 cell pin, 3 on a track
        int as_wide = INT32_MAX;
      };
      std::vector<Metal> m;
      const auto push = [&](const Loose& w, uint8_t kind) {
        m.push_back({std::llround(w.r.xl), std::llround(w.r.yl), std::llround(w.r.xh), std::llround(w.r.yh), w.net, kind, w.as_wide});
      };
      bool seeds = false;
      for (const auto& w : loose) {
        if (w.l == int(l)) {
          push(w, w.routed ? 0 : 1);
          seeds = seeds || w.routed || ((ly.rect_only || outlines) && w.net > 0);
        }
      }
      for (const auto& p : pin_metal) {
        if (p.l == int(l)) {
          push(p, 2);
          seeds = true;
        }
      }
      if (!seeds) {
        continue;
      }
      for (const auto& [t, v] : on[l]) {
        const int64_t lo = ly.tc[t] - ly.w / 2, hi = ly.tc[t] + ly.w / 2;
        for (const auto& p : v) {
          ly.horiz ? m.push_back({p.lo, lo, p.hi, hi, p.net, 3}) : m.push_back({lo, p.lo, hi, p.hi, p.net, 3});
        }
      }
      const int64_t reach = rule_spacing_max(ly);
      const int64_t cell = std::max<int64_t>(8 * int64_t(ly.pitch), 2 * reach);
      std::unordered_map<uint64_t, std::vector<uint32_t>> bins;
      const auto cells_of = [&](const Metal& a, int64_t grow, const auto& visit) {
        // Both sides use the same monotone coordinate mapping, including at negative die coordinates.
        for (int64_t bx = (a.xl - grow) / cell; bx <= (a.xh + grow) / cell; ++bx) {
          for (int64_t by = (a.yl - grow) / cell; by <= (a.yh + grow) / cell; ++by) {
            visit(bkey(int(bx), int(by)));
          }
        }
      };
      for (size_t i = 0; i < m.size(); ++i) {
        cells_of(m[i], 0, [&](uint64_t key) { bins[key].push_back(uint32_t(i)); });
      }
      std::vector<uint32_t> seen(m.size(), UINT32_MAX);
      const auto near = [&](size_t i, int64_t grow, const auto& visit) {
        cells_of(m[i], grow, [&](uint64_t key) {
          const auto it = bins.find(key);
          if (it == bins.end()) {
            return;
          }
          for (const uint32_t j : it->second) {
            if (j != i && seen[j] != uint32_t(i)) {
              seen[j] = uint32_t(i);
              visit(j);
            }
          }
        });
      };
      const auto touches
          = [](const Metal& a, const Metal& b) { return std::min(a.xh, b.xh) >= std::max(a.xl, b.xl) && std::min(a.yh, b.yh) >= std::max(a.yl, b.yl); };
      // a net's wire continuing its macro pin out of the macro (its obstruction around the pin is not another net's metal)
      const auto continues_pin = [&](const Metal& a) {
        const auto pins = edge_pins.find(a.net);
        if (pins == edge_pins.end()) {
          return false;
        }
        for (const auto& e : pins->second) {
          if (e.l == int(l) && touches(a, {std::llround(e.r.xl), std::llround(e.r.yl), std::llround(e.r.xh), std::llround(e.r.yh), a.net, 2})) {
            return true;
          }
        }
        return false;
      };
      const auto width = [](const Metal& a) { return std::min({a.xh - a.xl, a.yh - a.yl, int64_t(a.as_wide)}); };
      for (size_t i = 0; i < m.size(); ++i) {
        const auto& a = m[i];
        if (a.kind != 0 && a.kind != 2) {
          continue;
        }
        near(i, reach, [&](uint32_t j) {
          const auto& b = m[j];
          if ((a.net > 0 && a.net == b.net) || (a.net < 0 && b.net < 0)) {
            return;
          }
          if ((a.kind == 2 && b.kind != 3) || (a.kind == 0 && b.kind == 3 && b.net > 0) || (a.kind == 0 && b.kind == 0 && j < i)) {
            return;  // input metal against input metal; a pad beside a wire on a track; a pair of pads seen once
          }
          const int64_t dx = std::max<int64_t>({0, b.xl - a.xh, a.xl - b.xh});
          const int64_t dy = std::max<int64_t>({0, b.yl - a.yh, a.yl - b.yh});
          const bool touching = dx == 0 && dy == 0;
          if (!touching) {
            if (dx >= reach || dy >= reach) {
              return;
            }
            const int64_t wider = std::max(width(a), width(b));
            // by the parallel run: the overlap of the projections, none for a corner
            const int64_t run = dy == 0 ? std::min(a.yh, b.yh) - std::max(a.yl, b.yl) : dx == 0 ? std::min(a.xh, b.xh) - std::max(a.xl, b.xl) : 0;
            const int64_t need = rule_spacing(ly, wider, run);
            if (dx * dx + dy * dy >= need * need) {
              return;
            }
          }
          if ((b.net < 0 && continues_pin(a)) || (a.net < 0 && continues_pin(b))) {
            return;
          }
          const auto names = (a.net < 0 && b.net > 0) ? net_name(b.net) + " " + net_name(a.net) : net_name(a.net) + " " + net_name(b.net);
          if (touching) {
            ++metal_short;
            note("metal-short", ly.name, names, int(std::max(a.xl, b.xl)), int(std::max(a.yl, b.yl)), int(std::min(a.xh, b.xh)), int(std::min(a.yh, b.yh)));
          } else {
            ++metal_space;
            note("metal-spacing", ly.name, names, int(dx > 0 ? std::min(a.xh, b.xh) : std::max(a.xl, b.xl)),
                 int(dy > 0 ? std::min(a.yh, b.yh) : std::max(a.yl, b.yl)), int(dx > 0 ? std::max(a.xl, b.xl) : std::min(a.xh, b.xh)),
                 int(dy > 0 ? std::max(a.yl, b.yl) : std::min(a.yh, b.yh)));
          }
        });
      }
      if (!ly.rect_only && !outlines) {
        continue;
      }
      // The shapes of one net that touch an off-track shape of it (a jog, a port bar, a wide pad) and each other. With RECTONLY
      // they must cover their bounding box exactly.
      std::fill(seen.begin(), seen.end(), UINT32_MAX);
      std::vector<uint8_t> done(m.size(), 0);
      for (size_t i = 0; i < m.size(); ++i) {
        if (done[i] || m[i].net <= 0 || m[i].kind == 3 || (m[i].kind == 2 && !outlines)) {
          continue;
        }
        std::vector<uint32_t> part{uint32_t(i)};
        done[i] = 1;
        for (size_t k = 0; k < part.size() && part.size() <= 64; ++k) {
          near(part[k], 0, [&](uint32_t j) {
            if (!done[j] && m[j].net == m[i].net && touches(m[part[k]], m[j])) {
              done[j] = 1;
              part.push_back(j);
            }
          });
        }
        if (part.size() < 2 || part.size() > 64) {
          continue;
        }
        Metal box = m[i];
        for (const uint32_t j : part) {
          box = {std::min(box.xl, m[j].xl), std::min(box.yl, m[j].yl), std::max(box.xh, m[j].xh), std::max(box.yh, m[j].yh), box.net, 0};
        }
        if (outlines) {
          std::vector<ph::Rect> metal, pins;
          for (const uint32_t j : part) {
            metal.push_back({double(m[j].xl), double(m[j].yl), double(m[j].xh), double(m[j].yh)});
            if (m[j].kind == 2) {
              pins.push_back(metal.back());
            }
          }
          const auto steps = [&](std::span<const ph::Rect> rects) {
            return std::ranges::any_of(ph::metal_outlines(rects).contours,
                                       [&](const auto& c) { return ph::broken_min_step(layer_rules, out.dbu, c) != nullptr; });
          };
          if (!layer_rules.min_step.empty() && steps(metal) && !steps(pins)) {  // a step inside a library pin is not the route's
            ++min_step;
            note("minimum-step", ly.name, net_name(m[i].net), int(box.xl), int(box.yl), int(box.xh), int(box.yh));
          }
          const auto shape = ph::metal_outlines(metal);
          if (shape.area < double(ly.polygon_area) && (shape.contours.size() > 1 || shape.contours.front().length.size() > 4)) {
            ++polygon_area;
            note("polygon-area", ly.name, net_name(m[i].net), int(box.xl), int(box.yl), int(box.xh), int(box.yh));
          }
        }
        if (!ly.rect_only || std::ranges::none_of(part, [&](uint32_t j) { return m[j].kind < 2; })) {
          continue;
        }
        // the union covers the box when every cell of the grid its edges make is inside some shape
        std::vector<int64_t> xs, ys;
        for (const uint32_t j : part) {
          xs.insert(xs.end(), {m[j].xl, m[j].xh});
          ys.insert(ys.end(), {m[j].yl, m[j].yh});
        }
        std::sort(xs.begin(), xs.end());
        xs.erase(std::unique(xs.begin(), xs.end()), xs.end());
        std::sort(ys.begin(), ys.end());
        ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
        bool full = true;
        for (size_t xi = 0; full && xi + 1 < xs.size(); ++xi) {
          for (size_t yi = 0; full && yi + 1 < ys.size(); ++yi) {
            full = std::any_of(part.begin(), part.end(),
                               [&](uint32_t j) { return m[j].xl <= xs[xi] && m[j].xh >= xs[xi + 1] && m[j].yl <= ys[yi] && m[j].yh >= ys[yi + 1]; });
          }
        }
        // A macro pin that is left across the tracks has a bend after it: the place of the pin decided that, not the route.
        const bool side_pin = !full && std::ranges::any_of(part, [&](uint32_t j) {
          const int64_t w = m[j].xh - m[j].xl, h = m[j].yh - m[j].yl;
          return m[j].kind == 0 && (ly.horiz ? h > w : w > h) && continues_pin(m[j]);
        });
        if (side_pin) {
          ++bends_at_pins;
        } else if (!full) {
          ++rect_only;
          note("rect-only", ly.name, net_name(m[i].net), int(box.xl), int(box.yl), int(box.xh), int(box.yh));
        }
      }
    }
    for (const auto* key : {"verify_cut_spacing", "verify_cut_duplicate", "verify_cut_layer_spacing", "verify_enclosure", "verify_parallel_enclosure",
                            "verify_enclosure_with_eol", "verify_concave_corners", "verify_min_length_with_cut", "verify_max_via_stack"}) {
      stat[key] = 0;
    }
    // Not enforced, as for the default wires in cut_rules_not_enforced: vias on pins that are narrower than an enclosure
    // about line ends wants beside the cut, where the pin has no better place.
    auto& side_overhangs = stat["pin_vias_without_side_overhang"] = 0;
    for (const auto& f : via_checks.check(&side_overhangs)) {
      note(f.kind.c_str(), f.layer, f.nets, int(f.box.xl), int(f.box.yl), int(f.box.xh), int(f.box.yh));
      auto key = "verify_" + f.kind;
      std::ranges::replace(key, '-', '_');
      ++stat[key];
    }
    // placement: a cell sits on the site grid inside one ROW statement and overlaps no other cell, no hard placement
    // blockage and no taller cell that reaches into its row
    int64_t overlaps = 0, off_site = 0;
    struct Used {
      int lo, hi;
      bool cell;
    };
    std::map<int, std::vector<Used>> rows;
    std::map<int64_t, std::vector<const ph::Row*>> sites;
    for (const auto& row : out.rows) {
      sites[row.y].push_back(&row);
    }
    const auto cover = [&](const ph::Rect& r, int skip_y) {
      for (const auto& [y, parts] : row_parts) {
        if (y != skip_y && y < r.yh && y + row_h > r.yl) {
          rows[y].push_back({int(r.xl), int(r.xh), false});
        }
      }
    };
    for (const auto& b : out.blockages) {
      if (!b.soft) {
        for (const auto& r : b.rectangles) {
          cover(r, INT32_MIN);
        }
      }
    }
    for (const auto& b : out.snapshot_blockages) {
      if (b.placement && !b.soft) {
        for (const auto& r : b.rectangles) {
          cover(r, INT32_MIN);
        }
      }
    }
    for (const auto& c : out.components) {
      const auto& m = tech.macros.at(c.macro.str());
      const auto box = footprint(m, c.place, out.dbu);
      const int w = int(box.xh - box.xl), h = int(box.yh - box.yl);
      rows[int(c.place.y)].push_back({int(c.place.x), int(c.place.x) + w, true});
      if (h > row_h + 1 || m.klass.starts_with("BLOCK")) {
        cover(box, int(c.place.y));
        if (!m.klass.starts_with("CORE")) {
          continue;
        }
      }
      bool legal = h > 0 && h % row_h == 0 && ph::orientation_allowed(m, c.place.orientation);
      for (int64_t dy = 0; legal && dy < h; dy += row_h) {
        const auto band = sites.find(c.place.y + dy);
        legal = band != sites.end() && std::ranges::any_of(band->second, [&](const ph::Row* row) {
                  const auto o = ph::row_site_at(tech, *row, m, c.place.x, w, out.dbu, out.rows.front().site);
                  return o && (dy != 0 || c.place.orientation == *o || c.place.orientation == mirrored(*o));
                });
      }
      if (!legal) {
        ++off_site;
        note("cell-off-site", "", c.name.str(), int(c.place.x), int(c.place.y), int(c.place.x) + w, int(c.place.y) + h);
      }
    }
    for (auto& [y, v] : rows) {
      std::sort(v.begin(), v.end(), [](const Used& a, const Used& b) { return a.lo < b.lo; });
      for (size_t i = 0; i < v.size(); ++i) {
        for (size_t j = i + 1; j < v.size() && v[j].lo < v[i].hi; ++j) {
          if (v[i].cell || v[j].cell) {
            ++overlaps;
            note("cell-overlap", "", "", v[j].lo, y, std::min(v[i].hi, v[j].hi), y + row_h);
          }
        }
      }
    }
    int64_t cell_edges = 0;
    ph::Cell_edge_rules(tech, out.dbu).for_each_violation(out, [&](const ph::Component& a, const ph::Component& b) {
      ++cell_edges;
      const auto r = footprint(tech.macros.at(a.macro), a.place, out.dbu).hull(footprint(tech.macros.at(b.macro), b.place, out.dbu));
      note("cell-edge-spacing", "", a.name + " " + b.name, int(r.xl), int(r.yl), int(r.xh), int(r.yh));
    });
    stat["verify_cell_edge_spacing"] = cell_edges;
    int64_t pin_spacing = 0;
    ph::check_routed_pin_rules(tech, out, [&](const ph::Shape& wire, const std::string& net, const std::string& pin_net_name) {
      ++pin_spacing;
      const auto& r = wire.rect;
      note("pin-spacing", wire.layer, net + " " + pin_net_name, int(r.xl), int(r.yl), int(r.xh), int(r.yh));
    });
    stat["verify_min_enclosed_area"] = small_holes;
    stat["verify_pin_spacing"] = pin_spacing;
    stat["verify_short"] = shorts;
    stat["verify_end_to_end"] = end_to_end;
    stat["verify_facing_ends"] = facing;
    stat["verify_uneven_ends"] = uneven;
    stat["verify_die_edge"] = die_edge;
    stat["verify_min_length"] = min_len;
    stat["verify_wide_spacing"] = wide;
    stat["verify_cell_overlap"] = overlaps;
    stat["verify_cell_off_site"] = off_site;
    stat["verify_open_nets"] = open_nets;
    stat["verify_nets_without_wires"] = bare_nets;
    stat["verify_v1_off_pin"] = off_pin;
    stat["verify_metal_spacing"] = metal_space;
    stat["verify_metal_short"] = metal_short;
    stat["verify_rect_only"] = rect_only;
    stat["verify_minimum_step"] = min_step;
    stat["verify_polygon_area"] = polygon_area;
    stat["vcheck_ms"] += int64_t((now_s() - check_t0) * 1000);
    stat["vcheck_cpu_ms"] += int64_t((cpu_s() - check_c0) * 1000);
    write_verify_report();
    for (size_t i = 0; opt.verbose && i < found.size() && i < 20; ++i) {  // the report file has every finding
      const auto& x = found[i];
      std::cerr << "verify " << x.kind << ' ' << x.layer << ' ' << x.nets << " (" << x.xl << ' ' << x.yl << ") (" << x.xh << ' ' << x.yh << ")\n";
    }
    if (routed) {
      *routed = parsed.use_count() == 1 ? std::move(*parsed) : *parsed;
    } else if (keep_parse && written && written_path == def) {
      parsed_text = written;
      parsed_def = std::move(parsed);
    }
  }

  // Direct access can start exactly on a pin edge. For RC, split the wire just inside the
  // on-track pin strap instead. The entire strap is present on that track. Never shift a via.
  int contact_along(size_t ni, const Pin& pin, const Cand& c) const {
    const int at = L[c.L].horiz ? c.x : c.y;
    if (pin.comp >= 0 && c.cut < 0) {
      for (const auto& o : own[ni]) {
        if (o.l == c.L && o.t == c.t && &nets[ni].pins[o.pin] == &pin && o.hi - o.lo > grid && (at == o.lo || at == o.hi)) {
          return at == o.lo ? at + grid : at - grid;
        }
      }
    }
    return at;
  }

  // A standard-cell pin can have a strap on a routed layer as well as a base-layer landing.
  // Keep its track occupied, but do not export untouched library metal as an isolated RC branch.
  bool unused_pin_strap(const Seg& s, int l, int t) const {
    const auto& net = nets[s.net];
    for (const auto& o : own[s.net]) {
      if (o.l != l || o.t != t || o.lo != s.lo || o.hi != s.hi) {
        continue;
      }
      const auto& pin = net.pins[o.pin];
      if (pin.comp < 0 || pin.used < 0 || !pin.cands[pin.used].v1 || !net.bars.empty()) {
        return false;
      }
      const auto& ly = L[l];
      for (const auto& v : net.vias) {
        if (v.cl == l || v.cl == l + 1) {
          const int along = ly.horiz ? v.x : v.y;
          if ((ly.horiz ? v.y : v.x) == ly.tc[t] && s.lo <= along && along <= s.hi) {
            return false;
          }
        }
      }
      return true;
    }
    return false;
  }

  // ---------- the delivered DEF ----------
  // The text write_def last delivered to written_path (with keep_written), for the reads of that file that follow: the
  // verify, the undo of a via-reduction round, the chunk check and route_frame's hand-off read it from memory. The
  // verify keeps its parse of that text (with keep_parse) for a later read of the same text. The text is shared with the
  // undo copies of the post-route rounds, which go back to it; the parse is not (drop_parse): a round that changes the
  // route makes it stale, and holding it beside the undo copy and the round's own parse would raise peak memory.
  bool keep_written = false, keep_parse = false;
  std::string written_path;
  std::shared_ptr<const std::string> written;
  std::shared_ptr<const std::string> parsed_text;  // the text parsed_def was read from (read_def_snapshot with tech)
  std::shared_ptr<ph::Floorplan> parsed_def;
  void drop_parse() {
    parsed_def.reset();
    parsed_text.reset();
  }
  // The kept parse when it is of the text last delivered to `def`, else null.
  std::shared_ptr<ph::Floorplan> kept_parse(const std::string& def) const {
    if (written && written_path == def && parsed_def && parsed_text && (parsed_text == written || *parsed_text == *written)) {
      return parsed_def;
    }
    return nullptr;
  }
  // `def` read as read_def_snapshot(def, &tech) reads it (full: as read_def does); from memory when this router
  // delivered the text there.
  ph::Floorplan read_delivered(const std::string& def, bool full) const {
    if (written && written_path == def) {
      return full ? ph::read_def_text(*written, def) : ph::read_def_snapshot_text(*written, def, &tech, &fp);
    }
    return full ? ph::read_def(def) : ph::read_def_snapshot(def, &tech);
  }
  // The same read for the routed floorplan handed to route_frame's caller: the kept parse of the same text goes with it
  // when it is that floorplan.
  ph::Floorplan take_delivered(const std::string& def, bool full) {
    if (auto kept = kept_parse(def)) {
      drop_parse();
      auto read = kept.use_count() == 1 ? std::move(*kept) : *kept;
      if (!full || ph::snapshot_as_full_read(read)) {
        return read;
      }
    }
    return read_delivered(def, full);
  }

  // ---------- output ----------
  // The routed DEF is the input DEF with poses replaced and wires added. An in-memory frame is serialized here, once,
  // by the placement DEF writer: the same text a file handoff would have read.
  void write_def(const std::string& in, const std::string& output_path, const ph::Floorplan* frame = nullptr) {
    std::stringstream ss;
    if (!adopted.empty()) {
      // Tracks are a search index. They can merge a wire with a pin obstruction
      // or omit an off-grid macro stub. Keep the original paths of every net
      // that still owns them, including after a transaction rolls back.
      auto copy = frame ? *frame : fp;
      for (int ni : adopted) {
        if (!nets[ni].routed || nets[ni].routed_by != rb_adopted) {
          copy.nets[ni].wires.clear();
        }
      }
      if (!frame) {
        copy.components.resize(fp.components.size() - gap_width.size());  // the row-gap pseudo cells are not in the DEF
        for (size_t i = 0; i < copy.components.size(); ++i) {
          copy.components[i].place = def_place[i];  // the records are matched against the input poses below
        }
      }
      ph::write_def(copy, ss);
    } else if (frame) {
      ph::write_def(*frame, ss);
    } else {
      std::ifstream f(in);
      ss << f.rdbuf();
    }
    const std::string src = std::move(ss).str();
    // Verification can rewrite the DEF after a repair or rollback. Recompute the physical totals
    // for each emission, just like the per-net wire ledger. Keep cumulative search work intact.
    std::erase_if(stat, [](const auto& item) {
      const auto& key = item.first;
      return key.starts_with("wl_") || key.starts_with("vias_") || key == "unused_pin_straps" || key == "edge_pin_stub_wires" || key == "cells_repositioned";
    });
    // per-net wires from the tracks
    std::vector<std::string> wires(nets.size());
    for (auto& n : nets) {
      n.wire_dbu = 0;  // the wire ledger's routed length, summed with the layer totals below
    }
    ph::Route_via_cache input_vias;
    for (int ni : adopted) {
      auto& n = nets[ni];
      if (n.routed && n.routed_by == rb_adopted) {
        ph::visit_route_pieces(
            tech, fp, fp.nets[ni],
            [&](const ph::Shape& shape) {
              const auto& r = shape.rect;
              const auto length = int64_t(std::max(r.xh - r.xl, r.yh - r.yl));
              stat["wl_" + shape.layer] += length;
              n.wire_dbu += length;
            },
            [](auto, const auto&) {}, false, nullptr, &input_vias);
      }
    }
    const auto emit_route = [&](int ni) { return nets[ni].routed && nets[ni].routed_by != rb_adopted; };
    // Keep terminal contacts in the DEF topology even when their metal was
    // merged into a single interval. RC extraction needs distinct wire
    // points for pins that share a track.
    using Contact = std::tuple<int, int, int, int>;  // net, layer, track, along
    std::vector<Contact> contacts;
    for (size_t i = 0; i < nets.size(); ++i) {
      if (!emit_route(i)) {
        continue;
      }
      for (const auto& pin : nets[i].pins) {
        if (pin.used >= 0) {
          const auto& c = pin.cands[pin.used];
          contacts.emplace_back(int(i), c.L, c.t, contact_along(i, pin, c));
        }
      }
    }
    std::sort(contacts.begin(), contacts.end());
    contacts.erase(std::unique(contacts.begin(), contacts.end()), contacts.end());
    const auto emit = [](std::string& out, const Layer& ly, int across, int lo, int hi) {
      out += out.empty() ? "\n      + ROUTED " : "\n      NEW ";
      if (ly.horiz) {
        out += ly.name + " ( " + std::to_string(lo) + " " + std::to_string(across) + " 0 ) ( " + std::to_string(hi) + " * 0 )";
      } else {
        out += ly.name + " ( " + std::to_string(across) + " " + std::to_string(lo) + " 0 ) ( * " + std::to_string(hi) + " 0 )";
      }
    };
    for (size_t l = 0; l < L.size(); ++l) {
      const auto& ly = L[l];
      for (size_t t = 0; t < ly.tc.size(); ++t) {
        for (const auto& s : ly.tr[t].s) {
          if (s.net < 0 || !emit_route(s.net)) {
            continue;
          }
          if (l == 0 && s.hi - s.lo == ly.w && std::ranges::any_of(nets[s.net].bars, [&](const Cut& b) {
                return ly.horiz ? s.lo == b.xl && s.hi == b.xh && ly.tc[t] > b.yl && ly.tc[t] < b.yh
                                : s.lo == b.yl && s.hi == b.yh && ly.tc[t] > b.xl && ly.tc[t] < b.xh;
              })) {
            continue;  // middle track is entirely covered by the emitted jog
          }
          if (unused_pin_strap(s, int(l), int(t))) {
            ++stat["unused_pin_straps"];
            continue;
          }
          auto& out = wires[s.net];
          int lo = s.lo;
          for (auto it = std::upper_bound(contacts.begin(), contacts.end(), Contact{s.net, int(l), int(t), lo}); it != contacts.end(); ++it) {
            const auto [net, layer, track, at] = *it;
            if (net != s.net || layer != int(l) || track != int(t) || at >= s.hi) {
              break;
            }
            emit(out, ly, ly.tc[t], lo, at);
            lo = at;
          }
          emit(out, ly, ly.tc[t], lo, s.hi);
          stat["wl_" + ly.name] += s.hi - s.lo;
          nets[s.net].wire_dbu += s.hi - s.lo;
        }
      }
    }
    for (size_t i = 0; i < stubs.size(); ++i) {
      const auto& sb = stubs[i];
      const auto& net = nets[sb.net];
      const auto& pin = net.pins[sb.pin];
      if (!emit_route(sb.net) || pin.used < 0 || pin.cands[pin.used].stub != int(i) || (sb.lo == sb.pin_lo && sb.hi == sb.pin_hi)) {
        continue;
      }
      // Emit the selected extension in full. If the via lands directly on existing pin metal, the LEF already
      // supplies that conductor; duplicating a short pin as a signal wire creates a false minimum-length segment.
      const auto& ly = L[sb.l];
      const int lo = sb.lo, hi = sb.hi;
      const int c = (sb.plo + sb.phi) / 2;
      emit(wires[sb.net], ly, c, lo, hi);
      stat["wl_" + ly.name] += hi - lo;
      nets[sb.net].wire_dbu += hi - lo;
      ++stat["edge_pin_stub_wires"];
    }
    for (size_t i = 0; i < nets.size(); ++i) {  // pin jogs: across the first layer's direction
      if (!emit_route(i)) {
        continue;
      }
      for (const auto& b : nets[i].bars) {
        const auto& ly = L[0];
        auto& o = wires[i];
        o += o.empty() ? "\n      + ROUTED " : "\n      NEW ";
        // Half a width past both centre lines: the jog then crosses the full width of the wire it meets (a jog that
        // stops on the centre line overlaps the wire's two DEF pieces by half a width each, which a checker reads as
        // too little metal), and at the via it stays inside the pad.
        const std::string e = " " + std::to_string(ly.w / 2) + " )";
        if (ly.horiz) {
          o += ly.name + " ( " + std::to_string((b.xl + b.xh) / 2) + " " + std::to_string(b.yl) + e + " ( * " + std::to_string(b.yh) + e;
        } else {
          o += ly.name + " ( " + std::to_string(b.xl) + " " + std::to_string((b.yl + b.yh) / 2) + e + " ( " + std::to_string(b.xh) + " *" + e;
        }
        stat["wl_" + ly.name] += ly.horiz ? b.yh - b.yl : b.xh - b.xl;
        nets[i].wire_dbu += ly.horiz ? b.yh - b.yl : b.xh - b.xl;
      }
    }
    for (const auto& j : jogs) {  // across the layer's direction, centre line to centre line
      if (!emit_route(j.net)) {
        continue;
      }
      const auto& ly = L[j.l];
      const int a = std::min(j.from, ly.tc[j.ta]), b = std::max(j.from, ly.tc[j.ta]);
      auto& o = wires[j.net];
      o += o.empty() ? "\n      + ROUTED " : "\n      NEW ";
      const std::string e = " " + std::to_string(ly.w / 2) + " )";  // across the full width of the bar and of the landing
      if (ly.horiz) {
        o += ly.name + " ( " + std::to_string(j.at) + " " + std::to_string(a) + e + " ( * " + std::to_string(b) + e;
      } else {
        o += ly.name + " ( " + std::to_string(a) + " " + std::to_string(j.at) + e + " ( " + std::to_string(b) + " *" + e;
      }
      stat["wl_" + ly.name] += b - a;
      nets[j.net].wire_dbu += b - a;
    }
    {  // the wire ledger: routed nets and their length by the phase that routed them
      std::array<int64_t, rb_count + 1> count{}, length{};
      for (const auto& n : nets) {
        if (n.skip || !n.routed) {
          continue;
        }
        const size_t k = n.routed_by >= 0 && n.routed_by < rb_count ? size_t(n.routed_by) : size_t(rb_count);
        ++count[k];
        length[k] += n.wire_dbu;
      }
      for (size_t k = 0; k <= size_t(rb_count); ++k) {
        const std::string name = k < size_t(rb_count) ? routed_by_name[k] : "other";
        stat["ledger_nets_" + name] = count[k];
        stat["ledger_wire_dbu_" + name] = length[k];
      }
    }
    const auto lower = [&](int cut) -> const std::string& { return cut == 0 ? pin_layer : L[cut - 1].name; };
    // LEF58_MAXSPACING: whether no other cut of the layer lies within the distance of the via's cut. Only layers whose
    // one via is of a class under the rule are looked at (Tech_cut::lonely).
    const auto alone = [&](int k, int x, int y) {
      const auto& c = CL[k];
      const int xl = x - c.hx, xh = x + c.hx, yl = y - c.hy, yh = y + c.hy;
      const int64_t r = c.lonely;
      for (int bx = int((xl - r) / bucket); bx <= int((xh + r) / bucket); ++bx) {
        for (int by = int((yl - r) / bucket); by <= int((yh + r) / bucket); ++by) {
          const auto it = c.buckets.find(bkey(bx, by));
          if (it == c.buckets.end()) {
            continue;
          }
          for (const auto& o : it->second) {
            if (o.xl == xl && o.yl == yl && o.xh == xh && o.yh == yh) {
              continue;
            }
            const int64_t dx = std::max({0, o.xl - xh, xl - o.xh});
            const int64_t dy = std::max({0, o.yl - yh, yl - o.yh});
            if (dx * dx + dy * dy <= r * r) {
              return false;
            }
          }
        }
      }
      return true;
    };
    for (size_t i = 0; i < nets.size(); ++i) {
      if (!nets[i].routed) {
        continue;
      }
      auto all_vias = nets[i].vias;
      all_vias.insert(all_vias.end(), resv[i].begin(), resv[i].end());
      for (const auto& v : all_vias) {
        if (emit_route(i)) {
          auto& o = wires[i];
          o += o.empty() ? "\n      + ROUTED " : "\n      NEW ";
          o += lower(v.cl) + " ( " + std::to_string(v.x) + " " + std::to_string(v.y) + " ) " + CL[v.cl].via;
        }
        ++stat["vias_" + CL[v.cl].name];
        if (CL[v.cl].lonely > 0 && alone(v.cl, v.x, v.y)) {
          ++stat["vias_alone_" + CL[v.cl].name];
        }
        // WARNING: a non-zero count is a violation of a LEF58_ENCLOSURE PARALLEL statement in the written layout.
        // The search and every wire placement keep the window beside such a via empty; metal that reaches the
        // tracks another way (adopted or fixed wires) is not held back, and this count is what tells.
        if (CL[v.cl].keeps_neighbours_away()) {
          stat["vias_beside_wire_" + CL[v.cl].name] += !via_keep_clear(v.cl, v.x, v.y);
        }
        // WARNING: a non-zero count is a violation of the inter-layer cut spacing of this cut layer in the written
        // layout: a via too near a via of the cut layer below. cut_ok() refuses such a via against the cuts that
        // are placed; two vias a pin escape places together are not checked against each other there.
        if (!CL[v.cl].below.empty()) {
          stat["vias_near_lower_cut_" + CL[v.cl].name] += !cross_cuts_clear(v.cl, v.x, v.y, int(i), true);
        }
      }
    }
    // Read records in the same order as the DEF reader callbacks. Preserve names, comments,
    // properties and unsupported sections verbatim. Only replace the three moved pose fields
    // and insert wires before their record terminator.
    enum class Section { other, components, net_list };
    Section section = Section::other;
    size_t cursor = 0, component = 0, net = 0;
    auto next = [&]() -> std::string_view {
      while (cursor < src.size()) {
        if (src[cursor] == '#') {
          cursor = std::min(src.size(), src.find('\n', cursor));
        } else if (std::isspace(static_cast<unsigned char>(src[cursor]))) {
          ++cursor;
        } else {
          break;
        }
      }
      const size_t first = cursor;
      if (cursor == src.size()) {
        return {};
      }
      const char lead = src[cursor++];
      if (lead == '"') {
        while (cursor < src.size()) {
          const char c = src[cursor++];
          if (c == '"') {
            break;
          }
          if (c == '\\' && cursor < src.size()) {
            ++cursor;
          }
        }
      } else if (lead != ';') {
        if (lead == '\\' && cursor < src.size()) {
          ++cursor;
        }
        while (cursor < src.size() && !std::isspace(static_cast<unsigned char>(src[cursor])) && src[cursor] != ';') {
          if (src[cursor++] == '\\' && cursor < src.size()) {
            ++cursor;
          }
        }
      }
      return std::string_view(src).substr(first, cursor - first);
    };
    // Validate the complete input before opening the destination, including when both paths match.
    // Fixed records stay in src. Routed wire strings move into the edits and are written only once.
    struct Edit {
      size_t offset, length;
      std::string value;
    };
    std::vector<Edit> edits;
    const auto replace
        = [&](std::string_view field, std::string value) { edits.push_back({static_cast<size_t>(field.data() - src.data()), field.size(), std::move(value)}); };
    bool grid_needed = fp.gcell_grid.empty();
    for (auto token = next(); !token.empty(); token = next()) {
      if (section == Section::other) {
        if (token == "NETS" || token == "COMPONENTS") {
          const auto start = cursor;
          const auto count = next();
          if (!count.empty() && count.find_first_not_of("0123456789") == std::string_view::npos && next() == ";") {
            section = token == "NETS" ? Section::net_list : Section::components;
            if (grid_needed) {
              replace(token, "GCELLGRID X 0 DO " + std::to_string(int(fp.die.xh) / (10 * site) + 1) + " STEP " + std::to_string(10 * site)
                                 + " ;\nGCELLGRID Y 0 DO " + std::to_string(int(fp.die.yh) / (10 * site) + 1) + " STEP " + std::to_string(10 * site) + " ;\n"
                                 + std::string(token));
              grid_needed = false;
            }
          } else {
            cursor = start;
          }
        }
      } else if (token == "END") {
        next();  // section name
        section = Section::other;
      } else if (token == "-") {
        const bool is_cell = section == Section::components;
        const bool moved = is_cell && def_place.at(component) != fp.components.at(component).place;
        bool wrote_pose = false;
        for (token = next(); !token.empty() && token != ";"; token = next()) {
          if (moved && token == "+" && next() == "PLACED") {
            const auto& pose = fp.components[component].place;
            if (next() != "(") {
              throw std::runtime_error("missing placement coordinates");
            }
            replace(next(), std::to_string(pose.x));
            replace(next(), std::to_string(pose.y));
            if (next() != ")") {
              throw std::runtime_error("missing placement orientation");
            }
            replace(next(), ph::orientation_name(pose.orientation));
            wrote_pose = true;
          }
        }
        if (token.empty() || (moved && !wrote_pose)) {
          throw std::runtime_error("incomplete DEF output record");
        }
        if (is_cell) {
          stat["cells_repositioned"] += moved;
          ++component;
        } else {
          auto& wire = wires.at(net++);
          if (!wire.empty()) {
            wire += " ;";
            replace(token, std::move(wire));
          }
        }
      }
    }
    if (net != nets.size() || component != fp.components.size() - gap_width.size()) {
      throw std::runtime_error("DEF output record count differs from parsed floorplan");
    }
    written.reset();
    std::ofstream out_file(output_path);
    out_file.exceptions(std::ios::failbit | std::ios::badbit);
    if (keep_written) {  // the same bytes, kept for the reads of the file that follow
      size_t size = src.size();
      for (const auto& edit : edits) {
        size += edit.value.size();
        size -= edit.length;
      }
      std::string text;
      text.reserve(size);
      size_t copied = 0;
      for (auto& edit : edits) {  // each wire string is freed once copied: the wires are not held twice
        text.append(src, copied, edit.offset - copied);
        text += edit.value;
        std::string().swap(edit.value);
        copied = edit.offset + edit.length;
      }
      text.append(src, copied);
      out_file << text;
      out_file.close();
      written = std::make_shared<const std::string>(std::move(text));
      written_path = output_path;
      return;
    }
    size_t copied = 0;
    for (const auto& edit : edits) {
      out_file.write(src.data() + copied, edit.offset - copied);
      out_file << edit.value;
      copied = edit.offset + edit.length;
    }
    out_file << std::string_view(src).substr(copied);
    out_file.close();
  }
};
void parse_options(Settings& opt, const std::vector<std::string>& args, std::vector<std::string>& pos) {
  static const std::map<std::string_view, bool Settings::*> flags{
      {    "--access-patterns",     &Settings::access_patterns},
      {              "--adopt",               &Settings::adopt},
      {              "--agent",               &Settings::agent},
      {          "--align-two",           &Settings::align_two},
      {        "--clock-stage",         &Settings::clock_stage},
      {"--clock-trunk-spacing", &Settings::clock_trunk_spacing},
      {      "--complex-first",       &Settings::complex_first},
      {       "--gcell-repair",        &Settings::gcell_repair},
      {         "--gcell-bind",          &Settings::gcell_bind},
      {"--gcell-bind-overflow", &Settings::gcell_bind_overflow},
      {         "--guide-heur",          &Settings::guide_heur},
      {      "--legalize-only",       &Settings::legalize_only},
      {    "--negotiate-final",     &Settings::negotiate_final},
      {  "--port-access-retry",   &Settings::port_access_retry},
      {      "--partial-ripup",       &Settings::partial_ripup},
      {           "--prelegal",            &Settings::prelegal},
      {      "--recovery-only",       &Settings::recovery_only},
      {            "--reserve",             &Settings::reserve},
      {"--retry-failed-branch", &Settings::retry_failed_branch},
      {      "--search-closed",       &Settings::search_closed},
      {       "--short-search",        &Settings::short_search},
      {          "--tile-move",           &Settings::tile_move},
      {    "--upper-wide-pads",     &Settings::upper_wide_pads},
      {             "--verify",              &Settings::verify},
      {      "--repair-access",       &Settings::repair_access},
      {                   "-v",             &Settings::verbose},
  };
  static const std::map<std::string_view, std::string Settings::*> strings{
      {         "--anim",          &Settings::anim},
      {     "--layers",       &Settings::layers},
      {"--wire-rc", &Settings::wire_rc_file},
      {"--liberty", &Settings::rc_liberty},
      {   "--clock-nets",    &Settings::clock_nets},
      {     "--diagnose",      &Settings::diagnose},
      {   "--frame-step",    &Settings::frame_step},
      { "--chunk-region",  &Settings::chunk_region},
      {  "--gcell-hints",   &Settings::gcell_hints},
      { "--gcell-report",  &Settings::gcell_report},
      {         "--only",          &Settings::only},
      {        "--order",         &Settings::order},
      {       "--report",        &Settings::report},
      {"--reserve-cells", &Settings::reserve_cells},
      {       "--timing",        &Settings::timing},
      {        "--trace",         &Settings::trace},
  };
  static const std::map<std::string_view, int Settings::*> integers{
      {                        "--chain",                         &Settings::chain},
      {               "--corridor-tiles",                &Settings::corridor_tiles},
      {               "--corridor-width",                &Settings::corridor_width},
      {           "--detour-waive-after",            &Settings::detour_waive_after},
      {                      "--elastic",                       &Settings::elastic},
      {                "--elastic-moves",                 &Settings::elastic_moves},
      {                      "--explain",                       &Settings::explain},
      {                 "--final-passes",                  &Settings::final_passes},
      {                   "--flop-reach",                    &Settings::flop_reach},
      {            "--gcell-cell-margin",             &Settings::gcell_cell_margin},
      {                 "--gcell-margin",                  &Settings::gcell_margin},
      {                   "--hard-first",                    &Settings::hard_first},
      {             "--hopeless-repeats",              &Settings::hopeless_repeats},
      {                        "--joint",                         &Settings::joint},
      {                  "--joint-reach",                   &Settings::joint_reach},
      {                  "--joint-retry",                   &Settings::joint_retry},
      {                   "--joint-rows",                    &Settings::joint_rows},
      {                    "--keep-best",                     &Settings::keep_best},
      {                   "--keep-every",                    &Settings::keep_every},
      {                "--keep-patience",                 &Settings::keep_patience},
      {                       "--ladder",                        &Settings::ladder},
      {                "--leftover-tube",                 &Settings::leftover_tube},
      {                        "--limit",                         &Settings::limit},
      {                       "--margin",                        &Settings::margin},
      {                    "--negotiate",                     &Settings::negotiate},
      {                     "--pin-tile",                      &Settings::pin_tile},
      {                     "--plan-bin",                      &Settings::plan_bin},
      {                   "--plan-order",                    &Settings::plan_order},
      {                 "--pocket-limit",                  &Settings::pocket_limit},
      {                   "--pocket-rip",                    &Settings::pocket_rip},
      {             "--post-atomic-stop",              &Settings::post_atomic_stop},
      {        "--post-atomic-terminals",         &Settings::post_atomic_terminals},
      {                "--recover-calls",                 &Settings::recover_calls},
      {"--recover-expansion-after-retry", &Settings::recover_expansion_after_retry},
      {                "--recover-moves",                 &Settings::recover_moves},
      {              "--recover-victims",               &Settings::recover_victims},
      {         "--retry-branch-history",          &Settings::retry_branch_history},
      {                 "--retry-passes",                  &Settings::retry_passes},
      {                    "--rip-width",                     &Settings::rip_width},
      {                        "--ripup",                         &Settings::ripup},
      {                    "--sat-cands",                     &Settings::sat_cands},
      {                    "--sat-group",                     &Settings::sat_group},
      {                   "--sat-repair",                    &Settings::sat_repair},
      {                   "--sat-window",                    &Settings::sat_window},
      {             "--shared-pin-first",              &Settings::shared_pin_first},
      {                        "--shift",                         &Settings::shift},
      {                    "--shift-cap",                     &Settings::shift_cap},
      {                  "--shift-reach",                   &Settings::shift_reach},
      {              "--space-min-layer",               &Settings::space_min_layer},
      {                "--space-min-len",                 &Settings::space_min_len},
      {                "--spread-rounds",                 &Settings::spread_rounds},
      {                      "--steiner",                       &Settings::steiner},
      {             "--steiner-max-pins",              &Settings::steiner_max_pins},
      {          "--steiner-min-pitches",           &Settings::steiner_min_pitches},
      {                    "--txn-calls",                     &Settings::txn_calls},
      {                "--upfront-upper",                 &Settings::upfront_upper},
      {                "--verify-repair",                 &Settings::verify_repair},
      {                   "--via-reduce",                    &Settings::via_reduce},
      {          "--via-reduce-max-pins",           &Settings::via_reduce_max_pins},
      {                 "--victim-calls",                  &Settings::victim_calls},
      {                     "--wide-rip",                      &Settings::wide_rip},
  };
  static const std::map<std::string_view, double Settings::*> numbers{
      {            "--align-angle",             &Settings::align_angle},
      {            "--align-reach",          &Settings::align_reach_um},
      {            "--align-short",          &Settings::align_short_um},
      {            "--anchor-frac",             &Settings::anchor_frac},
      {      "--budget-retry-mult",       &Settings::budget_retry_mult},
      {              "--cell-cost",               &Settings::cell_cost},
      {   "--clock-trunk-discount",    &Settings::clock_trunk_discount},
      {          "--corridor-cong",           &Settings::corridor_cong},
      {              "--crit-frac",               &Settings::crit_frac},
      {             "--detour-max",              &Settings::detour_max},
      {        "--detour-slack-ps",         &Settings::detour_slack_ps},
      {              "--fill-cost",               &Settings::fill_cost},
      {             "--first-frac",              &Settings::first_frac},
      {                "--hi-cost",                 &Settings::hi_cost},
      {              "--hist-cost",               &Settings::hist_cost},
      {                "--hweight",                 &Settings::hweight},
      {           "--joint-access",            &Settings::joint_access},
      {            "--joint-align",             &Settings::joint_align},
      {             "--joint-crit",              &Settings::joint_crit},
      {             "--joint-room",              &Settings::joint_room},
      {             "--joint-this",              &Settings::joint_this},
      {               "--joint-wl",                &Settings::joint_wl},
      {              "--long-frac",               &Settings::long_frac},
      {              "--neg-cross",               &Settings::neg_cross},
      {               "--pd-alpha",                &Settings::pd_alpha},
      {               "--pin-cost",                &Settings::pin_cost},
      {          "--pin-footprint-per-site",           &Settings::pin_footprint_per_site},
      {              "--pin-guard",               &Settings::pin_guard},
      {        "--pin-guard-power",         &Settings::pin_guard_power},
      {         "--pin-guard-span-tracks",          &Settings::pin_guard_span_tracks},
      {         "--recover-expand",          &Settings::recover_expand},
      {"--recover-expansion-ratio", &Settings::recover_expansion_ratio},
      {          "--recover-total",           &Settings::recover_total},
      {           "--repair-floor",            &Settings::repair_floor},
      {         "--repair-retries",          &Settings::repair_retries},
      {             "--retry-frac",              &Settings::retry_frac},
      {               "--sat-left",                &Settings::sat_left},
      {             "--space-frac",              &Settings::space_frac},
      {                 "--spread",                  &Settings::spread},
      {              "--stop-frac",               &Settings::stop_frac},
      {               "--via-cost",                &Settings::via_cost},
      {        "--via-reduce-cost",         &Settings::via_reduce_cost},
      {    "--via-reduce-min-vias",     &Settings::via_reduce_min_vias},
      {    "--via-reduce-slack-ps",     &Settings::via_reduce_slack_ps},
      {        "--via-reduce-wire",         &Settings::via_reduce_wire},
      {        "--via-reduce-work",         &Settings::via_reduce_work},
  };
  for (size_t i = 0; i < args.size(); ++i) {
    const auto& a = args[i];
    const auto next = [&] {
      if (i + 1 >= args.size()) {
        throw std::runtime_error("missing value for " + a);
      }
      return args[++i];
    };
    if (const auto it = flags.find(a); it != flags.end()) {
      opt.*it->second = true;
    } else if (const auto str_it = strings.find(a); str_it != strings.end()) {
      opt.*str_it->second = next();
    } else if (const auto int_it = integers.find(a); int_it != integers.end()) {
      opt.*int_it->second = std::stoi(next());
    } else if (const auto num_it = numbers.find(a); num_it != numbers.end()) {
      opt.*num_it->second = std::stod(next());
    } else if (a == "--trunk-min-rows") {
      size_t used = 0;
      const auto value = next();
      opt.trunk_min_rows = std::stoi(value, &used);
      if (used != value.size() || opt.trunk_min_rows < 1) {
        throw std::invalid_argument("--trunk-min-rows requires a positive integer");
      }
    } else if (a == "--m2-cost") {
      opt.m2_cost = std::stod(next());
      opt.layer_costs_given = true;
    } else if (a == "--m3-cost") {
      opt.m3_cost = std::stod(next());
      opt.layer_costs_given = true;
    } else if (a == "--abacus") {
      opt.abacus = std::stoi(next()) != 0;
    } else if (a == "--macro-halo") {
      const auto v = next();
      const auto comma = v.find(',');
      if (comma == std::string::npos) {
        throw std::invalid_argument("--macro-halo takes X,Y in DBU: " + v);
      }
      opt.macro_halo_x = std::stoi(v.substr(0, comma));
      opt.macro_halo_y = std::stoi(v.substr(comma + 1));
      if (opt.macro_halo_x < 0 || opt.macro_halo_y < 0) {
        throw std::invalid_argument("--macro-halo must not be negative: " + v);
      }
    } else if (a == "--atomic") {
      opt.atomic = std::stoi(next()) != 0;
    } else if (a == "--seed") {
      opt.seed = static_cast<uint32_t>(std::stoul(next()));
    } else if (a == "--budget") {
      opt.max_expand = std::stoll(next());
    } else if (a == "--aim-tree") {
      opt.aim_link = false;
    } else if (a == "--verify-report") {
      opt.verify = true;
      opt.verify_report = next();
    } else if (a == "--work-limit") {
      const auto v = next();
      size_t used = 0;
      opt.work_limit = std::stoll(v, &used);
      if (used != v.size() || opt.work_limit < 0) {
        throw std::invalid_argument("--work-limit takes a nonnegative count of search expansions: " + v);
      }
    } else if (a == "--watchdog-s") {
      const auto v = next();
      opt.watchdog_s = std::stod(v);
      if (!std::isfinite(opt.watchdog_s) || opt.watchdog_s < 0) {
        throw std::invalid_argument("--watchdog-s takes nonnegative wall seconds: " + v);
      }
    } else if (a == "--time-limit") {
      throw std::invalid_argument(
          "--time-limit was retired (owner rule 2026-12-02: no routed result may depend on time): use --work-limit "
          "EXPANSIONS for a deterministic cap (2,000,000 expansions per old CPU second) or --watchdog-s S for a "
          "livelock guard that fails the run");
    } else if (a.starts_with("--")) {
      throw std::runtime_error("unknown rf_route option: " + a);
    } else {
      pos.push_back(a);
    }
  }
}

// Each worker can keep a net when all of its emitted conductors and their spacing fit inside its region.
// The adjacent worker can have any legal wire width or via, so use the layer's conservative spacing bound.
class Chunk_boundary {
  const ph::Technology& tech;
  const ph::Floorplan& frame;
  std::vector<ph::Rect> region;
  std::map<std::string, int64_t> margins;

public:
  Chunk_boundary(const ph::Technology& t, const ph::Floorplan& f, std::vector<ph::Rect> boxes) : tech(t), frame(f), region(std::move(boxes)) {
    const ph::Signal_metal_rules rules(tech, frame);
    for (const auto& name : tech.routing_layers) {
      if (auto spacing = rules.clearance(name)) {
        margins.emplace(name, *spacing);
      }
    }
    for (const auto& [name, cut] : tech.cut_layers) {
      try {
        margins.emplace(name, std::max(ph::signal_cut_spacing(cut, frame.dbu), ph::interlayer_cut_spacing_bound(cut, frame.dbu)));
      } catch (const std::invalid_argument&) {
        // No proven bound for this cut. Nets using it go to the coordinator.
      }
    }
  }

  bool contains(const ph::Net& net) const {
    std::map<std::string, int64_t> extra_spacing;
    if (!frame.snapshot_ndr.spacing.empty()) {
      const auto add_rule = [&](const std::string& name) {
        if (auto rule = frame.snapshot_ndr.spacing.find(name); rule != frame.snapshot_ndr.spacing.end()) {
          for (const auto& [layer, distance] : rule->second.layers) {
            auto& bound = extra_spacing[layer];
            bound = std::max(bound, distance);
          }
        }
      };
      if (const auto it = frame.snapshot_ndr.net_rules.find(net.name.str()); it != frame.snapshot_ndr.net_rules.end()) {
        add_rule(it->second);
      }
      for (const auto& wire : net.wires) {
        for (const auto& path : wire.paths) {
          if (!path.taper_rule.empty()) {
            add_rule(path.taper_rule);
          }
        }
      }
    }
    bool inside = true, has_shape = false;
    ph::visit_route_geometry(tech, frame, net, [&](const ph::Shape& shape) {
      if (!inside) {
        return;
      }
      has_shape = true;
      const auto margin = margins.find(shape.layer);
      if (margin == margins.end()) {
        inside = false;
        return;
      }
      // Even with zero spacing, two different nets must not touch on the shared boundary.
      auto spacing = std::max<int64_t>(1, margin->second);
      if (const auto it = extra_spacing.find(shape.layer); it != extra_spacing.end()) {
        spacing = std::max(spacing, it->second);
      }
      const auto bounds = shape.rect.expanded(spacing);
      inside = region.size() == 1 ? region.front().contains(bounds) : ph::rect_union_covers(bounds, region);
    });
    return has_shape && inside;
  }
};

std::vector<bool> contained_routes(const Router& router, const std::string& def) {
  std::ifstream file(router.opt.chunk_region);
  std::vector<ph::Rect> boxes;
  for (std::string line; std::getline(file, line);) {
    std::istringstream coords(line);
    ph::Rect box;
    if (!(coords >> box.xl >> box.yl >> box.xh >> box.yh) || !(coords >> std::ws).eof() || !ph::integral_dbu(box) || box.empty()) {
      throw std::invalid_argument("invalid chunk region rectangle: " + line);
    }
    boxes.push_back(box);
  }
  if (!file.eof() || boxes.empty()) {
    throw std::invalid_argument("cannot read chunk region rectangles from " + router.opt.chunk_region);
  }
  auto read = router.kept_parse(def);
  if (!read) {
    read = std::make_shared<ph::Floorplan>(router.read_delivered(def, false));
  }
  const ph::Floorplan& frame = *read;
  const Chunk_boundary boundary(router.tech, frame, std::move(boxes));
  // The written DEF is expected to list the router's nets in order. Match by name so a reordered writer cannot shift them.
  std::unordered_map<std::string_view, size_t> written;
  written.reserve(frame.nets.size());
  for (size_t i = 0; i < frame.nets.size(); ++i) {
    written.emplace(frame.nets[i].name.str(), i);
  }
  std::vector<bool> kept(router.nets.size());
  for (size_t i = 0; i < kept.size(); ++i) {
    if (!router.nets[i].routed) {
      continue;
    }
    const auto it = written.find(router.nets[i].name);
    kept[i] = it != written.end() && boundary.contains(frame.nets[it->second]);
  }
  return kept;
}

// The net names a verify finding lists. An open finding adds the connectivity check's explanation after its name.
static std::string_view finding_net_names(const livehd::routing::Verify_finding& f) { return std::string_view(f.nets).substr(0, f.nets.find(" (")); }

// Post-route passes edit the same indexed nets. A different net newly routed cannot pay for losing a
// connection. Also check the written DEF: an open wire can still have its internal routed bit set.
bool preserves_connections(const Router& before, const Router& after) {
  if (before.nets.size() != after.nets.size()) {
    return false;
  }
  for (size_t i = 0; i < before.nets.size(); ++i) {
    const auto& n = before.nets[i];
    if (n.name != after.nets[i].name || (!n.skip && n.routed && !after.nets[i].routed)) {
      return false;
    }
    if (after.opt.adopt && (!before.opt.adopt || n.routed_by == rb_adopted) && !n.skip && n.clock && n.routed && after.nets[i].routed_by != rb_adopted) {
      return false;
    }
  }
  const auto opens = [](const Router& r) {
    std::set<std::string_view> names;
    for (const auto& f : r.verify_found) {
      if (f.kind == "open" || f.kind == "no-wires") {
        names.insert(finding_net_names(f));
      }
    }
    return names;
  };
  const auto old = opens(before);
  const auto now = opens(after);
  return std::includes(old.begin(), old.end(), now.begin(), now.end());
}

std::set<int> verified_repair_nets(const Router& r) {
  std::unordered_map<std::string, int> index;
  for (size_t i = 0; i < r.nets.size(); ++i) {
    index.emplace(r.nets[i].name, int(i));
  }
  std::set<int> victims;
  for (const auto& f : r.verify_found) {
    if (f.layer.empty() && f.kind != "open") {
      continue;
    }
    std::istringstream names{std::string(finding_net_names(f))};
    for (std::string name; names >> name;) {
      if (const auto it = index.find(name); it != index.end()) {
        const auto& n = r.nets[size_t(it->second)];
        if (n.routed && !n.skip && !n.clock && !n.held && n.routed_by != rb_adopted) {
          victims.insert(it->second);
        }
      }
    }
  }
  return victims;
}

// There is nothing to rip on an unwired net. Once a guided route has stalled with
// just a few such signals, the recovery router can search outside the guide on
// the settled placement. Leave partial designs and pin-window handoffs alone.
int64_t unwired_repair_budget(const Router& r, bool continuing = false) {
  const auto& opt = r.opt;
  if (r.verify_found.empty() || !opt.partial_ripup || !opt.gcell_bind || !r.hints || (!continuing && (opt.recovery_only || opt.adopt)) || opt.final_passes <= 0
      || opt.clock_stage || opt.legalize_only || opt.post_atomic_terminals > 0 || !opt.only.empty() || opt.limit >= 0 || r.stop_hit || !opt.chunk_region.empty()
      || !std::ranges::all_of(r.verify_found, [](const auto& f) { return f.kind == "no-wires"; })) {
    return 0;
  }
  size_t missing = 0;
  for (const auto& n : r.nets) {
    if (n.skip || n.held || n.routed) {
      continue;
    }
    if (!n.selected || n.clock || n.hopeless || n.calls == 0) {
      return 0;
    }
    ++missing;
  }
  // Use the same small residual as the final window searches.
  if (missing != r.verify_found.size() || double(missing) > std::max(50.0, opt.sat_left * double(r.routed_selected + missing))) {
    return 0;
  }
  const auto left = opt.work_limit > 0 ? opt.work_limit - (r.expansions - r.run_e0) : INT64_MAX;
  return std::max<int64_t>(0, std::min(left, r.recovery_left));
}

// Start recovery at the delivered sites with the actual wires as obstacles.
// Reusing the earlier search state also reuses its exhausted transactions,
// pin reservations and movement origins from before legalization.
void recover_unwired(Router& r, const Router& before, const livehd::routing::Frame& frame, int64_t budget, std::optional<double> retry_weight = {}) {
  r.opt = before.opt;
  // These options are already in the delivered frame's database units.
  r.tunings_scaled = before.tunings_scaled;
  r.opt.adopt = true;
  r.opt.recovery_only = true;
  r.opt.prelegal = false;
  r.opt.flop_reach = 0;
  // The weighted, guided search already failed on these connections.
  // Start off the guide with the unweighted cost bound. After a gain,
  // the remaining signals see new obstacles. Retry at the requested weight.
  if (r.opt.short_search) {
    r.opt.hweight = retry_weight.value_or(std::min(r.opt.hweight, 1.0));
  }
  r.opt.gcell_report.clear();  // keep the original route-first feedback
  r.opt.work_limit = budget == INT64_MAX ? 0 : budget;
  r.keep_written = before.keep_written;
  r.keep_parse = before.keep_parse;
  r.hints = before.hints;
  r.pin_slack = frame.pin_slack;
  r.drives = before.drives;
  r.pin_ff = before.pin_ff;
  r.kept_stubs = before.kept_stubs;
  {
    // Recovery rewrites the adopted wires through the placement DEF
    // writer. Read its placement blockages as editable rectangles. The
    // read-only snapshot representation cannot be written back.
    const bool placement = !before.fp.blockages.empty() || std::ranges::any_of(before.fp.snapshot_blockages, [](const auto& b) { return b.placement; });
    const auto placed = before.read_delivered(frame.output_def, placement);
    r.setup(frame.lefs, frame.output_def, &placed, nullptr, &before);
  }
  r.run();
  r.write_def(frame.output_def, frame.output_def);
  r.verify(frame.output_def);
  r.stat["vrepair_unwired_expansions"] = r.expansions;
  for (const auto& f : r.verify_found) {
    ++r.stat["vrepair_unwired_" + f.kind];
  }
  // A fresh search has a local expansion counter. Carry the original
  // limits and charge this round before considering any further work.
  r.recovery_left = budget == INT64_MAX ? budget : std::max<int64_t>(0, budget - r.expansions);
  r.opt.work_limit = before.opt.work_limit;
  r.run_e0 = before.run_e0;
  r.expansions += before.expansions;
  // Preserve the work of the main route and report quality from the new DEF.
  for (const auto& [key, value] : before.stat) {
    if (key == "vrepair_unwired_expansions") {
      r.stat[key] += value;
    } else if (!key.starts_with("vrepair_unwired_") && !key.starts_with("verify_") && !key.starts_with("wl_") && !key.starts_with("vias_")
               && !key.starts_with("ledger_") && key != "nets_routed" && key != "nets_failed") {
      r.stat[key] = value;
    }
  }
}

void run(Router& r, const livehd::routing::Frame& frame, const std::string& report, bool agent, std::ostream& summary, ph::Floorplan* routed_frame) {
  if (!r.opt.chunk_region.empty() && report.empty()) {
    throw std::invalid_argument("--chunk-region requires --report");
  }
  for (double fraction : {r.opt.anchor_frac, r.opt.crit_frac, r.opt.space_frac, r.opt.long_frac, r.opt.pd_alpha, r.opt.clock_trunk_discount}) {
    if (!(fraction >= 0 && fraction <= 1)) {
      throw std::runtime_error("routing fractions and pd-alpha must be between 0 and 1");
    }
  }
  if (r.opt.spread_rounds < 0) {
    throw std::invalid_argument("spread-rounds must be nonnegative");
  }
  if (r.opt.pin_tile < 1) {
    throw std::runtime_error("pin-tile must be at least one pin");
  }
  for (double cost : {r.opt.m2_cost, r.opt.m3_cost, r.opt.hi_cost, r.opt.via_cost, r.opt.hweight, r.opt.pin_cost, r.opt.cell_cost, r.opt.pin_footprint_per_site,
                      r.opt.spread, r.opt.via_reduce_cost, r.opt.via_reduce_wire, r.opt.via_reduce_min_vias, r.opt.via_reduce_work,
                      r.opt.fill_cost}) {
    if (!std::isfinite(cost) || cost < 0) {
      throw std::runtime_error("routing costs and heuristic weight must be finite and nonnegative");
    }
  }
  const double t0 = now_s(), c0 = cpu_s();
  // The delivered text stays in memory for the reads of it below and route_frame's hand-off; the parse of it is kept
  // for those that can take it.
  r.keep_written = r.keep_written || r.opt.verify || routed_frame || !r.opt.chunk_region.empty();
  r.keep_parse = r.keep_parse || routed_frame || !r.opt.chunk_region.empty();
  r.pin_slack = frame.pin_slack;
  for (const auto& drive : frame.drives) {
    r.drives[{drive.macro, drive.pin}] = drive.ohm;
  }
  r.pin_ff = frame.pin_ff;
  for (const auto& stub : frame.edge_stubs) {
    r.kept_stubs[{stub.pin, stub.layer, int(stub.across), int(stub.pin_lo)}] = {int(stub.lo), int(stub.hi)};
  }
  r.setup(frame.lefs, frame.input_def, frame.floorplan.get());
  const double t1 = now_s(), c1 = cpu_s();
  r.run();
  if (!frame.coupling_neighbors.empty()) {
    r.separate_neighbors(frame.coupling_neighbors);
  }
  if (!r.opt.diagnose.empty()) {
    r.diagnose_all(r.opt.diagnose);
  }
  double route_wall = now_s() - t1, route_cpu = cpu_s() - c1;
  if (agent) {
    const auto status = [&] {
      int routed = 0, pending = 0, deferred = 0;
      std::ostringstream failures;
      std::vector<const Net*> attempted, unattempted;
      for (const auto& n : r.nets) {
        if (n.skip) {
          continue;
        }
        if (n.routed) {
          ++routed;
          continue;
        }
        ++pending;
        const bool waiting = n.calls == 0 && n.fail_why == "work_limit";
        deferred += waiting;
        auto& group = waiting ? unattempted : attempted;
        if (group.size() < 20) {
          group.push_back(&n);
        }
      }
      attempted.insert(attempted.end(), unattempted.begin(), unattempted.end());
      for (size_t i = 0; i < std::min(size_t{20}, attempted.size()); ++i) {
        const auto& n = *attempted[i];
        if (i) {
          failures << ',';
        }
        failures << "{\"net\":" << std::quoted(n.name) << ",\"reason\":" << std::quoted(n.fail_why);
        if (n.fail_pin >= 0) {
          const auto& pin = n.pins[n.fail_pin];
          failures << ",\"pin\":" << std::quoted(pin.name) << ",\"x\":" << pin.cx << ",\"y\":" << pin.cy;
        }
        failures << '}';
      }
      std::cout << "{\"routed\":" << routed << ",\"pending\":" << pending << ",\"deferred\":" << deferred << ",\"failures\":[" << failures.str() << "]}"
                << std::endl;
    };
    status();
    for (std::string line; std::getline(std::cin, line);) {
      std::istringstream cmd(line);
      std::string op, extra;
      cmd >> op;
      if (op == "finish" && !(cmd >> extra)) {
        break;
      }
      if (op == "release") {
        std::string name;
        cmd >> name;
        auto it = std::find_if(r.nets.begin(), r.nets.end(), [&](const Net& n) { return n.name == name && n.routed; });
        if (it == r.nets.end() || (cmd >> extra)) {
          std::cout << "{\"error\":\"expected a routed, mutable net\"}" << std::endl;
          continue;
        }
        r.rip(int(it - r.nets.begin()));
      } else if (op == "retry") {
        // The fourth field is spelled work=N (search expansions of this run, 0: none): the retired form was CPU seconds,
        // and a bare number must not be read as the new count by an old client.
        int64_t budget = 0, work = -1;
        int passes = 0, ripup = 0;
        std::string work_field;
        if ((cmd >> budget >> passes >> ripup >> work_field) && !(cmd >> extra) && work_field.starts_with("work=")) {
          try {
            size_t used = 0;
            work = std::stoll(work_field.substr(5), &used);
            work = used + 5 == work_field.size() ? work : -1;
          } catch (const std::exception&) {
            work = -1;
          }
        }
        if (work < 0 || budget <= 0 || budget > INT32_MAX || passes < 0 || passes > 100 || ripup < 0 || ripup > 100) {
          std::cout << "{\"error\":\"expected retry expansions passes ripups work=EXPANSIONS\"}" << std::endl;
          continue;
        }
        r.opt.max_expand = budget;
        r.opt.final_passes = passes;
        r.opt.ripup = ripup;
        r.opt.work_limit = work;
        for (auto& n : r.nets) {
          n.rips = 0;
        }
        const double before = now_s(), cpu_before = cpu_s();
        r.run(true);
        route_wall += now_s() - before;
        route_cpu += cpu_s() - cpu_before;
      } else if (op != "status" || (cmd >> extra)) {
        std::cout << "{\"error\":\"expected status, release, retry or finish\"}" << std::endl;
        continue;
      }
      status();
    }
  }
  const double t2 = now_s();
  if (!r.opt.verify) {
    r.via_reduce();  // opt.via_reduce: without the verify, the routes are legal by construction
  }
  std::map<std::string, int64_t> stat_before_write;
  if (r.opt.verify && r.opt.via_reduce > 0) {
    stat_before_write = r.stat;
  }
  r.write_def(frame.input_def, frame.output_def, frame.floorplan.get());
  if (r.opt.verify) {
    r.verify(frame.output_def, r.opt.verify_repair > 0 || r.opt.via_reduce > 0 ? nullptr : routed_frame);
  }
  // opt.via_reduce with the verify: the pass runs on the verified route and is kept only when the verify's geometry
  // findings do not grow and no net is lost; otherwise the router, the DEF and the findings go back. When kept, the
  // counters of the first write and verify are replaced by those of the second.
  if (r.opt.verify && r.opt.via_reduce > 0) {
    const auto geometry = [&] { return std::count_if(r.verify_found.begin(), r.verify_found.end(), [](const auto& f) { return !f.layer.empty(); }); };
    const auto key
        = [](const livehd::routing::Verify_finding& f) { return std::format("{}|{}|{}|{}|{}|{}|{}", f.kind, f.layer, f.nets, f.xl, f.yl, f.xh, f.yh); };
    const auto before = geometry();
    std::multiset<std::string> found_before;
    for (const auto& f : r.verify_found) {
      found_before.insert(key(f));
    }
    std::unordered_map<std::string, int> index;
    for (size_t i = 0; i < r.nets.size(); ++i) {
      index.emplace(r.nets[i].name, int(i));
    }
    r.drop_parse();  // the rounds change the route: neither they nor the undo copy hold the verified text's parse
    auto keep = std::make_unique<Router>(r);
    const auto slurp = [](const std::string& path) {
      std::ifstream in(path, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    // the verified text, delivered again when the pass is undone
    const auto written = r.written && r.written_path == frame.output_def ? r.written : std::make_shared<const std::string>(slurp(frame.output_def));
    // A round whose verify finds more is tried again from the verified route with the nets it changed that a new
    // finding names left as they were; at most three rounds.
    std::vector<char> frozen(r.nets.size(), 0);
    int rounds = 0;
    int64_t frozen_nets = 0;
    bool kept = false;
    auto after = before;
    while (rounds < 3) {
      ++rounds;
      if (rounds > 1) {
        r = *keep;
      }
      r.via_reduce_frozen = frozen;
      r.via_reduce();
      auto counters = stat_before_write;  // plus what the pass changed (the write and the verify change nothing)
      for (const auto& [k, v] : r.stat) {
        const auto old = keep->stat.find(k);
        if (old == keep->stat.end() || old->second != v) {
          counters[k] += v - (old == keep->stat.end() ? 0 : old->second);
        }
      }
      r.stat = std::move(counters);
      r.write_def(frame.input_def, frame.output_def, frame.floorplan.get());
      r.verify(frame.output_def);  // route_frame reads the delivered DEF back
      after = geometry();
      kept = after <= before && preserves_connections(*keep, r);
      if (kept) {
        break;
      }
      auto unmatched = found_before;
      int64_t added = 0;
      for (const auto& f : r.verify_found) {
        if (const auto it = unmatched.find(key(f)); it != unmatched.end()) {
          unmatched.erase(it);
          continue;
        }
        std::istringstream names{std::string(finding_net_names(f))};
        for (std::string name; names >> name;) {
          const auto it = index.find(name);
          if (it != index.end() && size_t(it->second) < r.via_reduce_changed.size() && r.via_reduce_changed[it->second] && !frozen[it->second]) {
            frozen[it->second] = 1;
            ++added;
          }
        }
      }
      if (added == 0) {
        break;
      }
      frozen_nets += added;
    }
    if (!kept) {
      auto restored = std::move(keep->stat);
      for (const auto& [k, v] : r.stat) {
        if (k.starts_with("via_reduce_")) {
          restored[k] = v;
        }
      }
      r = std::move(*keep);
      r.stat = std::move(restored);
      std::ofstream(frame.output_def, std::ios::binary | std::ios::trunc) << *written;
      r.write_verify_report();
    }
    r.stat["via_reduce_rounds"] = rounds;
    r.stat["via_reduce_frozen_nets"] = frozen_nets;
    r.stat["via_reduce_findings_before"] = before;
    r.stat["via_reduce_findings_after"] = after;
    r.stat[kept ? "via_reduce_round_kept" : "via_reduce_round_undone"] = 1;
  }
  // opt.verify_repair: reroute signal nets with geometry violations or disconnected
  // wires in the delivered DEF. Require a strict improvement without adding opens
  // or increasing geometry violations. Otherwise restore the router, DEF and report. The statistics
  // are named vrepair_*: a nonzero verify_* statistic is a finding.
  std::optional<double> unwired_retry_weight;
  for (int round = 0; r.opt.verify && round < r.opt.verify_repair; ++round) {
    const auto geometry = [&] { return std::count_if(r.verify_found.begin(), r.verify_found.end(), [](const auto& f) { return !f.layer.empty(); }); };
    const auto victims = verified_repair_nets(r);
    const auto budget = (round == 0 || unwired_retry_weight) && victims.empty() && !agent ? unwired_repair_budget(r, unwired_retry_weight.has_value()) : 0;
    if (victims.empty() && !budget) {
      break;
    }
    const auto before = r.verify_found.size();
    const auto geometry_before = geometry();
    const double w0 = now_s(), c0r = cpu_s();
    r.drop_parse();  // the round changes the route: neither it nor the undo copy hold the verified text's parse
    std::unique_ptr<Router> keep;
    if (budget) {
      keep = std::make_unique<Router>(std::move(r));
      r = Router{};
      recover_unwired(r, *keep, frame, budget, unwired_retry_weight);
    } else {
      keep = std::make_unique<Router>(r);
      for (const int ni : victims) {
        r.rip(ni);
      }
      r.run(true);
      r.write_def(frame.input_def, frame.output_def, frame.floorplan.get());
      r.verify(frame.output_def);
    }
    const auto after = r.verify_found.size();
    const bool kept = after < before && geometry() <= geometry_before && preserves_connections(*keep, r);
    if (!kept) {  // back to the state, the DEF and the findings of before the round
      auto counters = std::move(keep->stat);
      for (const auto& [k, v] : r.stat) {
        if (k.starts_with("vrepair_")) {
          counters[k] = v;
        }
      }
      r = std::move(*keep);
      r.stat = std::move(counters);
      std::ofstream(frame.output_def, std::ios::binary | std::ios::trunc) << *r.written;
      r.write_verify_report();
    }
    r.stat["vrepair_rounds"] += 1;
    r.stat["vrepair_ripped"] += int64_t(victims.size());
    r.stat[kept ? "vrepair_kept" : "vrepair_undone"] += 1;
    r.stat["vrepair_findings_before_round_" + std::to_string(round)] = before;
    r.stat["vrepair_findings_after_round_" + std::to_string(round)] = after;
    r.stat["vrepair_ms"] += int64_t((now_s() - w0) * 1000);
    r.stat["vrepair_cpu_ms"] += int64_t((cpu_s() - c0r) * 1000);
    if (!kept) {
      break;
    }
    if (budget && !unwired_retry_weight) {
      unwired_retry_weight = keep->opt.hweight;
    }
  }
  const auto interiors = r.opt.chunk_region.empty() ? std::vector<bool>{} : contained_routes(r, frame.output_def);
  const double t3 = now_s();
  std::ostringstream o;
  o << "{\n  \"setup_s\": " << t1 - t0 << ", \"route_s\": " << route_wall << ", \"write_s\": " << t3 - t2 << ", \"setup_cpu_s\": " << c1 - c0
    << ", \"route_cpu_s\": " << route_cpu << ",\n  \"states\": " << r.nstates << ", \"expansions\": " << r.expansions;
  for (const auto& [k, v] : r.stat) {
    o << ",\n  \"" << k << "\": " << v;
  }
  o << "\n}\n";
  if (!report.empty()) {
    std::ofstream f(report);
    f.exceptions(std::ios::badbit | std::ios::failbit);
    f << "net\tpins\thpwl\tstatus\tfail_pin\twhy\texpansions\tcalls\tfail_x_dbu\tfail_y_dbu\trouted_by\twire_dbu\tfail_access_layers";
    f << (r.opt.chunk_region.empty() ? "\n" : "\tinside_chunk\n");
    for (size_t i = 0; i < r.nets.size(); ++i) {
      const auto& n = r.nets[i];
      if (!n.skip) {
        f << n.name << '\t' << n.pins.size() << '\t' << n.bbox_hp << '\t'
          << (n.routed   ? "routed"
              : n.failed ? "failed"
                         : "unattempted")
          << '\t' << (n.fail_pin >= 0 ? n.pins[n.fail_pin].name : "") << '\t' << n.fail_why << '\t' << n.expanded << '\t' << n.calls << '\t';
        if (n.fail_pin >= 0) {
          const auto& pin = n.pins[n.fail_pin];
          f << pin.cx << '\t' << pin.cy;
        } else {
          f << '\t';
        }
        // An empty array denotes no geometric access. A blank field carries no failed endpoint.
        f << '\t' << (n.routed && n.routed_by >= 0 && n.routed_by < rb_count ? routed_by_name[size_t(n.routed_by)] : "") << '\t' << (n.routed ? n.wire_dbu : 0)
          << '\t';
        if (!n.routed && n.fail_pin >= 0) {
          f << '[';
          const char* separator = "";
          for (const auto& layer : r.access_layers(n.pins[n.fail_pin])) {
            f << separator << std::quoted(layer);
            separator = ",";
          }
          f << ']';
        }
        if (!r.opt.chunk_region.empty()) {
          f << '\t' << interiors[i];
        }
        f << '\n';
      }
    }
    f.close();
  }
  summary << o.str();
}
}  // namespace

namespace livehd::routing {

Settings parse_settings(const std::vector<std::string>& args) {
  Settings settings;
  std::vector<std::string> positional;
  parse_options(settings, args, positional);
  if (!positional.empty()) {
    throw std::invalid_argument("unexpected routing argument: " + positional.front());
  }
  return settings;
}

std::set<std::string> resolve_clock_list(const ph::Floorplan& frame, const std::string& file) {
  std::set<std::string> clocks;
  if (file.empty()) {
    return clocks;
  }
  std::ifstream input(file);
  if (!input) {
    throw std::runtime_error("cannot open clock-net list: " + file);
  }
  std::set<std::string> names;
  for (std::string name; input >> name;) {
    names.insert(name);
  }
  for (const auto& net : frame.nets) {
    if (names.empty()) {
      break;
    }
    bool named = names.erase(net.name.str()) > 0;
    for (const auto& pin : net.connections) {
      named |= names.erase(pin.instance == "PIN" ? pin.pin.str() : pin.instance.str() + "/" + pin.pin.str()) > 0;
    }
    if (named) {
      clocks.insert(net.name.str());
    }
  }
  if (!names.empty()) {
    throw std::runtime_error("clock-net list names a net or endpoint absent from the DEF: " + *names.begin());
  }
  return clocks;
}

static void collect_blocked_pin(const Router& router, const Net& net, std::vector<Blocked_pin>& sites) {
  if (net.selected && !net.routed && net.fail_pin >= 0 && size_t(net.fail_pin) < net.pins.size()) {
    const auto& pin = net.pins[net.fail_pin];
    sites.push_back({net.name, pin.comp < 0 ? std::string{} : router.fp.components[pin.comp].name.str(), pin.name, pin.cx, pin.cy, net.expanded});
  }
}

int64_t probe_route_pins(const Frame& frame, const Settings& settings, std::vector<Blocked_pin>& sites) {
  Router router;
  router.opt = settings;
  router.pin_slack = frame.pin_slack;
  router.setup(frame.lefs, frame.input_def, frame.floorplan.get());
  router.run();
  for (const auto& net : router.nets) {
    collect_blocked_pin(router, net, sites);
  }
  return router.expansions;
}

static Outcome outcome(const Router& router, std::string stats) {
  Outcome result{std::move(stats), {}, {}, router.verify_found, {}, {}, {}};
  if (router.opt.clock_stage) {
    if (auto it = router.stat.find("clock_stage_cells_unsited"); it != router.stat.end()) {
      result.unsited_clock_cells = it->second;
    }
    if (auto it = router.stat.find("nets_failed"); it != router.stat.end()) {
      result.unrouted_clock_nets = it->second;
    }
  }
  std::map<int, std::vector<std::string_view>> failures;  // the nets of the searches that gave up, by gcell
  for (const auto& f : router.gcell_fails) {
    if (f.gcell >= 0) {
      failures[f.gcell].push_back(f.net);
    }
  }
  if (router.hints && !failures.empty()) {
    const auto& [gcell, nets] = *std::ranges::max_element(failures, {}, [](const auto& e) { return e.second.size(); });
    const auto& h = *router.hints;
    const int64_t x = h.x0 + gcell % h.cols * h.tile_w, y = h.y0 + gcell / h.cols * h.tile_h;
    result.hard_gcell = {
        x, y, x + h.tile_w, y + h.tile_h, {nets.begin(), nets.end()}
    };
  }
  for (const auto& stub : router.stubs) {
    if (stub.lo < stub.pin_lo || stub.hi > stub.pin_hi) {
      result.edge_stubs.push_back({router.nets[stub.net].pins[stub.pin].name, router.L[stub.l].name, stub.plo, stub.pin_lo, stub.lo, stub.hi});
    }
  }
  for (const auto& [name, value] : router.stat) {
    if (name.starts_with("verify_") && value) {
      result.findings.emplace(name, value);
    }
  }
  for (size_t ni = 0; ni < router.nets.size() && ni < router.fp.nets.size(); ++ni) {
    const auto& net = router.nets[ni];
    collect_blocked_pin(router, net, result.blocked_pins);
    if (net.skip || !net.routed || net.pins.size() < 2) {
      continue;
    }
    Net_access na{router.fp.nets[ni].name.str(), {}};
    bool plain = true;
    for (const auto& p : net.pins) {
      if (p.used < 0 || p.used >= int(p.cands.size())) {
        plain = false;
        break;
      }
      const auto& c = p.cands[size_t(p.used)];
      if (c.jog != 0 || c.stub >= 0 || router.on_jog(int(ni), int(&p - net.pins.data()), c)) {  // the landing is not where the via is
        plain = false;
        break;
      }
      const bool term = p.comp < 0;
      std::string label = term ? p.name : router.fp.components[size_t(p.comp)].name.str() + ":" + p.lef;
      const auto& wire = router.L[size_t(c.L)].name;
      const auto& pin_layer = !term && c.cut >= 0 ? (wire == router.CL[c.cut].upper ? router.CL[c.cut].lower : router.CL[c.cut].upper) : wire;
      const int at = router.contact_along(ni, p, c);
      const bool horizontal = router.L[c.L].horiz;
      na.pins.push_back({std::move(label), pin_layer, horizontal ? at : c.x, horizontal ? c.y : at});
    }
    if (plain) {
      result.access.push_back(std::move(na));
    }
  }
  return result;
}

Outcome route_frame(const Frame& frame, const Settings& settings, ph::Floorplan* routed, Delivered_def* delivered) {
  Router router;
  router.opt = settings;
  if (!frame.coupling_neighbors.empty()) {
    // Adopt the delivered wires without any normal legalization, repair
    // or via passes. Every trial routes just the one ripped signal.
    router.opt.adopt = router.opt.recovery_only = router.opt.verify = true;
    router.opt.final_passes = router.opt.via_reduce = router.opt.verify_repair = 0;
    router.opt.prelegal = router.opt.tile_move = false;
    router.opt.soft_spacing = false;
    router.opt.shift = router.opt.recover_moves = router.opt.chain = router.opt.flop_reach = router.opt.ripup = 0;
  }
  router.hints = frame.gcell_hints;
  router.keep_written = router.keep_parse = delivered != nullptr;
  if (delivered) {
    *delivered = {};  // what an earlier route handed on is not held through this one
  }
  std::ostringstream summary;
  run(router, frame, settings.report, settings.agent, summary, routed);
  if (routed && (!router.opt.verify || router.opt.verify_repair > 0 || router.opt.via_reduce > 0)) {
    *routed = router.take_delivered(frame.output_def, router.fp.snapshot_ndr.net_rules.empty() && router.fp.snapshot_ndr.library_rules.empty());
  }
  if (delivered) {
    const bool mine = router.written && router.written_path == frame.output_def;
    *delivered = {frame.output_def, mine ? router.written : nullptr, mine ? router.kept_parse(frame.output_def) : nullptr};
  }
  auto result = outcome(router, summary.str());
  result.coupling_attempts = router.stat["coupling_attempts"];
  result.coupling_changed = std::move(router.coupling_changed);
  return result;
}

// Whether `file` holds exactly `text`: compared block by block, so the file is not held in memory beside the text.
static bool file_holds(const std::string& file, const std::string& text) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return false;
  }
  std::vector<char> block(size_t{1} << 20);
  size_t at = 0;
  for (;;) {
    in.read(block.data(), std::streamsize(block.size()));
    const auto got = size_t(in.gcount());
    if (got > text.size() - at || std::string_view(block.data(), got) != std::string_view(text).substr(at, got)) {
      return false;
    }
    at += got;
    if (got < block.size()) {
      return !in.bad() && at == text.size();
    }
  }
}

ph::Floorplan Delivered_def::take(const std::string& file) {
  const auto kept_text = std::move(text);
  auto kept = std::move(parse);
  if (kept_text && file == path && file_holds(file, *kept_text)) {
    if (kept) {
      auto read = kept.use_count() == 1 ? std::move(*kept) : *kept;
      if (ph::snapshot_as_full_read(read)) {
        return read;
      }
    }
    return ph::read_def_text(*kept_text, file);
  }
  return ph::read_def(file);
}

std::map<std::string, int64_t> legalize_frame(const Frame& frame, const Settings& settings, ph::Floorplan& legal) {
  Router router;
  router.opt = settings;
  router.opt.legalize_only = true;
  router.hints = frame.gcell_hints;
  router.pin_slack = frame.pin_slack;
  router.setup(frame.lefs, frame.input_def, frame.floorplan.get());
  router.run();
  legal = router.fp;
  // the router's pseudo cells (closed row stretches, appended after the frame's components) are not the design's
  std::erase_if(legal.components, [](const ph::Component& c) { return c.macro.str() == "__rf_gap"; });
  return router.stat;
}

std::function<Outcome()> fixed_route_verifier(const Frame& frame, const Settings& settings) {
  // The candidate file is first written after the search has chosen its wires.
  return [router = std::shared_ptr<Router>{}, lefs = frame.lefs, def = frame.input_def, settings]() mutable {
    std::shared_ptr<ph::Floorplan> input;  // the first check is of the text the setup has just read
    if (!router) {
      auto fresh = std::make_shared<Router>();
      fresh->opt = settings;
      fresh->setup(lefs, def, nullptr, &input);
      router = std::move(fresh);
    }
    router->verify(def, nullptr, std::move(input));
    std::ostringstream counts;
    for (const auto& [key, value] : router->stat) {
      if (key.starts_with("verify_")) {
        counts << key << ' ' << value << '\n';
      }
    }
    return outcome(*router, counts.str());
  };
}

Outcome verify_frame(const Frame& frame, const Settings& settings) { return fixed_route_verifier(frame, settings)(); }

int worker(int argc, char** argv) try {
  if (argc == 2 && std::string_view(argv[1]) == "--identity") {
    std::cout << LHD_ROUTE_ID << '\n';
    return 0;
  }
  Settings settings;
  std::vector<std::string> positional;
  parse_options(settings, {argv + 1, argv + argc}, positional);
  if (positional.size() < 3) {
    throw std::invalid_argument("routing worker expects input DEF, output DEF and ordered LEFs");
  }
  Frame frame{
      positional[0], positional[1], {positional.begin() + 2, positional.end()}
  };
  if (!settings.frame_step.empty()) {
    if (frame.output_def != "-" || (settings.frame_step != "site" && settings.frame_step != "pitch")) {
      throw std::invalid_argument("--frame-step expects site or pitch and '-' as the output DEF");
    }
    const auto step = settings.frame_step == "site" ? ph::Frame_step::site_width : ph::Frame_step::track_pitch;
    std::cout << ph::frame_step_dbu(frame.input_def, frame.lefs, step) << '\n';
    return 0;
  }
  if (settings.repair_access) {
    if (frame.output_def != "-") {
      throw std::invalid_argument("--repair-access expects '-' as the output DEF");
    }
    Router router;
    if (settings.only.empty()) {
      // A current failure report already identifies its pin metals. Only via definitions are needed.
      router.tech = ph::read_lef(frame.lefs);
      router.fp = ph::read_def_snapshot(frame.input_def, &router.tech);
    } else {
      router.opt = settings;
      router.setup(frame.lefs, frame.input_def);
    }
    router.write_repair_access(std::cout);
    return 0;
  }
  const auto result = frame.output_def == "-" ? verify_frame(frame, settings) : route_frame(frame, settings);
  std::cout << result.stats;
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
}  // namespace livehd::routing
