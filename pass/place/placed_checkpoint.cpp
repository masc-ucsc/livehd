// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placed_checkpoint.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/file_utils.hpp"
#include "io_timing.hpp"
#include "placement_session.hpp"

namespace livehd::placement {
namespace dp = DreamPlace::native;

// The archive below lists every field of these structs. A field added upstream changes the size and stops the build
// here: add it to the archive (and to the reader) before bumping the DREAMPlace pin.
static_assert(sizeof(dp::GpState) == 1856, "DreamPlace::native::GpState changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::Design) == 1208, "DreamPlace::native::Design changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::GpConvergence) == 48, "DreamPlace::native::GpConvergence changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::PinTiming) == 88, "DreamPlace::native::PinTiming changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::PinGapPull) == 64, "DreamPlace::native::PinGapPull changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::CohesionGroup) == 112, "DreamPlace::native::CohesionGroup changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::CentroidGroup) == 200, "DreamPlace::native::CentroidGroup changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::DensityReservation) == 72, "DreamPlace::native::DensityReservation changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::RelativeOrder) == 72, "DreamPlace::native::RelativeOrder changed: update placed_checkpoint.cpp");
static_assert(sizeof(dp::Layout) == 48, "DreamPlace::native::Layout changed: update placed_checkpoint.cpp");

