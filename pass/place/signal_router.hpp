// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>

#include "inou/lefdef/pin_access.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_occupancy.hpp"
#include "signal_route_domain.hpp"
#include "signal_route_profile.hpp"
#include "work_budget.hpp"

namespace livehd::placement {
class Pin_escape_guard;
struct Signal_route_limits {
  size_t      access_candidates = 0, patterns = 0;
  // Work steps the request may spend over all its stages (each search check spends one; shared by copies). It
  // replaces the wall-clock deadline (owner rule 2026-12-02): the same request routes the same on any machine.
  Work_budget work;
  // Live maze labels kept per coordinate (1: the single best label, the default). More keep costlier labels whose
  // cut history differs, within the same pattern/state/work budgets.
  size_t      maze_labels = 1;
};
// Work steps of one optional two-pin witness probe (satlegalize alignments, the retained SAT routes): replaces the
// retired 5 ms wall-clock deadline at the step rate measured on the reference run (docs/placer.html, pre-routing).
inline constexpr uint64_t kSignalProbeWork = 10000;
// Exact same-net via already retained or pending in the caller's transaction.
// Context constrains new cuts; it is neither occupancy nor newly emitted wiring.
struct Signal_route_via {
  physical::Route_via via;
  int64_t             x = 0, y = 0;
  friend bool         operator==(const Signal_route_via&, const Signal_route_via&) = default;
};
struct Signal_route_geometry {
  std::optional<physical::Shape> straight_corridor;
  std::map<std::string, double>  layer_wire_length_um;  // Explicit wire spans, excluding via pads.

  std::vector<physical::Route_path>                     paths;
  std::vector<physical::Pin_access_point>               endpoints;  // connection order
  // Conservative geometric proxy, not extracted coupling capacitance.
  double                                                parallel_exposure = 0;
  double                                                wire_length_um    = 0;
  size_t                                                vias              = 0;
  std::map<std::string, std::map<std::string, int64_t>> nondefault_rules;
};
// Install proposal rules only in a trial frame or after all acceptance gates.
// Conflicting definitions throw before changing the frame.
void apply_signal_route_rules(physical::Floorplan&, const Signal_route_geometry&);
struct Signal_route_trial {
  std::optional<Signal_route_geometry> geometry;
  size_t                               access_examined = 0, patterns_examined = 0;
  bool                                 work_exhausted = false;  // the request's work budget ran out
  std::string                          reason;
  size_t                               prior_cut_rejections = 0;
};
// One bounded, non-mutating net request. A corridor restricts the request to
// an aligned straight trunk; compare_layers adds same-center alternatives.
// Without a corridor, nets with up to nine endpoints try a short span search
// and endpoint-rooted trunks (both L orientations for two pins), never a maze.
struct Signal_route_request {
  Signal_route_limits            limits;
  std::optional<physical::Shape> corridor;
  bool                           compare_layers        = false;
  bool                           straight_span         = false;  // discover a common access track, never a pattern/maze
  // Sum of parallel overlap / edge separation within two route widths.
  // Applies to same-layer foreign metal; a cheap conservative coupling screen.
  double                         max_parallel_exposure = 100;
  // Relax only the coupling screen, never DRC, access or downstream timing gates.
  bool                           try_hard              = false;
  // Explicit deeper search for consumers that materialize routes. The default
  // existence query declines detours; this does not relax any acceptance gate.
  bool                           search_detours        = false;
  // A tap: one pin joins metal of its net already in the occupancy (wires on
  // signal layers). The maze ends on any anchor; the caller checks the whole
  // net's connectivity once every pin is tapped.
  std::vector<physical::Shape>   anchors;
  // A join: a net without connections whose metal pieces are already in the
  // occupancy. The maze runs from these pieces to the anchors (only vias and
  // short wires between them), so a caller's planar wires meet legally.
  std::vector<physical::Shape>   sources;
  // Maze wire-length weight per layer (missing: 1, at least 1). A heavier low
  // layer makes a tap climb early instead of running over other pins.
  std::map<std::string, double>  layer_cost;
  // Same-net retained/pending context. Returned geometry omits exact reused
  // vias and is connected only together with the caller's retained geometry.
  // Context never grants clearance against foreign metal or relaxes cut rules.
  std::vector<Signal_route_via>  prior_vias;
  // Immutable per-net resource ownership. Null preserves the legacy router.
  std::shared_ptr<const Signal_route_domain> domain;
  // Already accepted same-net context, borrowed only for this synchronous call.
  // This does not expand the immutable carrier/reservation domain.
  std::span<const physical::Route_path>      retained_paths;
  const physical::Route_width_rules*         retained_rules = nullptr;
};
struct Signal_route_proposals {
  std::vector<Signal_route_geometry> candidates;  // baseline first; not timing-ranked
  size_t                             access_examined = 0, patterns_examined = 0;
  bool                               work_exhausted = false;
  std::string                        reason;
  size_t                             prior_cut_rejections = 0;
};
// Non-mutating existence query. A negative result means no witness was found
// within the supplied budget, not a proof that moving a cell cannot help.
struct Signal_route_probe {
  bool                           routable = false, work_exhausted = false, budget_exhausted = false;
  size_t                         access_examined = 0, patterns_examined = 0;
  std::optional<physical::Shape> corridor;
  std::string                    reason;
};
// Geometry proposal stage, not a pre-route acceptance or emission API. The
// caller still owns reset/tie/dont_touch eligibility, timing, capacity, final
// complete-net checks and locking. Neither frame nor occupancy is changed by
// a trial. Layers come from the profile (Route_policy): escape-layer spans join
// any number of pins on a common track; multi-pin escape/branch patterns connect
// separate tracks through a checked vertical trunk, merging branches and sharing
// trunk vias for pins on the same escape track. A bounded maze over the signal
// layers follows pattern search. Multi-pin nets use a FLUTE
// topology with snapped junctions and shared branch geometry. Timing/capacity
// acceptance remains a separate stage.
class Signal_router {
  const physical::Technology&                   tech_;
  const Signal_route_profile                    profile_;
  const physical::Floorplan&                    frame_;
  const physical::Routing_occupancy&            occupancy_;
  std::unique_ptr<physical::Signal_metal_rules> owned_rules_;
  const physical::Signal_metal_rules&           rules_;
  std::shared_ptr<const physical::Route_components> components_;
  const Pin_escape_guard*                       pin_escapes_ = nullptr;
  std::shared_ptr<const Signal_route_domain>        domain_;
  std::span<const physical::Route_path>             retained_paths_;
  const physical::Route_width_rules*                retained_rules_ = nullptr;

