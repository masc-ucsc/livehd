// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "signal_router.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>
#include <tuple>

#include "inou/lefdef/cut_rules.hpp"
#include "inou/lefdef/routing_connectivity.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "inou/lefdef/signal_via.hpp"
#include "pin_escape_guard.hpp"

namespace livehd::placement {
namespace ph = physical;
void apply_signal_route_rules(ph::Floorplan& frame, const Signal_route_geometry& geometry) {
  for (const auto& [name, widths] : geometry.nondefault_rules) {
    const auto existing = frame.nondefault_rules.find(name);
    if (existing != frame.nondefault_rules.end() && existing->second != widths) {
      throw std::invalid_argument("conflicting signal route width rule: " + name);
    }
  }
  frame.nondefault_rules.insert(geometry.nondefault_rules.begin(), geometry.nondefault_rules.end());
}
Signal_router::Signal_router(const ph::Technology& tech, const ph::Floorplan& frame, const ph::Routing_occupancy& occupancy,
                             Signal_route_profile profile, const Pin_escape_guard* pin_escapes,
                             std::shared_ptr<const Signal_route_domain> domain, std::span<const ph::Route_path> retained,
                             const ph::Route_width_rules* retained_rules)
    : tech_(tech)
    , profile_(std::move(profile))
    , frame_(frame)
    , occupancy_(occupancy)
    , owned_rules_(std::make_unique<ph::Signal_metal_rules>(tech, frame))
    , rules_(*owned_rules_)
    , components_(std::make_shared<ph::Route_components>(frame))
    , pin_escapes_(pin_escapes)
    , domain_(std::move(domain))
    , retained_paths_(retained)
    , retained_rules_(retained_rules) {}
Signal_router::Signal_router(const ph::Technology& tech, const ph::Floorplan& frame, const ph::Routing_occupancy& occupancy,
                             const ph::Signal_metal_rules& rules, Signal_route_profile profile, const Pin_escape_guard* pin_escapes,
                             std::shared_ptr<const Signal_route_domain> domain, std::span<const ph::Route_path> retained,
                             const ph::Route_width_rules* retained_rules)
    : tech_(tech)
    , profile_(std::move(profile))
    , frame_(frame)
    , occupancy_(occupancy)
    , rules_(rules)
    , components_(std::make_shared<ph::Route_components>(frame))
    , pin_escapes_(pin_escapes)
    , domain_(std::move(domain))
    , retained_paths_(retained)
    , retained_rules_(retained_rules) {}
Signal_router::Signal_router(const Signal_router& other, std::shared_ptr<const Signal_route_domain> domain,
                             std::span<const ph::Route_path> retained, const ph::Route_width_rules* retained_rules)
    : tech_(other.tech_)
    , profile_(other.profile_)
    , frame_(other.frame_)
    , occupancy_(other.occupancy_)
    , rules_(other.rules_)
    , components_(other.components_)
    , pin_escapes_(other.pin_escapes_)
    , domain_(std::move(domain))
    , retained_paths_(retained)
    , retained_rules_(retained_rules) {}
std::string Signal_router::check_domain(const ph::Net& net, const Signal_route_geometry& geometry,
                                        std::span<const Signal_route_via> prior) const {
  if (!domain_) {
    return {};
  }
  std::vector<ph::Route_path> retained;
  for (const auto& v : prior) {
    const auto shapes = ph::via_geometry(tech_, frame_, v.via);
    const auto layer  = std::ranges::find_if(shapes, [&](const auto& s) { return tech_.layers.contains(s.layer); });
    if (layer == shapes.end()) {
      return "domain prior via has no metal";
    }
    auto p                                  = ph::via_path(layer->layer, v.x, v.y, v.via.name);
    std::get<ph::Route_via>(p.steps.back()) = v.via;
    retained.push_back(std::move(p));
  }
  ph::Route_width_rules combined_rules;
  const auto*           trial_rules = &geometry.nondefault_rules;
  if (retained_rules_ && !retained_rules_->empty()) {
    combined_rules = *retained_rules_;
    for (const auto& [name, widths] : geometry.nondefault_rules) {
      const auto [it, inserted] = combined_rules.emplace(name, widths);
      if (!inserted && it->second != widths) {
        return "conflicting retained domain width rule";
      }
    }
    trial_rules = &combined_rules;
  }
  return validate_signal_route_domain(tech_,
                                      frame_,
                                      net,
                                      geometry.paths,
                                      *domain_,
                                      trial_rules,
                                      components_.get(),
                                      retained_paths_,
                                      retained);
}
ph::Pin_access_result Signal_router::endpoint_access(const ph::Component& cell, const std::string& pin, const ph::Net& net,
                                                     const Signal_route_limits& limits, Signal_route_trial& trial) const {
  auto result            = ph::enumerate_pin_access(tech_,
                                                    frame_,
                                                    cell,
                                                    pin,
                                                    occupancy_,
                                                    rules_,
                                                    limits.access_candidates - trial.access_examined,
                                                    net.name,
                                                    profile_.access);
  trial.access_examined += result.examined;
  if (domain_) {
    std::erase_if(result.points, [&](const auto& p) {
      const bool forbidden = net.name != domain_->owner || !signal_domain_wire(*domain_, tech_, frame_, p.escape);
      if (forbidden) {
        ++result.rejected["outside reserved/carrier domain"];
      }
      return forbidden;
    });
  }
  return result;
}
std::vector<ph::Shape> Signal_router::proposal_shapes(const ph::Net& net, const std::vector<ph::Route_path>& paths,
                                                      const ph::Route_width_rules* rules) const {
  ph::Net proposed;
  proposed.name = net.name;
  proposed.wires.push_back({"FIXED", paths});
  return ph::route_geometry(tech_, frame_, proposed, false, rules);
}
ph::Route_connectivity Signal_router::connectivity(const ph::Net& net, const std::vector<ph::Route_path>& paths,
                                                   const ph::Route_width_rules* rules) const {
  auto routed = net;
  routed.wires.push_back({"FIXED", paths});
  return ph::check_route_connectivity(tech_, frame_, routed, components_.get(), rules);
}
void Signal_router::add_wire(Signal_route_geometry& geometry, const ph::Shape& metal, std::string taper_rule) const {
  const bool  horizontal = tech_.layers.at(metal.layer).direction == "HORIZONTAL";
  const auto& r          = metal.rect;
  geometry.paths.push_back(ph::flush_wire_path(metal, horizontal, std::move(taper_rule)));
  geometry.layer_wire_length_um[metal.layer] += (horizontal ? r.xh - r.xl : r.yh - r.yl) / frame_.dbu;
  // Total in layer order, so it is exactly the sum the per-layer report shows.
  geometry.wire_length_um                     = 0;
  for (const auto& [layer, length] : geometry.layer_wire_length_um) {
    geometry.wire_length_um += length;
  }
}
bool Signal_router::Stage_trial::expired() const {
  if (!work.spend()) {
    return false;
  }
  out.work_exhausted = true;
  out.reason         = "route work budget";
  return true;
}
bool Signal_router::Stage_trial::used_up() const {
  if (!work.exhausted()) {
    return false;
  }
  out.work_exhausted = true;
  out.reason         = "route work budget";
  return true;
}
Signal_route_trial Signal_router::Stage_trial::fail(std::string reason) const {
  out.reason = std::move(reason);
  return out;
}
std::string Signal_router::check_prior_cuts(Signal_route_geometry& geometry, std::span<const Signal_route_via> prior,
                                            const Work_budget& work) const {
  if (prior.empty()) {
    return {};
  }
  using Key = std::tuple<std::string, ph::Orientation, int64_t, int64_t>;
  std::set<Key>       previous, seen;
  ph::Signal_cut_set  cuts(tech_, frame_);
  std::vector<size_t> reused_paths;
  try {
    for (const auto& p : prior) {
      if (work.spend()) {
        return "route prior cuts work budget";
      }
      const Key key{p.via.name, p.via.orientation, p.x, p.y};
      previous.insert(key);
      if (seen.insert(key).second && !cuts.add(p.via, p.x, p.y)) {
        return "invalid prior same-net cut spacing";
      }
    }
    for (size_t i = 0; i < geometry.paths.size(); ++i) {
      const auto&                    path = geometry.paths[i];
      std::optional<ph::Route_point> at;
      for (const auto& step : path.steps) {
        if (work.spend()) {
          return "route prior cuts work budget";
        }
        if (const auto* point = std::get_if<ph::Route_point>(&step)) {
          at = *point;
        } else if (const auto* via = std::get_if<ph::Route_via>(&step)) {
          if (!at) {
            return "route cut via without a preceding point";
          }
          const Key key{via->name, via->orientation, at->x, at->y};
          if (previous.contains(key)) {
            // All native proposal stages emit separate two-step via paths.
            // Never erase a layer transition from an unfamiliar mixed path.
            if (path.steps.size() != 2) {
              return "unsupported mixed path for prior via reuse";
            }
            reused_paths.push_back(i);
          }
          if (seen.insert(key).second && !cuts.add(*via, at->x, at->y)) {
            return "same-net cut spacing against prior route pieces";
          }
        }
      }
    }
  } catch (const std::exception& e) {
    return std::string("route prior cuts: ") + e.what();
  }
  for (auto it = reused_paths.rbegin(); it != reused_paths.rend(); ++it) {
    geometry.paths.erase(geometry.paths.begin() + *it);
  }
  geometry.vias -= std::min(geometry.vias, reused_paths.size());
  return {};
}
Signal_route_proposals Signal_router::try_route(const ph::Net& net, const Signal_route_request& request) const {
  Signal_route_proposals result;
  if ((request.domain && request.domain != domain_) || !request.retained_paths.empty() || request.retained_rules) {
    if (domain_ && request.domain && request.domain != domain_) {
      result.reason = "cannot replace constructor-bound route domain";
      return result;
    }
    Signal_router constrained(*this, request.domain ? request.domain : domain_, request.retained_paths, request.retained_rules);
    auto          nested = request;
    nested.domain.reset();
    nested.retained_paths = {};
    nested.retained_rules = nullptr;
    return constrained.try_route(net, nested);
  }
  if (domain_ && net.name != domain_->owner) {
    result.reason = "route domain owner mismatch";
    return result;
  }
  if (!std::isfinite(request.max_parallel_exposure) || request.max_parallel_exposure < 0) {
    result.reason = "invalid parallel exposure limit";
    return result;
  }
  if (request.compare_layers && !request.corridor) {
    result.reason = "layer comparison requires a retained alignment";
    return result;
  }
  if (request.corridor && request.corridor->layer != profile_.access.pin && !profile_.allows(request.corridor->layer)) {
    result.reason = "alignment layer excluded by routing profile";
    return result;
  }
  const auto expired   = [&] { return request.limits.work.spend(); };
  const auto exhausted = [&] { return request.limits.work.exhausted(); };
  // All proposal strategies require search work. Reject exhausted requests
  // before constructing the whole-frame pin-access guard.
  if (expired()) {
    result.work_exhausted = true;
    result.reason         = "route work budget";
    return result;
  }
  if (!request.limits.patterns) {
    result.reason = "pattern budget";
    return result;
  }
  struct Access_exhausted {};
  std::unique_ptr<Pin_escape_guard> local_escapes;
  const auto*                       escapes         = pin_escapes_;
  const auto                        prepare_escapes = [&] {
    if (!escapes) {
      try {
        local_escapes = std::make_unique<Pin_escape_guard>(
            tech_,
            frame_,
            occupancy_,
            request.limits.access_candidates,
            [&] {
              if (expired()) {
                throw Access_exhausted{};
              }
            },
            profile_.access,
            &rules_);
        escapes = local_escapes.get();
      } catch (const Access_exhausted&) {
        result.candidates.clear();
        result.work_exhausted = true;
        result.reason         = "pin escape setup work budget";
        return false;
      }
    }
    return true;
  };
  // the ordinary staged path (span, pattern, maze) gets the resolved guard too, so a candidate that would take a pin's
  // last access is set aside and the remaining strategies still run within the same allowance
  const bool ordinary = request.sources.empty() && request.anchors.empty() && !request.corridor && !request.straight_span
                        && (request.search_detours || net.connections.size() > 9);
  if ((request.straight_span || ordinary) && !prepare_escapes()) {
    return result;
  }
  auto base = !request.sources.empty()
                  ? propose_join(net, request.limits, request.sources, request.anchors, request.layer_cost, request.prior_vias)
              : !request.anchors.empty() ? propose_tap(net, request.limits, request.anchors, request.layer_cost, request.prior_vias)
              : request.corridor         ? propose_aligned(net, *request.corridor, request.limits)
              : request.straight_span    ? propose_span_impl(net, request.limits, nullptr, escapes)
              : !request.search_detours && net.connections.size() <= 9 ? propose_simple(net, request.limits)
                                                                       : propose(net, request.limits, request.prior_vias, escapes);
  result.access_examined      = base.access_examined;
  result.patterns_examined    = base.patterns_examined;
  result.work_exhausted       = base.work_exhausted;
  result.reason               = base.reason;
  result.prior_cut_rejections = base.prior_cut_rejections;
  if (!base.geometry) {
    return result;
  }
  if (!prepare_escapes()) {
    return result;
  }
  result.candidates.push_back(std::move(*base.geometry));
  if (request.compare_layers) {
    for (const auto& layer : profile_.signal_layers) {
      if (result.patterns_examined >= request.limits.patterns || result.work_exhausted) {
        break;
      }
      auto lifted = propose_aligned_layer(net,
                                          result.candidates.front(),
                                          layer,
                                          {0, request.limits.patterns - result.patterns_examined, request.limits.work});
      result.patterns_examined += lifted.patterns_examined;
      result.work_exhausted    |= lifted.work_exhausted;
      if (lifted.geometry) {
        result.candidates.push_back(std::move(*lifted.geometry));
      }
    }
  }
  // Filter after constructing layer alternatives: a congested baseline must
  // not prevent trying a cleaner upper layer with the same endpoint centers.
  // The screen records each candidate's exposure, so it must not run as a
  // (non-mutating) erase_if predicate.
  std::string access_rejection;
  bool        rejected_parallel = false;
  const auto  rejected          = [&](Signal_route_geometry& candidate) {
    if (expired()) {
      result.work_exhausted = true;
      return true;
    }
    if (auto error = check_prior_cuts(candidate, request.prior_vias, request.limits.work); !error.empty()) {
      result.work_exhausted       |= exhausted();
      result.prior_cut_rejections += !result.work_exhausted;
      access_rejection             = std::move(error);
      return true;
    }
    if (auto error = check_domain(net, candidate, request.prior_vias); !error.empty()) {
      access_rejection = std::move(error);
      return true;
    }
    const auto shapes = proposal_shapes(net, candidate.paths, &candidate.nondefault_rules);
    const auto access = escapes->check(shapes, net.name, expired);
    if (!access.legal) {
      result.work_exhausted |= exhausted();
      access_rejection  = access.reason;
      return true;
    }
    for (const auto& shape : shapes) {
      const auto layer = tech_.layers.find(shape.layer);
      if (layer == tech_.layers.end()) {
        continue;  // Via cuts have no parallel wire coupling.
      }
      const bool   horizontal = layer->second.direction == "HORIZONTAL";
      const auto&  r          = shape.rect;
      const double lo = horizontal ? r.xl : r.yl, hi = horizontal ? r.xh : r.yh;
      const double side_lo = horizontal ? r.yl : r.xl, side_hi = horizontal ? r.yh : r.xh;
      const double width = side_hi - side_lo;
      if (width <= 0 || hi - lo < 4 * width) {
        continue;  // Short via pads are not long parallel runs.
      }
      for (auto id : occupancy_.query(shape.layer, r, static_cast<int64_t>(std::ceil(2 * width)), net.name)) {
        if (expired()) {
          result.work_exhausted = true;
          return true;
        }
        const auto   neighbor = occupancy_.at(id);
        const auto&  n        = neighbor.shape.rect;
        const double nlo = horizontal ? n.xl : n.yl, nhi = horizontal ? n.xh : n.yh;
        const double nslo = horizontal ? n.yl : n.xl, nshi = horizontal ? n.yh : n.xh;
        const double overlap = std::min(hi, nhi) - std::max(lo, nlo);
        const double gap     = std::max(nslo - side_hi, side_lo - nshi);
        if (overlap <= 0 || gap <= 0 || gap > 2 * width || nhi - nlo < 4 * (nshi - nslo)) {
          continue;
        }
        candidate.parallel_exposure += overlap / gap;
      }
    }
    const bool reject  = !request.try_hard && candidate.parallel_exposure > request.max_parallel_exposure;
    rejected_parallel |= reject;
    return reject;
  };
  std::vector<Signal_route_geometry> accepted;
  for (auto& candidate : result.candidates) {
    if (!rejected(candidate)) {
      accepted.push_back(std::move(candidate));
    }
  }
  result.candidates = std::move(accepted);
  if (result.candidates.empty()) {
    if (result.work_exhausted) {
      result.reason = "route acceptance check work budget";
    } else if (!access_rejection.empty()) {
      result.reason = access_rejection;
    } else if (rejected_parallel) {
      result.reason = "long parallel foreign metal exposure exceeds limit";
    }
  }
  return result;
}
Signal_route_probe Signal_router::probe_route(const ph::Net& net, const Signal_route_request& request) const {
  auto               proposals = try_route(net, request);
  Signal_route_probe result;
  result.access_examined   = proposals.access_examined;
  result.patterns_examined = proposals.patterns_examined;
  result.work_exhausted    = proposals.work_exhausted;
  result.budget_exhausted  = result.work_exhausted || proposals.reason.find("budget") != std::string::npos;
  result.reason            = std::move(proposals.reason);
  if (proposals.candidates.empty()) {
    return result;
  }
  const auto& candidate = proposals.candidates.front();
  // Span construction validates its vias/trunk incrementally. A predicate
  // must also certify the complete net before reporting a routing witness.
  if (request.straight_span && !request.corridor) {
    auto context_net = net;
    // Reused via paths are intentionally absent from the returned proposal.
    // The complete witness includes the caller's exact retained instances.
    try {
      for (const auto& p : request.prior_vias) {
        if (request.limits.work.spend()) {
          result.work_exhausted = result.budget_exhausted = true;
          result.reason                                   = "route connectivity work budget";
          return result;
        }
        const auto shapes = ph::via_geometry(tech_, frame_, p.via);
        const auto layer  = std::find_if(tech_.routing_layers.begin(), tech_.routing_layers.end(), [&](const auto& name) {
          return std::any_of(shapes.begin(), shapes.end(), [&](const auto& shape) { return shape.layer == name; });
        });
        if (layer == tech_.routing_layers.end()) {
          result.reason = "prior via has no routing layer";
          return result;
        }
        auto path                                  = ph::via_path(*layer, p.x, p.y, p.via.name);
        std::get<ph::Route_via>(path.steps.back()) = p.via;
        context_net.wires.push_back({"FIXED", {std::move(path)}});
      }
    } catch (const std::exception& e) {
      result.reason = std::string("route prior connectivity: ") + e.what();
      return result;
    }
    const auto connected = connectivity(context_net, candidate.paths);
    if (!connected.connected) {
      result.reason = connected.reason;
      return result;
    }
  }
  if (request.limits.work.spend()) {
    result.work_exhausted = result.budget_exhausted = true;
    result.reason                                   = "route work budget";
    return result;
  }
  result.routable = true;
  result.corridor = candidate.straight_corridor;
  return result;
}
Signal_route_trial Signal_router::propose_simple(const ph::Net& net, const Signal_route_limits& limits) const {
  // Small fanout is the latency-sensitive try-route case. Bound the common-track
  // search and avoid the Cartesian product of accesses and all intervening trunks.
  auto span = propose_span(net, {limits.access_candidates / 2, std::min(size_t{8}, limits.patterns), limits.work});
  if (span.geometry || span.work_exhausted || span.patterns_examined >= limits.patterns) {
    return span;
  }
  auto pattern = propose_pattern_impl(
      net,
      {limits.access_candidates - span.access_examined, limits.patterns - span.patterns_examined, limits.work},
      true);
  pattern.access_examined   += span.access_examined;
  pattern.patterns_examined += span.patterns_examined;
  return pattern;
}
Signal_route_trial Signal_router::propose(const ph::Net& net, const Signal_route_limits& limits,
                                          std::span<const Signal_route_via> prior, const Pin_escape_guard* guard) const {
  Signal_route_trial result;
  constexpr size_t   stages = 3;
  for (size_t i = 0; i < stages; ++i) {
    if (result.geometry || result.work_exhausted) {
      break;
    }
    const auto remaining_stages = stages - i;
    // Reserve work and access enumeration for every remaining strategy. Any
    // unused allowance carries forward; the net's total limits never grow.
    const auto work             = (limits.patterns - result.patterns_examined) / remaining_stages;
    const auto access           = (limits.access_candidates - result.access_examined) / remaining_stages;
    auto       slice            = limits;  // the caller's limits (maze_labels included), with this stage's share of work
    slice.access_candidates     = access;
    slice.patterns              = work;
    auto next                   = i == 0   ? (guard ? propose_span_impl(net, slice, nullptr, guard) : propose_span(net, slice))
                                  : i == 1 ? propose_pattern(net, slice)
                                           : propose_maze(net, slice, prior);
    if (i != 2 && next.geometry) {
      if (auto error = check_prior_cuts(*next.geometry, prior, limits.work); !error.empty()) {
        next.geometry.reset();
        next.reason                = std::move(error);
        next.work_exhausted       |= limits.work.exhausted();
        next.prior_cut_rejections += !next.work_exhausted;
      }
    }
    if (i != 2 && next.geometry && guard) {  // an access-damaging span/pattern candidate: try the remaining strategies
      const auto expired = [&] { return limits.work.spend(); };
      const auto verdict
          = guard->check(proposal_shapes(net, next.geometry->paths, &next.geometry->nondefault_rules), net.name, expired);
      if (!verdict.legal) {
        next.geometry.reset();
        next.reason          = "escape: " + verdict.reason;
        next.work_exhausted |= limits.work.exhausted();
      }
    }
    next.access_examined      += result.access_examined;
    next.patterns_examined    += result.patterns_examined;
    next.prior_cut_rejections += result.prior_cut_rejections;
    result                     = std::move(next);
  }
  return result;
}
Signal_route_trial Signal_router::propose_aligned(const ph::Net& net, const ph::Shape& corridor,
                                                  const Signal_route_limits& limits) const {
  auto direct = propose_straight(net, corridor, limits);
  if (direct.geometry || direct.work_exhausted || net.connections.size() != 2 || corridor.layer != profile_.access.escape
      || direct.patterns_examined >= limits.patterns) {
    return direct;
  }
  auto result
      = propose_span_impl(net, {limits.access_candidates, limits.patterns - direct.patterns_examined, limits.work}, &corridor);
  result.patterns_examined += direct.patterns_examined;
  return result;
}
Signal_route_trial Signal_router::propose_aligned_layer(const ph::Net& net, const Signal_route_geometry& aligned,
                                                        const std::string& target, const Signal_route_limits& limits) const {
  Signal_route_trial out;
  const Stage_trial  stage{out, limits.work};
  if (stage.expired()) {
    return out;
  }
  if (!ph::unrouted_signal(net) || net.connections.size() != 2 || aligned.endpoints.size() != 2) {
    return stage.fail("layer lift requires an unwired aligned two-pin signal");
  }
  const auto& a          = aligned.endpoints[0];
  const auto& b          = aligned.endpoints[1];
  const bool  horizontal = a.y == b.y;
  if ((a.x == b.x) == horizontal) {
    return stage.fail("layer lift requires distinct aligned endpoints");
  }
  const auto end = std::find(tech_.routing_layers.begin(), tech_.routing_layers.end(), target);
  if (end == tech_.routing_layers.end() || !profile_.allows(target)) {
    return stage.fail("unsupported lift layer");
  }
  const auto start = std::find(tech_.routing_layers.begin(), tech_.routing_layers.end(), a.escape.layer);
  if (start >= end || b.escape.layer != a.escape.layer
      || tech_.layers.at(target).direction != (horizontal ? "HORIZONTAL" : "VERTICAL")) {
    return stage.fail("lift must preserve trunk direction");
  }
  const auto grid_dbu = ph::explicit_manufacturing_grid_dbu(tech_, frame_.dbu);
  if (!grid_dbu) {
    return stage.fail("unsupported manufacturing grid");
  }
  const double          grid = *grid_dbu;
  Signal_route_geometry trial;
  trial.endpoints = aligned.endpoints;
  std::vector<ph::Shape> metal;
  struct Via {
    std::string name, lower;
    int64_t     x, y;
  };
  std::vector<Via> vias;
  for (const auto& point : trial.endpoints) {
    if (!point.via.empty()) {
      vias.push_back({point.via, profile_.access.pin, point.x, point.y});
    }
  }
  std::array<std::vector<ph::Shape>, 2> landings;
  for (auto layer = start; layer <= end; ++layer) {
    if (stage.expired()) {
      return out;
    }
    if (!rules_.clearance(*layer)) {
      return stage.fail("unsupported lift rules");
    }
    const auto&  definition = tech_.layers.at(*layer);
    const auto   nominal    = ph::wire_width_dbu(definition, frame_.dbu);
    const double area       = definition.rules.area * frame_.dbu * frame_.dbu;
    if (!nominal || *nominal % (2 * *grid_dbu) || !std::isfinite(area) || area < 0
        || (definition.direction != "HORIZONTAL" && definition.direction != "VERTICAL")) {
      return stage.fail("unsupported lift dimensions");
    }
    const double width = *nominal;
    const bool   h     = definition.direction == "HORIZONTAL";
    double       half  = ph::min_area_half_length(width, area, grid);
    for (const auto& size : definition.rules.min_size) {
      half = std::max(half, std::ceil(std::max(size[0], size[1]) * frame_.dbu / (2 * grid)) * grid);
    }
    for (size_t i = 0; i < 2; ++i) {
      const auto& point = trial.endpoints[i];
      ph::Shape   shape{
          *layer,
          h ? ph::Rect{     point.x - half, point.y - width / 2,      point.x + half, point.y + width / 2}
            : ph::Rect{point.x - width / 2,      point.y - half, point.x + width / 2,      point.y + half}
      };
      if (layer == start && !point.via.empty()) {
        shape.rect = shape.rect.hull(point.escape.rect);
      }
      if (layer == end) {
        if (h) {
          shape.rect.xl = std::min(a.x, b.x) - half;
          shape.rect.xh = std::max(a.x, b.x) + half;
        } else {
          shape.rect.yl = std::min(a.y, b.y) - half;
          shape.rect.yh = std::max(a.y, b.y) + half;
        }
      }
      if (!rules_.rectangle(shape).legal || !frame_.die.contains(shape.rect)) {
        return stage.fail("illegal lift landing");
      }
      for (auto id : occupancy_.query(*layer, shape.rect, *rules_.clearance(*layer), net.name)) {
        if (stage.expired()) {
          return out;
        }
        if (!rules_.spacing(shape, occupancy_.at(id).shape).legal) {
          return stage.fail("blocked lift landing");
        }
      }
      landings[i].push_back(shape);
      if (layer != end || i == 0) {
        metal.push_back(shape);
      }
    }
  }
  for (size_t i = 0; i < 2; ++i) {
    for (size_t l = 0; l + 1 < landings[i].size(); ++l) {
      bool found = false;
      for (const auto& [name, definition] : tech_.vias) {
        if (stage.expired()) {
          return out;
        }
        if (!definition.unsupported.empty() || definition.shapes.size() != 3) {
          continue;
        }
        bool lower = false, upper = false;
        for (const auto& s : definition.shapes) {
          lower |= s.layer == landings[i][l].layer;
          upper |= s.layer == landings[i][l + 1].layer;
        }
        if (!lower || !upper) {
          continue;
        }
        if (out.patterns_examined >= limits.patterns) {
          return stage.fail("lift pattern budget");
        }
        ++out.patterns_examined;
        const auto& point = trial.endpoints[i];
        if (ph::check_signal_via(tech_,
                                 frame_,
                                 rules_,
                                 occupancy_,
                                 {name},
                                 point.x,
                                 point.y,
                                 {landings[i][l], landings[i][l + 1]},
                                 net.name)
                .legal) {
          vias.push_back({name, landings[i][l].layer, point.x, point.y});
          found = true;
          break;
        }
      }
      if (!found) {
        return stage.fail("no legal endpoint via stack");
      }
    }
  }
  for (size_t i = 0; i < metal.size(); ++i) {
    const auto& shape = metal[i];
    for (size_t j = 0; j < i; ++j) {
      if (metal[j].layer == shape.layer && !rules_.spacing(shape, metal[j]).legal) {
        return stage.fail("lift self spacing");
      }
    }
    add_wire(trial, shape);
  }
  ph::Signal_cut_set cuts(tech_, frame_);
  for (const auto& via : vias) {
    trial.paths.push_back(ph::via_path(via.lower, via.x, via.y, via.name));
    if (!cuts.add({via.name}, via.x, via.y)) {
      return stage.fail("lift cut spacing");
    }
  }
  const auto connected = connectivity(net, trial.paths);
  if (!connected.connected) {
    return stage.fail(connected.reason);
  }
  if (stage.expired()) {
    return out;
  }
  trial.vias   = vias.size();
  if (auto error = check_domain(net, trial); !error.empty()) {
    return stage.fail(std::move(error));
  }
  out.geometry = std::move(trial);
  return out;
}
Signal_route_trial Signal_router::propose_straight(const ph::Net& net, const ph::Shape& corridor,
                                                   const Signal_route_limits& limits) const {
  Signal_route_trial out;
  const Stage_trial  stage{out, limits.work};
  if (stage.expired()) {
    return out;
  }
  if (!limits.patterns) {
    return stage.fail("pattern budget");
  }
  if (domain_ && !signal_domain_wire(*domain_, tech_, frame_, corridor)) {
    return stage.fail("straight corridor outside route domain");
  }
  if (!ph::unrouted_signal(net) || net.connections.size() != 2) {
    return stage.fail("straight route requires an unwired two-pin signal net");
  }
  const auto layer     = tech_.layers.find(corridor.layer);
  const auto clearance = rules_.clearance(corridor.layer);
  if (layer == tech_.layers.end() || !clearance) {
    return stage.fail("unsupported straight-route layer");
  }
  const bool horizontal = layer->second.direction == "HORIZONTAL";
  if (!horizontal && layer->second.direction != "VERTICAL") {
    return stage.fail("missing route direction");
  }
  const double half = layer->second.width * frame_.dbu / 2;
  const auto&  r    = corridor.rect;
  const double x1   = horizontal ? r.xl + half : (r.xl + r.xh) / 2;
  const double y1   = horizontal ? (r.yl + r.yh) / 2 : r.yl + half;
  const double x2   = horizontal ? r.xh - half : x1;
  const double y2   = horizontal ? y1 : r.yh - half;
  for (double v : {x1, y1, x2, y2}) {
    if (!std::isfinite(v) || std::abs(v) > double(std::numeric_limits<int32_t>::max()) || std::abs(v - std::round(v)) > 1e-6) {
      return stage.fail("straight-route endpoint is not integral DBU");
    }
  }
  if (x2 < x1 || y2 < y1 || (x1 == x2 && y1 == y2)) {
    return stage.fail("empty straight route");
  }
  Signal_route_geometry geometry;
  geometry.straight_corridor = corridor;
  geometry.paths.push_back({
      corridor.layer,
      {},
      {},
      {ph::Route_point{std::llround(x1), std::llround(y1), {}}, ph::Route_point{std::llround(x2), std::llround(y2), {}}}
  });
  const auto shapes = proposal_shapes(net, geometry.paths);
  if (shapes.size() != 1) {
    return stage.fail("straight route must have one metal rectangle");
  }
  ++out.patterns_examined;
  const auto rule = rules_.rectangle(shapes.front());
  if (!rule.legal) {
    return stage.fail(rule.reason);
  }
  for (auto id : occupancy_.query(corridor.layer, shapes.front().rect, *clearance, net.name)) {
    if (stage.expired()) {
      return out;
    }
    const auto check = rules_.spacing(shapes.front(), occupancy_.at(id).shape);
    if (!check.legal) {
      return stage.fail(check.reason);
    }
  }
  // Associate each endpoint with its actual transformed LEF pin, independent
  // of net connection order. Geometry alone does not establish RC pin identity.
  std::set<size_t>                               used;
  const std::array<std::pair<double, double>, 2> points{
      {{x1, y1}, {x2, y2}}
  };
  for (const auto& pin : net.connections) {
    const auto cell = components_->find(pin.instance);
    if (pin.instance == "PIN" || cell == components_->end()) {
      return stage.fail("non-cell straight-route endpoint");
    }
    const auto& c     = *cell->second;
    const auto& m     = tech_.macros.at(c.macro);
    const auto  found = m.pins.find(pin.pin);
    if (found == m.pins.end()) {
      return stage.fail("unknown straight-route pin");
    }
    bool matched = false;
    for (size_t i = 0; i < points.size() && !matched; ++i) {
      if (used.contains(i)) {
        continue;
      }
      for (const auto& shape : found->second.shapes) {
        if (shape.layer != corridor.layer) {
          continue;
        }
        const auto pin_rect = ph::placed_rect(m, c.place, frame_.dbu, shape.rect);
        const auto [x, y]   = points[i];
        if (x < pin_rect.xl || x > pin_rect.xh || y < pin_rect.yl || y > pin_rect.yh) {
          continue;
        }
        geometry.endpoints.push_back({std::llround(x), std::llround(y), {}, corridor, corridor.layer});
        used.insert(i);
        matched = true;
        break;
      }
    }
    if (!matched) {
      return stage.fail("straight-route endpoint misses its pin");
    }
  }
  const auto connected = connectivity(net, geometry.paths);
  if (!connected.connected) {
    return stage.fail(connected.reason);
  }
  geometry.wire_length_um                       = (x2 - x1 + y2 - y1) / frame_.dbu;
  geometry.layer_wire_length_um[corridor.layer] = geometry.wire_length_um;
  if (auto error = check_domain(net, geometry); !error.empty()) {
    return stage.fail(std::move(error));
  }
  out.geometry                                  = std::move(geometry);
  return out;
}

Signal_route_trial Signal_router::propose_span(const ph::Net& net, const Signal_route_limits& limits) const {
  return propose_span_impl(net, limits, nullptr);
}
Signal_route_trial Signal_router::propose_span_impl(const ph::Net& net, const Signal_route_limits& limits,
                                                    const ph::Shape* corridor, const Pin_escape_guard* escapes,
                                                    std::vector<Signal_route_geometry>* candidates, size_t max_candidates) const {
  Signal_route_trial out;
  const Stage_trial  stage{out, limits.work};
  if (stage.expired()) {
    return out;
  }
  if (!net.wires.empty()) {
    return stage.fail("net already has wiring");
  }
  if (!ph::unrouted_signal(net)) {
    return stage.fail("not a multi-terminal signal net");
  }
  if (!profile_.allows(profile_.access.escape)) {
    return stage.fail("access layer excluded by routing profile");
  }
  const auto clearance = rules_.clearance(profile_.access.escape);
  if (!clearance || !tech_.layers.contains(profile_.access.escape) || !tech_.cut_layers.contains(profile_.access.cut)) {
    return stage.fail("unsupported " + profile_.access.escape + "/" + profile_.access.cut + " rules");
  }
  if (tech_.layers.at(profile_.access.escape).direction != "HORIZONTAL") {
    return stage.fail(profile_.access.escape + " span requires a horizontal layer");
  }
  const auto escape_width = ph::wire_width_dbu(tech_.layers.at(profile_.access.escape), frame_.dbu);
  if (!escape_width) {
    return stage.fail("unsupported signal width");
  }
  const double wire_width = *escape_width;
  if (corridor
      && (corridor->layer != profile_.access.escape || !rules_.rectangle(*corridor).legal
          || corridor->rect.yh - corridor->rect.yl != wire_width)) {
    return stage.fail("invalid aligned " + profile_.access.escape + " corridor");
  }
  std::set<std::pair<std::string, std::string>>  pins;
  std::vector<std::vector<ph::Pin_access_point>> accesses;
  std::set<int64_t>                              common_tracks;
  for (const auto& connection : net.connections) {
    if (stage.expired()) {
      return out;
    }
    const auto cell = components_->find(connection.instance);
    if (cell == components_->end() || !pins.emplace(connection.instance, connection.pin).second) {
      return stage.fail("non-cell or duplicate endpoint");
    }
    if (out.access_examined >= limits.access_candidates) {
      return stage.fail("pin-access budget");
    }
    auto result = endpoint_access(*cell->second, connection.pin, net, limits, out);
    if (stage.expired()) {
      return out;
    }
    if (result.points.empty()) {
      return stage.fail(result.exhausted ? "pin-access budget" : "pin has no legal access");
    }
    std::set<int64_t> tracks;
    std::erase_if(result.points, [&](const auto& p) {
      if (p.escape.layer != profile_.access.escape || p.escape.rect.yh - p.escape.rect.yl != wire_width) {
        return true;
      }
      return corridor
             && (p.escape.rect.xl < corridor->rect.xl || p.escape.rect.xh > corridor->rect.xh
                 || p.escape.rect.yl != corridor->rect.yl || p.escape.rect.yh != corridor->rect.yh);
    });
    for (const auto& p : result.points) {
      tracks.insert(p.y);
    }
    if (accesses.empty()) {
      common_tracks = std::move(tracks);
    } else {
      std::erase_if(common_tracks, [&](int64_t y) { return !tracks.contains(y); });
    }
    if (common_tracks.empty()) {
      return stage.fail("no common " + profile_.access.escape + " track");
    }
    accesses.push_back(std::move(result.points));
  }
  int64_t cut_spacing;
  try {
    cut_spacing = ph::signal_cut_spacing(tech_.cut_layers.at(profile_.access.cut), frame_.dbu);
  } catch (const std::invalid_argument& error) {
    return stage.fail(error.what());
  }
  std::map<std::string, std::vector<ph::Shape>> via_shapes;
  ph::Floorplan                                 via_frame;
  via_frame.dbu = frame_.dbu;
  for (auto y : common_tracks) {
    std::vector<std::vector<const ph::Pin_access_point*>> options;
    for (const auto& pin : accesses) {
      options.emplace_back();
      for (const auto& point : pin) {
        if (point.y == y) {
          options.back().push_back(&point);
        }
      }
    }
    std::vector<size_t> choice(options.size(), 0);
    bool                more = true;
    while (more) {
      if (stage.expired()) {
        return out;
      }
      if (out.patterns_examined >= limits.patterns) {
        return stage.fail("pattern budget");
      }
      ++out.patterns_examined;
      Signal_route_geometry                               trial;
      std::set<std::tuple<int64_t, int64_t, std::string>> unique_vias;
      std::vector<ph::Rect>                               cuts;
      ph::Rect                                            span = options[0][choice[0]]->escape.rect;
      for (size_t i = 0; i < choice.size(); ++i) {
        const auto& p = *options[i][choice[i]];
        trial.endpoints.push_back(p);
        span.xl = std::min(span.xl, p.escape.rect.xl);
        span.xh = std::max(span.xh, p.escape.rect.xh);
        if (!unique_vias.emplace(p.x, p.y, p.via).second) {
          continue;
        }
        trial.paths.push_back(ph::via_path(profile_.access.pin, p.x, p.y, p.via));
        if (!via_shapes.contains(p.via)) {
          via_shapes[p.via] = ph::via_geometry(tech_, via_frame, {p.via});
        }
        for (const auto& shape : via_shapes.at(p.via)) {
          if (shape.layer == profile_.access.cut) {
            cuts.push_back(shape.rect.translated(p.x, p.y));
          }
        }
      }
      bool legal = rules_.rectangle({profile_.access.escape, span}).legal
                   && (!domain_ || signal_domain_wire(*domain_, tech_, frame_, {profile_.access.escape, span}));
      if (legal) {
        for (auto id : occupancy_.query(profile_.access.escape, span, *clearance, net.name)) {
          if (stage.expired()) {
            return out;
          }
          if (!rules_.spacing({profile_.access.escape, span}, occupancy_.at(id).shape).legal) {
            legal = false;
            break;
          }
        }
      }
      // New endpoint vias must also satisfy cut spacing against each other,
      // including vias on this same net. Access already checked existing cuts.
      std::sort(cuts.begin(), cuts.end(), [](const auto& a, const auto& b) { return a.xl < b.xl; });
      std::vector<ph::Rect> active;
      if (legal) {
        for (const auto& cut : cuts) {
          if (stage.expired()) {
            return out;
          }
          std::erase_if(active, [&](const auto& old) { return old.xh + cut_spacing < cut.xl; });
          for (const auto& old : active) {
            if (ph::violates_cut_spacing(old, cut, cut_spacing, tech_.clearance_measure)) {
              legal = false;
              break;
            }
          }
          if (!legal) {
            break;
          }
          active.push_back(cut);
        }
      }
      if (legal) {
        add_wire(trial, {profile_.access.escape, span});
        trial.vias              = unique_vias.size();
        trial.straight_corridor = ph::Shape{profile_.access.escape, span};
        if (stage.expired()) {
          return out;
        }
        bool preserves_access = true;
        if (auto error = check_domain(net, trial); !error.empty()) {
          out.reason       = std::move(error);
          preserves_access = false;
        }
        if (escapes) {
          const auto access = escapes->check(proposal_shapes(net, trial.paths), net.name, [&] { return stage.expired(); });
          preserves_access  &= access.legal;
          if (!preserves_access) {
            out.reason = access.reason;
          }
        }
        if (preserves_access) {
          if (candidates) {
            candidates->push_back(std::move(trial));
            if (candidates->size() >= max_candidates) {
              return out;
            }
            break;  // expose another track before variants of the same span
          }
          out.geometry = std::move(trial);
          return out;
        }
      }
      // Iterative Cartesian enumeration avoids recursion depth depending on
      // net fanout. Work and wall-clock limits bound unsuccessful exploration.
      more = false;
      for (size_t i = 0; i < choice.size(); ++i) {
        if (++choice[i] < options[i].size()) {
          more = true;
          break;
        }
        choice[i] = 0;
      }
    }
  }
  return out.reason.empty() && (!candidates || candidates->empty()) ? stage.fail(profile_.access.escape + " span blocked") : out;
}

Signal_route_proposals Signal_router::propose_spans(const ph::Net& net, const Signal_route_limits& limits,
                                                    size_t max_candidates) const {
  if (!max_candidates) {
    throw std::invalid_argument("span candidate limit must be positive");
  }
  Signal_route_proposals result;
  const auto             trial = propose_span_impl(net, limits, nullptr, pin_escapes_, &result.candidates, max_candidates);
  result.access_examined       = trial.access_examined;
  result.patterns_examined     = trial.patterns_examined;
  result.work_exhausted        = trial.work_exhausted;
  result.reason                = trial.reason;
  return result;
}

Signal_route_trial Signal_router::propose_pattern(const ph::Net& net, const Signal_route_limits& limits) const {
  return propose_pattern_impl(net, limits, false);
}
Signal_route_trial Signal_router::propose_pattern_impl(const ph::Net& net, const Signal_route_limits& limits, bool simple) const {
  Signal_route_trial out;
  const Stage_trial  stage{out, limits.work};
  if (stage.expired()) {
    return out;
  }
  if (!ph::unrouted_signal(net)) {
    return stage.fail("not an unwired multi-pin signal net");
  }
  std::set<std::pair<std::string, std::string>> pins;
  for (const auto& pin : net.connections) {
    if (!pins.emplace(pin.instance, pin.pin).second) {
      return stage.fail("duplicate endpoint");
    }
  }
  if (!profile_.allows(profile_.access.escape) || !profile_.allows(profile_.branch_layer)) {
    return stage.fail("pattern layers excluded by routing profile");
  }
  if (!rules_.clearance(profile_.access.escape) || !rules_.clearance(profile_.branch_layer)) {
    return stage.fail("unsupported " + profile_.access.escape + "/" + profile_.branch_layer + " rules");
  }
  if (tech_.layers.at(profile_.access.escape).direction != "HORIZONTAL"
      || tech_.layers.at(profile_.branch_layer).direction != "VERTICAL") {
    return stage.fail(profile_.access.escape + "/" + profile_.branch_layer + " pattern requires horizontal/vertical layers");
  }
  std::vector<ph::Pin_access_result> accesses(net.connections.size());
  for (size_t i = 0; i < accesses.size(); ++i) {
    const auto cell = components_->find(net.connections[i].instance);
    if (cell == components_->end()) {
      return stage.fail("non-cell endpoint");
    }
    if (out.access_examined >= limits.access_candidates) {
      return stage.fail("pin-access budget");
    }
    accesses[i] = endpoint_access(*cell->second, net.connections[i].pin, net, limits, out);
    if (stage.expired()) {
      return out;
    }
    if (accesses[i].points.empty()) {
      return stage.fail("pin has no legal access");
    }
  }
  std::set<int64_t> xs;
  if (simple) {
    // Keep one deterministic legal access per pin. Endpoint X coordinates give
    // exactly the two L orientations for a two-pin net; for larger nets these
    // are shared vertical spines with merged horizontal branches.
    for (const auto& access : accesses) {
      const auto x = access.points.front().x;
      for (const auto& track : frame_.tracks) {
        if (track.layer == profile_.branch_layer && track.axis == "X" && track.supported()) {
          const auto [first, last] = track.index_range(double(x), double(x));
          if (first <= last) {
            xs.insert(x);
          }
        }
      }
    }
  } else {
    // Only real branch-layer track locations are enumerated. Trunks stay within the
    // endpoints' X span; expanded-box detours belong to the bounded maze stage.
    int64_t xmin = INT64_MAX, xmax = INT64_MIN;
    for (const auto& a : accesses) {
      for (const auto& p : a.points) {
        xmin = std::min(xmin, p.x);
        xmax = std::max(xmax, p.x);
      }
    }
    for (const auto& t : frame_.tracks) {
      if (t.layer != profile_.branch_layer || t.axis != "X") {
        continue;
      }
      if (!t.supported()) {
        return stage.fail("unsupported " + profile_.branch_layer + " tracks");
      }
      const auto [first, last] = t.index_range(double(xmin), double(xmax));
      for (auto i = first; i <= last; ++i) {
        if (stage.expired()) {
          return out;
        }
        if (xs.size() >= limits.patterns) {
          break;
        }
        xs.insert(t.start + i * t.step);
      }
    }
  }
  const auto escape_width = ph::wire_width_dbu(tech_.layers.at(profile_.access.escape), frame_.dbu);
  const auto branch_width = ph::wire_width_dbu(tech_.layers.at(profile_.branch_layer), frame_.dbu);
  if (domain_) {
    std::erase_if(xs, [&](auto x) { return !signal_domain_track(*domain_, tech_, profile_.branch_layer, x); });
  }
  if (!escape_width || !branch_width) {
    return stage.fail("unsupported signal width");
  }
  const double  width2 = *escape_width, width3 = *branch_width;
  ph::Floorplan via_frame;
  via_frame.dbu = frame_.dbu;
  for (const auto& [name, via] : tech_.vias) {
    if (stage.expired()) {
      return out;
    }
    if (!via.unsupported.empty() || via.shapes.size() != 3) {
      continue;
    }
    const auto       shapes = ph::via_geometry(tech_, via_frame, {name});
    const ph::Shape *m2 = nullptr, *m3 = nullptr, *cut = nullptr;
    for (const auto& s : shapes) {
      if (s.layer == profile_.access.escape) {
        m2 = &s;
      } else if (s.layer == profile_.branch_layer) {
        m3 = &s;
      } else if (s.layer == profile_.branch_cut) {
        cut = &s;
      }
    }
    if (!m2 || !m3 || !cut || m2->rect.yl != -width2 / 2 || m2->rect.yh != width2 / 2 || m3->rect.xl != -width3 / 2
        || m3->rect.xh != width3 / 2) {
      continue;
    }
    // Iterative access combinations keep stack usage independent of fanout.
    // One branch per escape-layer track avoids overlapping same-net rectangles and
    // duplicate branch-via cuts when several endpoints share that track.
    // Different endpoint-access combinations often produce the same branch
    // landing and trunk. Their via verdict is identical within this search:
    // the template, net owner, rules and occupancy are unchanged. Bound this
    // request-local cache so high-fanout searches cannot retain unbounded state.
    std::map<std::array<double, 10>, bool> via_checks;
    std::vector<size_t>                    choice(accesses.size(), 0);
    bool                                   more = true;
    while (more) {
      if (stage.expired()) {
        return out;
      }
      std::map<int64_t, ph::Shape> branches;
      Signal_route_geometry        seed;
      for (size_t i = 0; i < accesses.size(); ++i) {
        const auto& point = accesses[i].points[choice[i]];
        seed.endpoints.push_back(point);
        auto [it, inserted] = branches.emplace(point.y, point.escape);
        if (!inserted) {
          it->second.rect.xl = std::min(it->second.rect.xl, point.escape.rect.xl);
          it->second.rect.xh = std::max(it->second.rect.xh, point.escape.rect.xh);
        }
      }
      if (branches.size() > 1) {
        for (auto x : xs) {
          if (stage.expired()) {
            return out;
          }
          if (out.patterns_examined >= limits.patterns) {
            return stage.fail("pattern budget");
          }
          ++out.patterns_examined;
          auto      landings = branches;
          ph::Shape trunk{
              profile_.branch_layer,
              {x - width3 / 2, branches.begin()->first + m3->rect.yl, x + width3 / 2, branches.rbegin()->first + m3->rect.yh}
          };
          if (domain_ && !signal_domain_wire(*domain_, tech_, frame_, trunk)) {
            continue;
          }
          bool legal = true;
          for (auto& [y, landing] : landings) {
            if (stage.expired()) {
              return out;
            }
            landing.rect.xl = std::min(landing.rect.xl, x + m2->rect.xl);
            landing.rect.xh = std::max(landing.rect.xh, x + m2->rect.xh);
            if (domain_ && !signal_domain_wire(*domain_, tech_, frame_, landing)) {
              legal = false;
              break;
            }
            const std::array<double, 10> key{double(x),
                                             double(y),
                                             landing.rect.xl,
                                             landing.rect.yl,
                                             landing.rect.xh,
                                             landing.rect.yh,
                                             trunk.rect.xl,
                                             trunk.rect.yl,
                                             trunk.rect.xh,
                                             trunk.rect.yh};
            const auto                   cached = via_checks.find(key);
            const bool                   via_legal
                = cached != via_checks.end()
                      ? cached->second
                      : landing.rect.yh - landing.rect.yl == width2
                            && ph::check_signal_via(tech_, frame_, rules_, occupancy_, {name}, x, y, {landing, trunk}, net.name)
                                   .legal;
            if (cached == via_checks.end() && via_checks.size() < 1024) {
              via_checks.emplace(key, via_legal);
            }
            if (!via_legal) {
              legal = false;
              break;
            }
          }
          for (auto i = landings.begin(); legal && i != landings.end(); ++i) {
            for (auto j = landings.begin(); j != i; ++j) {
              if (stage.expired()) {
                return out;
              }
              if (!rules_.spacing(i->second, j->second).legal) {
                legal = false;
                break;
              }
            }
          }
          if (!legal) {
            continue;
          }
          auto                                                trial = seed;
          std::set<std::tuple<std::string, int64_t, int64_t>> vias;
          for (const auto& endpoint : trial.endpoints) {
            vias.emplace(endpoint.via, endpoint.x, endpoint.y);
          }
          for (const auto& [y, landing] : landings) {
            vias.emplace(name, x, y);
          }
          ph::Signal_cut_set cuts(tech_, frame_);
          for (const auto& [vname, vx, vy] : vias) {
            if (stage.expired()) {
              return out;
            }
            trial.paths.push_back(ph::via_path(vname == name ? profile_.access.escape : profile_.access.pin, vx, vy, vname));
            legal = legal && cuts.add({vname}, vx, vy);
          }
          if (!legal) {
            continue;
          }
          for (const auto& [y, landing] : landings) {
            add_wire(trial, landing);
          }
          add_wire(trial, trunk);
          trial.vias           = vias.size();
          const auto connected = connectivity(net, trial.paths);
          if (stage.expired()) {
            return out;
          }
          if (connected.connected) {
            if (auto error = check_domain(net, trial); !error.empty()) {
              out.reason = std::move(error);
              continue;
            }
            out.geometry = std::move(trial);
            return out;
          }
        }
      }
      more = false;
      for (size_t i = choice.size(); !simple && i-- > 0;) {
        if (++choice[i] < accesses[i].points.size()) {
          more = true;
          break;
        }
        choice[i] = 0;
      }
    }
  }
  return stage.fail("no legal " + profile_.access.escape + "/" + profile_.branch_layer + " pattern");
}
}  // namespace livehd::placement