namespace {
constexpr uint64_t kSessionMagic = 0x4c48'4453'4553'0001ULL;  // "LHDSES" v1
constexpr uint64_t kIoFlowMagic  = 0x4c48'4449'4f46'0001ULL;  // "LHDIOF" v1

template <class T>
concept Raw = std::is_arithmetic_v<T> || std::is_enum_v<T>;

// Field-wise archive: arithmetic and enum values as raw bytes (no struct padding is ever written, so the bytes are a
// function of the state), containers as a uint64 count and their elements.
struct Out {
  std::string b;
  template <Raw T>
  void operator()(const T& v) {
    b.append(reinterpret_cast<const char*>(&v), sizeof(T));
  }
  void operator()(const std::string& s) {
    (*this)(uint64_t(s.size()));
    b.append(s);
  }
  template <Raw T, size_t N>
  void operator()(const std::array<T, N>& a) {
    b.append(reinterpret_cast<const char*>(a.data()), sizeof(T) * N);
  }
  template <class A, class B>
  void operator()(const std::pair<A, B>& p) {
    (*this)(p.first);
    (*this)(p.second);
  }
  template <class T>
  void operator()(const std::vector<T>& v) {
    (*this)(uint64_t(v.size()));
    if constexpr (Raw<T>) {
      b.append(reinterpret_cast<const char*>(v.data()), sizeof(T) * v.size());
    } else {
      for (const auto& e : v) {
        (*this)(e);
      }
    }
  }
  template <class K, class V, class C>
  void operator()(const std::map<K, V, C>& m) {
    (*this)(uint64_t(m.size()));
    for (const auto& [k, v] : m) {
      (*this)(k);
      (*this)(v);
    }
  }
  template <class T>
  void operator()(const std::optional<T>& o) {
    (*this)(uint8_t(o.has_value()));
    if (o) {
      (*this)(*o);
    }
  }
  // DREAMPlace structs
  void operator()(const dp::Layout& l) {
    for (const double v : {l.xl, l.yl, l.xh, l.yh, l.site_width, l.row_height}) {
      (*this)(v);
    }
  }
  void operator()(const dp::PairAnchor& p) {
    (*this)(p.first);
    (*this)(p.second);
    (*this)(p.weight);
  }
  void operator()(const dp::CohesionGroup& g) {
    (*this)(g.nodes);
    (*this)(g.weight);
    (*this)(g.areas);
    (*this)(g.offsets);
    (*this)(g.has_target);
    (*this)(g.target_x);
    (*this)(g.target_y);
    (*this)(g.target_weight);
  }
  void operator()(const dp::CentroidGroup& g) {
    (*this)(g.name);
    (*this)(g.parent);
    (*this)(g.family);
    (*this)(g.scope_macros);
    (*this)(g.scope_cells);
    (*this)(g.equivalent_cells);
    (*this)(g.nodes);
    (*this)(g.colors);
    (*this)(g.copy_parent);
    (*this)(g.copies_per_parent);
    (*this)(g.repulsion_scope);
    (*this)(g.repulsion_area);
    (*this)(g.areas);
    (*this)(g.offsets);
  }
  void operator()(const dp::PositionBox& p) {
    for (const double v : {p.xl, p.yl, p.xh, p.yh}) {
      (*this)(v);
    }
  }
  void operator()(const dp::RelativeOrder& r) {
    (*this)(r.from);
    (*this)(r.to);
    (*this)(r.axis);
    (*this)(r.separation);
    (*this)(r.strength.hard);
    (*this)(r.strength.weight);
    (*this)(r.id);
  }
  void operator()(const dp::PinGapPull& p) {
    (*this)(p.driver);
    (*this)(p.x);
    (*this)(p.y);
    (*this)(p.fraction);
    (*this)(p.critical);
    (*this)(p.suppressed_sinks);
  }
  void operator()(const dp::PinTiming& p) {
    (*this)(p.driver);
    (*this)(p.weight);
    (*this)(p.coefficient);
    (*this)(p.gap_pulls);
    (*this)(p.maximum_gap_fraction);
  }
  void operator()(const dp::DensityReservation& r) {
    (*this)(r.owner);
    (*this)(r.x);
    (*this)(r.y);
    (*this)(r.width);
    (*this)(r.height);
    (*this)(r.materialized_node);
  }
  void operator()(const dp::AlignmentPair& a) {
    (*this)(a.a);
    (*this)(a.b);
    (*this)(a.axis);
  }
  void operator()(const dp::GpConvergence& c) {
    (*this)(uint64_t(c.checkpoint_milestone));
    (*this)(c.density_iteration);
    (*this)(c.deadline);
    (*this)(c.stable_samples);
    (*this)(c.previous_hpwl);
    (*this)(c.previous_inflation);
    (*this)(c.timing_observed);
    (*this)(c.timing_satisfied);
  }
  void operator()(const dp::Design& d);
  void operator()(const dp::GpState& s);
  // IO resynthesis
  void operator()(const synth::Wire_load& w) {
    (*this)(w.capacitance_ff_um);
    (*this)(w.resistance_ohm_um);
    (*this)(w.length_um);
    (*this)(w.samples);
  }
  void operator()(const synth::Io_environment& e) {
    (*this)(e.inputs);
    (*this)(e.required);
    (*this)(e.wire);
    (*this)(e.drives_clock);
  }
  void operator()(const synth::Io_binding& x) {
    (*this)(x.port);
    (*this)(x.instance);
    (*this)(x.pin);
    (*this)(x.input);
  }
  void operator()(const synth::Io_decision& d) {
    (*this)(d.module);
    (*this)(d.decision);
    (*this)(d.input);
    (*this)(d.output);
    (*this)(d.checked);
    (*this)(d.fired);
    (*this)(d.accepted);
    for (const double v : {d.slack_before_ps,
                           d.slack_after_ps,
                           d.delta_ps,
                           d.seconds,
                           d.no_wire_delay_ps,
                           d.wire_delay_ps,
                           d.required_period_ps,
                           d.requested_period_ps,
                           d.area}) {
      (*this)(v);
    }
    (*this)(d.gates);
    (*this)(d.bindings);
  }
};

struct In {
  const std::string& b;
  size_t             at = 0;
  void               need(size_t n) const {
    if (at + n > b.size()) {
      throw std::runtime_error("truncated placement checkpoint");
    }
  }
  template <Raw T>
  void operator()(T& v) {
    need(sizeof(T));
    std::memcpy(&v, b.data() + at, sizeof(T));
    at += sizeof(T);
  }
  uint64_t count() {
    uint64_t n = 0;
    (*this)(n);
    if (n > b.size()) {  // no element is smaller than one byte
      throw std::runtime_error("corrupt placement checkpoint");
    }
    return n;
  }
  void operator()(std::string& s) {
    const auto n = count();
    need(n);
    s.assign(b.data() + at, n);
    at += n;
  }
  template <Raw T, size_t N>
  void operator()(std::array<T, N>& a) {
    need(sizeof(T) * N);
    std::memcpy(a.data(), b.data() + at, sizeof(T) * N);
    at += sizeof(T) * N;
  }
  template <class A, class B>
  void operator()(std::pair<A, B>& p) {
    (*this)(p.first);
    (*this)(p.second);
  }
  template <class T>
  void operator()(std::vector<T>& v) {
    const auto n = count();
    v.clear();
    if constexpr (Raw<T>) {
      need(sizeof(T) * n);
      v.resize(n);
      std::memcpy(v.data(), b.data() + at, sizeof(T) * n);
      at += sizeof(T) * n;
    } else {
      v.resize(n);
      for (auto& e : v) {
        (*this)(e);
      }
    }
  }
  template <class K, class V, class C>
  void operator()(std::map<K, V, C>& m) {
    const auto n = count();
    m.clear();
    for (uint64_t i = 0; i < n; ++i) {
      K k{};
      V v{};
      (*this)(k);
      (*this)(v);
      m.emplace_hint(m.end(), std::move(k), std::move(v));
    }
  }
  template <class T>
  void operator()(std::optional<T>& o) {
    uint8_t has = 0;
    (*this)(has);
    o.reset();
    if (has) {
      o.emplace();
      (*this)(*o);
    }
  }
  void operator()(dp::Layout& l) {
    for (double* v : {&l.xl, &l.yl, &l.xh, &l.yh, &l.site_width, &l.row_height}) {
      (*this)(*v);
    }
  }
  void operator()(dp::PairAnchor& p) {
    (*this)(p.first);
    (*this)(p.second);
    (*this)(p.weight);
  }
  void operator()(dp::CohesionGroup& g) {
    (*this)(g.nodes);
    (*this)(g.weight);
    (*this)(g.areas);
    (*this)(g.offsets);
    (*this)(g.has_target);
    (*this)(g.target_x);
    (*this)(g.target_y);
    (*this)(g.target_weight);
  }
  void operator()(dp::CentroidGroup& g) {
    (*this)(g.name);
    (*this)(g.parent);
    (*this)(g.family);
    (*this)(g.scope_macros);
    (*this)(g.scope_cells);
    (*this)(g.equivalent_cells);
    (*this)(g.nodes);
    (*this)(g.colors);
    (*this)(g.copy_parent);
    (*this)(g.copies_per_parent);
    (*this)(g.repulsion_scope);
    (*this)(g.repulsion_area);
    (*this)(g.areas);
    (*this)(g.offsets);
  }
  void operator()(dp::PositionBox& p) {
    for (double* v : {&p.xl, &p.yl, &p.xh, &p.yh}) {
      (*this)(*v);
    }
  }
  void operator()(dp::RelativeOrder& r) {
    (*this)(r.from);
    (*this)(r.to);
    (*this)(r.axis);
    (*this)(r.separation);
    (*this)(r.strength.hard);
    (*this)(r.strength.weight);
    (*this)(r.id);
  }
  void operator()(dp::PinGapPull& p) {
    (*this)(p.driver);
    (*this)(p.x);
    (*this)(p.y);
    (*this)(p.fraction);
    (*this)(p.critical);
    (*this)(p.suppressed_sinks);
  }
  void operator()(dp::PinTiming& p) {
    (*this)(p.driver);
    (*this)(p.weight);
    (*this)(p.coefficient);
    (*this)(p.gap_pulls);
    (*this)(p.maximum_gap_fraction);
  }
  void operator()(dp::DensityReservation& r) {
    (*this)(r.owner);
    (*this)(r.x);
    (*this)(r.y);
    (*this)(r.width);
    (*this)(r.height);
    (*this)(r.materialized_node);
  }
  void operator()(dp::AlignmentPair& a) {
    (*this)(a.a);
    (*this)(a.b);
    (*this)(a.axis);
  }
  void operator()(dp::GpConvergence& c) {
    uint64_t milestone = 0;
    (*this)(milestone);
    c.checkpoint_milestone = size_t(milestone);
    (*this)(c.density_iteration);
    (*this)(c.deadline);
    (*this)(c.stable_samples);
    (*this)(c.previous_hpwl);
    (*this)(c.previous_inflation);
    (*this)(c.timing_observed);
    (*this)(c.timing_satisfied);
  }
  void operator()(dp::Design& d);
  void operator()(dp::GpState& s);
  void operator()(synth::Wire_load& w) {
    (*this)(w.capacitance_ff_um);
    (*this)(w.resistance_ohm_um);
    (*this)(w.length_um);
    (*this)(w.samples);
  }
  void operator()(synth::Io_environment& e) {
    (*this)(e.inputs);
    (*this)(e.required);
    (*this)(e.wire);
    (*this)(e.drives_clock);
  }
  void operator()(synth::Io_binding& x) {
    (*this)(x.port);
    (*this)(x.instance);
    (*this)(x.pin);
    (*this)(x.input);
  }
  void operator()(synth::Io_decision& d) {
    (*this)(d.module);
    (*this)(d.decision);
    (*this)(d.input);
    (*this)(d.output);
    (*this)(d.checked);
    (*this)(d.fired);
    (*this)(d.accepted);
    for (double* v : {&d.slack_before_ps,
                      &d.slack_after_ps,
                      &d.delta_ps,
                      &d.seconds,
                      &d.no_wire_delay_ps,
                      &d.wire_delay_ps,
                      &d.required_period_ps,
                      &d.requested_period_ps,
                      &d.area}) {
      (*this)(*v);
    }
    (*this)(d.gates);
    (*this)(d.bindings);
  }
};

// One field list for both directions (A is Out with const D&, or In with D&).
template <class A, class D>
void design_fields(A& a, D& d) {
  a(d.layout);
  a(d.cohesion_groups);
  a(d.pair_anchors);
  a(d.centroid_groups);
  a(d.centroid_targets);
  a(d.node_centroid_color);
  a(d.centroid_color_names);
  a(d.centroid_node_area);
  a(d.node_macro);
  a(d.node_placement_mask);
  a(d.node_align_class);
  a(d.node_snap_class);
  a(d.node_blocked_capacity_h);
  a(d.node_blocked_capacity_v);
  a(d.num_movable);
  a(d.node_x);
  a(d.node_y);
  a(d.node_size_x);
  a(d.node_size_y);
  a(d.node_legalize_weights);
  a(d.node_legalize_fixed);
  a(d.node_legalize_last);
  a(d.node_legalize_anchor_x);
  a(d.node_legalize_anchor_y);
  a(d.node_halo_x);
  a(d.node_halo_y);
  a(d.node_pad_x);
  a(d.node_pad_y);
  a(d.node_orientation);
  a(d.node_orientation_fixed);
  a(d.node_group_id);
  a(d.node_boxes);
  a(d.order_edges);
  a(d.node_inflatable);
  a(d.pin2node);
  a(d.pin2net);
  a(d.pin_offset_x);
  a(d.pin_offset_y);
  a(d.flat_net2pin);
  a(d.flat_net2pin_start);
  a(d.flat_node2pin);
  a(d.flat_node2pin_start);
  a(d.net_weights);
  a(d.net_mask);
  a(d.pin_timing);
  a(d.density_reservations);
  a(d.routing_exclusions);
}

template <class A, class S>
void state_fields(A& a, S& s) {
  a(s.convergence);
  a(s.route_model);
  a(s.route_hold);
  a(s.route_switch_iteration);
  a(s.route_probe_deadline);
  a(s.route_switch_rudy);
  a(s.route_switch_rsmt);
  a(s.route_probed);
  a(s.route_probe_overflow);
  a(s.signature);
  a(s.route_external_last_iteration);
  a(s.route_external_overflow);
  a(s.route_external_peak);
  a(s.route_external_unroutable_nets);
  a(s.route_external_blocked_pins);
  a(s.iteration);
  a(s.wirelength_epoch);
  a(s.restart);
  a(s.checkpoint_invoked);
  a(s.pin_timing_seen);
  a(s.movable_updates_retired);
  a(s.last_checkpoint);
  a(s.movable_holds);
  a(s.density_weight);
  a(s.momentum);
  a(s.step);
  a(s.density_initialized);
  a(s.previous_overflow);
  a(s.previous_hpwl);
  a(s.x);
  a(s.y);
  a(s.prev_x);
  a(s.prev_y);
  a(s.old_gx);
  a(s.old_gy);
  a(s.old_ex);
  a(s.old_ey);
  a(s.inflation);
  a(s.routing_utilization);
  a(s.align_pairs);
  a(s.pin_timing);
  a(s.density_reservations);
  a(s.reservation_accounting);
  a(s.physical);
  a(s.filler_size_x);
  a(s.filler_size_y);
  a(s.filler_rounding_loss);
  a(s.rebound_fillers);
  a(s.filler_replenish_pending);
}
}  // namespace