  Signal_router(const Signal_router&, std::shared_ptr<const Signal_route_domain>, std::span<const physical::Route_path>,
                const physical::Route_width_rules*);
  std::string check_domain(const physical::Net&, const Signal_route_geometry&, std::span<const Signal_route_via> prior = {}) const;

  Signal_route_trial propose_simple(const physical::Net&, const Signal_route_limits&) const;
  Signal_route_trial propose_pattern_impl(const physical::Net&, const Signal_route_limits&, bool simple) const;
  Signal_route_trial propose_span_impl(const physical::Net&, const Signal_route_limits&, const physical::Shape*,
                                       const Pin_escape_guard* = nullptr, std::vector<Signal_route_geometry>* = nullptr,
                                       size_t max_candidates = 1) const;
  Signal_route_trial propose_maze_impl(const physical::Net&, const Signal_route_limits&,
                                       const std::vector<physical::Shape>* sources, const std::vector<physical::Shape>* anchors,
                                       const std::map<std::string, double>* layer_cost, std::span<const Signal_route_via>) const;
  // Validate the exact union and omit reused standalone via paths only on
  // success. Failure leaves geometry unchanged; the host still checks its union.
  std::string        check_prior_cuts(Signal_route_geometry&, std::span<const Signal_route_via>, const Work_budget& work) const;
  // One search stage's result. expired() spends one work step; once the budget is used up it marks the trial
  // work_exhausted with the "route work budget" reason; fail() records any other reason.
  struct Stage_trial {
    Signal_route_trial& out;
    Work_budget         work;
    bool                expired() const;
    bool                used_up() const;  // the same verdict without spending a step
    Signal_route_trial  fail(std::string reason) const;
  };
  // Shared proposal plumbing. Access enumeration charges the trial's budget.
  physical::Pin_access_result  endpoint_access(const physical::Component&, const std::string& pin, const physical::Net&,
                                               const Signal_route_limits&, Signal_route_trial&) const;
  std::vector<physical::Shape> proposal_shapes(const physical::Net&, const std::vector<physical::Route_path>&,
                                               const physical::Route_width_rules* = nullptr) const;
  physical::Route_connectivity connectivity(const physical::Net&, const std::vector<physical::Route_path>&,
                                            const physical::Route_width_rules* = nullptr) const;
  // Appends a flush centerline path covering metal along its layer's preferred
  // direction and updates the per-layer and total wire lengths.
  void                         add_wire(Signal_route_geometry&, const physical::Shape& metal, std::string taper_rule = {}) const;

public:
  // Profile is copied once; the immutable technology/frame and occupancy
  // must outlive the router. Only the host may commit returned geometry.
  // Repeated routing should borrow the host's current escape guard. Without one,
  // try_route builds a temporary guard against current occupancy within its budget.
  Signal_router(const physical::Technology&, const physical::Floorplan&, const physical::Routing_occupancy&, Signal_route_profile,
                const Pin_escape_guard* = nullptr, std::shared_ptr<const Signal_route_domain> = {},
                std::span<const physical::Route_path> retained_paths = {},
                const physical::Route_width_rules*    retained_rules = nullptr);
  // Borrow a compiled oracle for repeated candidate checks; it must outlive this router.
  Signal_router(const physical::Technology&, const physical::Floorplan&, const physical::Routing_occupancy&,
                const physical::Signal_metal_rules&, Signal_route_profile, const Pin_escape_guard* = nullptr,
                std::shared_ptr<const Signal_route_domain> = {}, std::span<const physical::Route_path> retained_paths = {},
                const physical::Route_width_rules* retained_rules = nullptr);
  Signal_route_proposals try_route(const physical::Net&, const Signal_route_request&) const;
  // Returns a witness using the requested layer alternatives, without timing ranking.
  Signal_route_probe     probe_route(const physical::Net&, const Signal_route_request&) const;
  // Shares the access, pattern and work budgets across all search stages.
  // Stay inside the retained corridor. An escape-layer witness may use legal
  // pin-access vias while retaining one horizontal signal trunk and no detour.
  Signal_route_trial     propose_aligned(const physical::Net&, const physical::Shape& corridor, const Signal_route_limits&) const;
  // Lift a checked alignment without moving its endpoint centers. One
  // same-direction trunk plus local endpoint via landings; never a detour.
  Signal_route_trial     propose_aligned_layer(const physical::Net&, const Signal_route_geometry&, const std::string& layer,
                                               const Signal_route_limits&) const;
  Signal_route_trial     propose_straight(const physical::Net&, const physical::Shape& corridor, const Signal_route_limits&) const;
  // Staged span -> pattern -> maze. With a guard, a span/pattern candidate that would take another pin's protected
  // access is set aside and the later strategies still run (same remaining work and allowance).
  Signal_route_trial     propose(const physical::Net&, const Signal_route_limits&, std::span<const Signal_route_via> prior = {},
                                 const Pin_escape_guard* guard = nullptr) const;
  Signal_route_trial propose_pattern(const physical::Net&, const Signal_route_limits&) const;
  Signal_route_trial     propose_maze(const physical::Net&, const Signal_route_limits&,
                                      std::span<const Signal_route_via> prior = {}) const;
  // One pin to its net's anchors (Signal_route_request::anchors), weighted per layer.
  Signal_route_trial     propose_tap(const physical::Net&, const Signal_route_limits&, const std::vector<physical::Shape>& anchors,
                                     const std::map<std::string, double>& layer_cost,
                                     std::span<const Signal_route_via>    prior = {}) const;
  // Two pieces of a net's metal (Signal_route_request::sources to anchors).
  Signal_route_trial     propose_join(const physical::Net&, const Signal_route_limits&, const std::vector<physical::Shape>& sources,
                                      const std::vector<physical::Shape>& anchors, const std::map<std::string, double>& layer_cost,
                                      std::span<const Signal_route_via> prior = {}) const;
  Signal_route_trial propose_span(const physical::Net&, const Signal_route_limits&) const;
  // Bounded alternatives for a joint SAT consumer: one checked pin-to-pin span
  // per common access track. Occupancy is unchanged; an incomplete menu is not
  // proof that no other route exists. Candidates share one request budget.
  Signal_route_proposals propose_spans(const physical::Net&, const Signal_route_limits&, size_t max_candidates) const;
};
}  // namespace livehd::placement