void Out::operator()(const dp::Design& d) { design_fields(*this, d); }
void Out::operator()(const dp::GpState& s) { state_fields(*this, s); }
void In::operator()(dp::Design& d) { design_fields(*this, d); }
void In::operator()(dp::GpState& s) { state_fields(*this, s); }

struct Session_archive {
  static void write(const Placement_session& p, Out& o) {
    o(kSessionMagic);
    o(p.current.optimizer);
    o(p.current.identities);
    o(p.current.physical);
    o(p.starts);
    o(p.spent);
    o(uint64_t(p.events.size()));
    for (const auto& e : p.events) {
      o(e.phase);
      o(e.begin);
      o(e.end);
      o(uint64_t(e.fillers));
      o(e.rebind);
      o(e.restore);
      o(e.density_weight);
      o(e.density_reset);
      o(e.macro_replan);
      o(e.wirelength_restart);
      o(e.wirelength_epoch);
      o(e.routing_inflation_reset);
    }
  }
  static void read(Placement_session& p, In& in) {
    uint64_t magic = 0;
    in(magic);
    if (magic != kSessionMagic) {
      throw std::runtime_error("not a placement session checkpoint (or another format version)");
    }
    in(p.current.optimizer);
    in(p.current.identities);
    in(p.current.physical);
    in(p.starts);
    in(p.spent);
    p.events.resize(in.count());
    for (auto& e : p.events) {
      uint64_t fillers = 0;
      in(e.phase);
      in(e.begin);
      in(e.end);
      in(fillers);
      e.fillers = size_t(fillers);
      in(e.rebind);
      in(e.restore);
      in(e.density_weight);
      in(e.density_reset);
      in(e.macro_replan);
      in(e.wirelength_restart);
      in(e.wirelength_epoch);
      in(e.routing_inflation_reset);
    }
    if (in.at != in.b.size()) {
      throw std::runtime_error("trailing bytes in a placement session checkpoint");
    }
  }
};

struct Io_flow_archive {
  static std::string write(const Io_timing_flow& f) {
    if (f.final_timing_) {
      throw std::runtime_error("the IO-resynthesis flow holds an untaken final timing: no checkpoint at this boundary");
    }
    Out o;
    o(kIoFlowMagic);
    o(f.percent_);
    o(f.first_stage_);
    o(f.automatic_used_);
    o(f.restarted_);
    o(f.setup_met_stages_);
    o(f.restarted_stage_);
    o(uint64_t(f.samples_.size()));
    for (const auto& s : f.samples_) {
      o(s.stage);
      o(s.decision);
      o(s.placed);
      o(s.used);
      o(s.automatic);
    }
    o(f.measured_stage_);
    o(f.occurrence_environments_);
    return std::move(o.b);
  }
  static void read(Io_timing_flow& f, const std::string& bytes) {
    In       in{bytes};
    uint64_t magic = 0;
    in(magic);
    if (magic != kIoFlowMagic) {
      throw std::runtime_error("not an IO-resynthesis flow checkpoint (or another format version)");
    }
    double percent = 0;
    in(percent);
    if (percent != f.percent_) {
      throw std::runtime_error("the IO-resynthesis checkpoint was written with another percent");
    }
    in(f.first_stage_);
    in(f.automatic_used_);
    in(f.restarted_);
    in(f.setup_met_stages_);
    in(f.restarted_stage_);
    f.samples_.resize(in.count());
    for (auto& s : f.samples_) {
      in(s.stage);
      in(s.decision);
      in(s.placed);
      in(s.used);
      in(s.automatic);
    }
    in(f.measured_stage_);
    in(f.occurrence_environments_);
    f.final_timing_.reset();
    if (in.at != bytes.size()) {
      throw std::runtime_error("trailing bytes in an IO-resynthesis flow checkpoint");
    }
  }
};

namespace checkpoint {
void write_session(const Placement_session& session, const std::string& path) {
  Out o;
  Session_archive::write(session, o);
  if (const auto error = file_utils::write_file_atomic(path, o.b); error) {
    throw std::runtime_error("cannot write the placement session checkpoint " + path + ": " + error.message());
  }
}
void read_session(Placement_session& session, const std::string& path) {
  const auto bytes = file_utils::read_file(path);
  if (!bytes) {
    throw std::runtime_error("cannot read the placement session checkpoint " + path);
  }
  Placement_session loaded;
  In                in{*bytes};
  Session_archive::read(loaded, in);
  session = std::move(loaded);
}
std::string io_flow_state(const Io_timing_flow& flow) { return Io_flow_archive::write(flow); }
void        restore_io_flow(Io_timing_flow& flow, const std::string& state) { Io_flow_archive::read(flow, state); }
}  // namespace checkpoint
}  // namespace livehd::placement
