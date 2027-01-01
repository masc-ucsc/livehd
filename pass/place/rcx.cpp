// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <iomanip>
#include <limits>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <utility>

#include "core/diag.hpp"
#include "core/hash_util.hpp"
#include "inou/lefdef/routing_geometry.hpp"
#include "rcx_ordered.hpp"
#include "steiner_net.hpp"

namespace livehd::rcx {
namespace ph = physical;
namespace pl = placement;

ph::Rc_net predict(const ph::Unplaced_wire& wire, double metal_um, const std::string& driver, std::span<const std::string> sinks,
                   std::span<const double> way_um) {
  const auto count = sinks.size();
  if (!count || !(metal_um >= 0) || (!way_um.empty() && way_um.size() != count)) {
    throw std::invalid_argument("RC prediction needs a sink and nonnegative length");
  }
  const auto& share = wire.sharing;
  if (share.pins < 0 || share.pins > 1) {
    throw std::invalid_argument("a passive SPEF requires wire_fit.k_other in [0,1]");
  }
  if (count > 1 && share.pins > 0 && share.metal > .5 * share.pins) {
    throw std::invalid_argument("a passive branch requires wire_fit.k_branch <= k_other/2");
  }
  ph::Rc_net out;
  out.driver = driver;
  out.wire_length_um = metal_um;
  std::vector<size_t> order(count);
  std::iota(order.begin(), order.end(), size_t{0});
  if (!way_um.empty()) {
    std::ranges::stable_sort(order, {}, [&](size_t i) { return way_um[i]; });
  }
  // The trunk goes on to the reader with the longest way. One with a shorter way leaves it earlier.
  unsigned end = 0;
  double trunk = 0;
  out.nodes.push_back({driver, 0});
  for (const auto i : order) {
    const double way = way_um.empty() ? metal_um / share.ways(count) : way_um[i];
    const ph::Wire_trunk tree(wire.way_resistance(way, count), metal_um * wire.cap_ff_um, count, share);
    out.nodes.front().capacitance_ff = tree.driver_ff;
    if (tree.trunk_ohm > trunk) {
      out.edges.push_back({end, unsigned(out.nodes.size()), tree.trunk_ohm - std::exchange(trunk, tree.trunk_ohm)});
      end = unsigned(out.nodes.size());
      out.nodes.push_back({{}, 0});
    }
    out.edges.push_back({end, unsigned(out.nodes.size()), tree.branch_ohm});
    out.nodes.push_back({sinks[i], tree.reader_ff});
    if (i == order.back()) {
      out.nodes[end].capacitance_ff += tree.junction_ff;
    }
  }
  return out;
}

namespace {
// Physical snapshots use DEF identities. A DEF may also contain untimed
// power, tie and spare nets. Match by driver, independent of net order.
using Drivers = std::map<Pin_label, const ph::Rc_net*>;
Drivers index(const ph::Parasitics& rc) {
  Drivers out;
  for (const auto& net : rc.nets) {
    if (!out.emplace(net.driver, &net).second) {
      throw std::invalid_argument("duplicate RC driver " + net.driver);
    }
  }
  return out;
}
const ph::Rc_net* lookup(const Drivers& drivers, const ph::Net& net) {
  for (const auto& p : net.connections) {
    const auto found = drivers.find(Pin_label(p.instance, p.pin));
    if (found != drivers.end()) {
      return found->second;
    }
  }
  return nullptr;
}

// Preferred-direction tracks are exchangeable until DR. Of T tracks,
// layer l contributes t_l possible locations and 2*(t_l-1) ordered
// neighbouring positions. There is no adjacency across a layer boundary.
struct Cap_distribution {
  double ground = 0, mutual = 0;  // fF/um per wire, including both sides
};
class Track_caps {
public:
  Track_caps(const pl::Layer_capacity_grid& grid, const Early_rc& model) : model_(model) {
    for (const auto& layer : grid.layers) {
      Layer l{.grid = &layer};
      if (const auto* rule = rule_of(model, layer.name)) {
        const auto& last = rule->substrate.back();
        l.isolated = last.ground;
        for (int d = 1; d < std::numeric_limits<int16_t>::max() && d * rule->pitch - rule->width <= last.gap; ++d) {
          l.beside.push_back(Rules::sample(rule->substrate, d * rule->pitch - rule->width));
        }
        l.characterized = true;
      } else if (const auto k = model.layers.coupling_ff_um.find(layer.name); k != model.layers.coupling_ff_um.end()) {
        l.ground = k->second.first * model.cap_scale;
        l.adjacent = k->second.second * model.cap_scale;
      } else {
        const auto wire = model.layers.layers.find(layer.name);
        const double c = wire != model.layers.layers.end() && wire->second.c >= 0 ? wire->second.c * model.cap_scale : nominal(layer.horizontal);
        l.ground = c * .5;
        l.adjacent = c * .25;
      }
      layers_.push_back(std::move(l));
    }
  }
  // A wire in the tiles a and b, with `others` more wires on the tracks of its direction there.
  [[nodiscard]] Cap_distribution at(bool horizontal, int a, int b, double others = 0) const {
    int total = 0;
    for (const auto& layer : layers_) {
      if (horizontal == layer.grid->horizontal) {
        total += std::max<int>(0, std::min(layer.grid->tracks.at(a), layer.grid->tracks.at(b)));
      }
    }
    if (!total) {
      return {nominal(horizontal), 0};
    }
    Cap_distribution result;
    const auto occupied = total > 1 ? std::clamp(others / (total - 1), 0., 1.) : 0.;
    for (const auto& layer : layers_) {
      if (horizontal != layer.grid->horizontal) {
        continue;
      }
      const int tracks = std::min(layer.grid->tracks.at(a), layer.grid->tracks.at(b));
      if (tracks <= 0) {
        continue;
      }
      if (layer.characterized) {
        result.ground += 2 * tracks * layer.isolated * model_.cap_scale;
        // The nearest occupied track screens the ones behind it. Condition
        // on d-1 empty positions when drawing from the remaining tracks.
        double clear = 1;
        const int reach = std::min<int>(tracks - 1, layer.beside.size());
        for (int d = 1; d <= reach && clear > 0 && others > 0; ++d) {
          const auto& row = layer.beside[d - 1];
          const double probability = std::min(1., others / (total - d));
          const double weight = model_.cap_scale * 2 * (tracks - d) * clear * probability;
          result.ground += weight * (row.ground - layer.isolated);
          result.mutual += weight * row.mutual;
          clear *= 1 - probability;
        }
        continue;
      }
      result.ground += layer.ground * tracks;
      result.mutual += layer.adjacent * 2 * (tracks - 1) * occupied;
    }
    return {result.ground / total, result.mutual / total};
  }

private:
  struct Layer {
    const pl::Layer_capacity_grid::Layer* grid = nullptr;
    bool characterized = false;
    double isolated = 0;               // to ground on each side, with no neighbor in reach
    std::vector<Rules::Row> beside{};  // next to a wire 1, 2, .. tracks away, as far as such a wire counts
    double ground = 0, adjacent = 0;   // without a characterization
  };
  static const Rules::Layer* rule_of(const Early_rc& model, const std::string& name) {
    if (!model.rules) {
      return nullptr;
    }
    const auto it = model.rules->layers.find(name);
    return it != model.rules->layers.end() && it->second.pitch > 0 ? &it->second : nullptr;
  }
  [[nodiscard]] double nominal(bool horizontal) const { return horizontal ? model_.wire.horizontal_c : model_.wire.vertical_c; }

  const Early_rc& model_;
  std::vector<Layer> layers_;
};

// Directional Steiner demand in one tile, as fractions of a track.
// Average the two L bends equally where the tree has no bend point.
struct Run {
  size_t bin;  // tile * 2 + direction
  unsigned from, to;
  double length;
};
void add_runs(std::vector<Run>& runs, const pl::Layer_capacity_grid& grid, const ph::Rc_edge& edge, std::pair<int, int> a, std::pair<int, int> b) {
  const auto col = [&](int64_t x) { return std::clamp<int64_t>((x - grid.x0) / grid.tile_w, 0, grid.cols - 1); };
  const auto row = [&](int64_t y) { return std::clamp<int64_t>((y - grid.y0) / grid.tile_h, 0, grid.rows - 1); };
  const auto segment = [&](bool h, int64_t lo, int64_t hi, int64_t cross, double weight) {
    if (lo > hi) {
      std::swap(lo, hi);
    }
    while (lo < hi) {
      const auto x = col(h ? lo : cross), y = row(h ? cross : lo);
      const auto end = h ? (x + 1 == grid.cols ? hi : std::min(hi, grid.x0 + (x + 1) * grid.tile_w))
                         : (y + 1 == grid.rows ? hi : std::min(hi, grid.y0 + (y + 1) * grid.tile_h));
      runs.push_back({2 * size_t(y * grid.cols + x) + !h, edge.from, edge.to, (end - lo) * weight});
      lo = end;
    }
  };
  const bool bend = a.first != b.first && a.second != b.second;
  segment(true, a.first, b.first, a.second, bend ? .5 : 1);
  segment(false, a.second, b.second, b.first, bend ? .5 : 1);
  if (bend) {
    segment(true, a.first, b.first, b.second, .5);
    segment(false, a.second, b.second, a.first, .5);
  }
}

std::vector<Run> steiner_runs(const ph::Rc_net& tree, const ph::Pin_locations& pins, const pl::Layer_capacity_grid& grid, const pl::Wire_rc& wire, double dbu) {
  std::vector<std::pair<double, double>> xy;
  size_t driver = 0;
  for (const auto& node : tree.nodes) {
    if (node.pin.empty()) {
      break;
    }
    if (node.pin == tree.driver) {
      driver = xy.size();
    }
    const auto position = pins.find(node.pin);
    if (position == pins.end()) {
      return {};
    }
    xy.push_back(position->second);
  }
  if (xy.size() < 2) {
    return {};
  }
  // Junction coordinates are transient. Recover them using the original
  // terminal order, and accept them only for the same topology.
  std::vector<std::pair<int, int>> points;
  const auto numeric = pl::steiner_net(xy, driver, pl::per_um(wire), dbu, nullptr, &points);
  if (points.size() != tree.nodes.size() || numeric.edges.size() != tree.edges.size()) {
    return {};
  }
  std::vector<Run> runs;
  for (size_t i = 0; i < tree.edges.size(); ++i) {
    const auto& edge = tree.edges[i];
    if (edge.from != numeric.edges[i].from || edge.to != numeric.edges[i].to) {
      return {};
    }
    add_runs(runs, grid, edge, points.at(edge.from), points.at(edge.to));
  }
  return runs;
}

void charge_placement(Snapshot& out, const ph::Pin_locations& pins, const pl::Layer_capacity_grid& grid, const Early_rc& model,
                      const std::vector<bool>& signals, double dbu) {
  if (grid.layers.empty()) {
    return;
  }
  std::vector<double> demand(size_t(grid.cols) * grid.rows * 2);
  std::vector<std::vector<Run>> runs(out.nets.size());
  for (size_t i = 0; i < out.nets.size(); ++i) {
    const auto& tree = out.nets[i].tree;
    if (!signals[i] || tree.wire_length_um <= 0) {
      continue;
    }
    runs[i] = steiner_runs(tree, pins, grid, model.wire, dbu);
    if (runs[i].empty()) {
      ++out.fallback["missing placed Steiner geometry"];
      continue;
    }
    for (const auto& r : runs[i]) {
      demand[r.bin] += r.length;
    }
  }
  const Track_caps caps(grid, model);
  std::vector<double> own(demand.size());
  for (size_t i = 0; i < runs.size(); ++i) {
    if (runs[i].empty()) {
      continue;
    }
    auto& tree = out.nets[i].tree;
    for (auto& node : tree.nodes) {
      node.capacitance_ff = 0;
    }
    for (const auto& r : runs[i]) {
      own[r.bin] += r.length;
    }
    for (const auto& r : runs[i]) {
      const bool h = r.bin % 2 == 0;
      const int tile = r.bin / 2;
      const auto others = (demand[r.bin] - own[r.bin]) / (h ? grid.tile_w : grid.tile_h);
      const auto c = caps.at(h, tile, tile, others);
      const double half = .5 * r.length * (c.ground + c.mutual) / dbu;
      tree.nodes[r.from].capacitance_ff += half;
      tree.nodes[r.to].capacitance_ff += half;
    }
    for (const auto& r : runs[i]) {
      own[r.bin] = 0;
    }
    pl::add_pin_access(tree, {.landing_ff = model.wire.access.landing_ff});  // the edges of the estimate have the vias
  }
}

using Crossings = std::map<std::pair<int, int>, std::vector<Bundle::Wire>>;  // the nodes of a wire by tile index, on a reversed guide too
void charge_guides(Snapshot& out, Crossings crossings, const pl::Layer_capacity_grid& grid, const Track_caps& caps, double dbu) {
  for (auto& [edge, wires] : crossings) {
    const auto [a, b] = edge;
    const bool h = a / grid.cols == b / grid.cols;
    const double half_length = .5 * (h ? grid.tile_w : grid.tile_h) / dbu;
    const double others = wires.size() - 1;
    const auto c = caps.at(h, a, b, others);
    const double pair_ff = others > 0 ? half_length * c.mutual / others : 0;
    for (const auto& wire : wires) {
      auto& net = out.nets[wire.net];
      for (const auto node : {wire.lo, wire.hi}) {
        net.tree.nodes[node].capacitance_ff += half_length * c.ground * wire.scale;
      }
      if (pair_ff > 0) {
        for (const auto& other : wires) {
          if (wire.net != other.net) {
            // Only the shared extent couples. Keep the rest as ground so
            // both incident SPEF sections report exactly the same capacitor.
            const double shared = pair_ff * std::min(wire.scale, other.scale);
            for (auto node : {wire.lo, wire.hi}) {
              net.tree.nodes[node].capacitance_ff += wire.scale * pair_ff - shared;
            }
          }
        }
        net.bundled.emplace_back(uint32_t(out.bundles.size()), uint32_t(&wire - wires.data()));
      }
    }
    if (pair_ff > 0) {
      wires.shrink_to_fit();
      out.bundles.push_back({std::move(wires), pair_ff});
    }
  }
}

ph::Rc_net guide_tree(const ph::Net& net, const ph::Rc_net& original, const gcell::Hints& grid, const gcell::Hints::Net& guide, const ph::Pin_locations& pins,
                      const Early_rc& model, const pl::Layer_capacity_grid& capacity, const Track_caps& caps, double dbu, Crossings& crossings, size_t index) {
  if (grid.empty() || guide.edges.empty() || guide.edges.size() % 2 || !(dbu > 0)) {
    throw std::invalid_argument("invalid GCell guide");
  }
  ph::Rc_net out;
  out.driver = original.driver;
  const auto& wire = model.wire;
  const bool layer_model = !capacity.layers.empty();
  std::map<int, unsigned> vertices;
  const auto vertex = [&](int tile) {
    if (tile < 0 || tile >= grid.cols * grid.rows) {
      throw std::invalid_argument("invalid GCell");
    }
    const auto [it, added] = vertices.emplace(tile, out.nodes.size());
    if (added) {
      out.nodes.push_back({});
    }
    return it->second;
  };
  const auto connect = [&](unsigned a, unsigned b, double dx, double dy, int access_tile) {
    double cx = wire.horizontal_c, cy = wire.vertical_c;
    if (layer_model && access_tile < 0) {
      cx = cy = 0;  // charge_guides accounts for both ground and neighbors.
    } else if (layer_model) {
      // A pin-to-center stub has no assigned parallel tracks. Charge
      // ground only, using the directional wire split or a supplied profile.
      if (!model.rules && model.layers.coupling_ff_um.empty()) {
        cx *= 0.5;
        cy *= 0.5;
      } else {
        cx = caps.at(true, access_tile, access_tile).ground;
        cy = caps.at(false, access_tile, access_tile).ground;
      }
    }
    const double cap = (dx * cx + dy * cy) / (2 * dbu);
    out.nodes[a].capacitance_ff += cap;
    out.nodes[b].capacitance_ff += cap;
    out.edges.push_back({a, b, (dx * wire.horizontal_r + dy * wire.vertical_r) / dbu});
    out.wire_length_um += (dx + dy) / dbu;
  };
  for (size_t i = 0; i < guide.edges.size(); i += 2) {
    const int a = guide.edges[i], b = guide.edges[i + 1];
    const auto u = vertex(a), v = vertex(b);
    const int dx = std::abs(a % grid.cols - b % grid.cols), dy = std::abs(a / grid.cols - b / grid.cols);
    if (dx + dy != 1) {
      throw std::invalid_argument("nonadjacent GCells");
    }
    connect(u, v, dx * grid.tile_w, dy * grid.tile_h, -1);
  }
  // Access tiles are driver first, then all other connections in DEF order.
  size_t port = 0;
  for (bool first : {true, false}) {
    for (const auto& c : net.connections) {
      const Pin_label label(c.instance, c.pin);
      if ((label == original.driver) != first) {
        continue;
      }
      const auto [x, y] = pins.at(label);
      const auto tile = guide.access_tiles.empty() ? grid.gcell_of(std::llround(x), std::llround(y)) : guide.access_tiles.at(port);
      ++port;
      const auto tap = vertices.at(tile);
      const auto id = unsigned(out.nodes.size());
      out.nodes.push_back({label, 0});
      connect(tap, id, std::abs(x - grid.x0 - (tile % grid.cols + 0.5) * grid.tile_w), std::abs(y - grid.y0 - (tile / grid.cols + 0.5) * grid.tile_h), tile);
    }
  }
  double scale = 1;
  if (model.rules && model.rules->signal) {
    // Tile centers are uncertain by up to one tile diameter per terminal.
    // Use the pin-accurate length inside that uncertainty and give the
    // guide's excess length more weight as the net spans more tiles.
    const double span = original.wire_length_um;
    if (span > 0 && out.wire_length_um > span) {
      const double uncertainty = (double(grid.tile_w) + grid.tile_h) * port / dbu;
      scale = std::lerp(span / out.wire_length_um, 1., span / (span + uncertainty));
      out.wire_length_um *= scale;
      for (auto& e : out.edges) {
        e.resistance_ohm *= scale;
      }
      for (auto& node : out.nodes) {
        node.capacitance_ff *= scale;
      }
    }
  }
  pl::add_pin_access(out, model.wire.access);
  ph::validate_rc_tree(out);
  if (layer_model) {
    for (size_t i = 0; i < guide.edges.size(); i += 2) {
      const auto [a, b] = std::minmax(guide.edges[i], guide.edges[i + 1]);
      crossings[{a, b}].push_back({index, vertices.at(a), vertices.at(b), scale});
    }
  }
  return out;
}
}  // namespace

Snapshot placed(const ph::Floorplan& fp, const ph::Parasitics& rc, const ph::Pin_locations& pins, const pl::Layer_capacity_grid& grid, const Early_rc& model) {
  const auto drivers = index(rc);
  Snapshot out;
  std::vector<bool> signals;
  for (const auto& n : fp.nets) {
    if (const auto* tree = lookup(drivers, n)) {
      out.nets.push_back({n.name.str(), *tree});
      signals.push_back(n.use.empty() || n.use == "SIGNAL");
    }
  }
  charge_placement(out, pins, grid, model, signals, fp.dbu);
  return out;
}

Snapshot global_route(const ph::Floorplan& fp, const ph::Technology& tech, const ph::Parasitics& rc, const gcell::Hints& grid,
                      const pl::Layer_capacity_grid& capacity, const Early_rc& model) {
  Snapshot out;
  Crossings crossings;
  if (!capacity.layers.empty()
      && (grid.cols != capacity.cols || grid.rows != capacity.rows || grid.tile_w != capacity.tile_w || grid.tile_h != capacity.tile_h || grid.x0 != capacity.x0
          || grid.y0 != capacity.y0)) {
    throw std::invalid_argument("GCell guide and layer capacity grids differ");
  }
  const Track_caps caps(capacity, model);
  const auto drivers = index(rc);
  const ph::Route_components components(fp);
  ph::Pin_locations pins;
  for (const auto& t : fp.terminals) {
    pins[t.name] = {t.x, t.y};
  }
  for (const auto& n : fp.nets) {
    const auto* tree = lookup(drivers, n);
    if (!tree) {
      continue;
    }
    const auto found = grid.nets.find(n.name.str());
    if (found != grid.nets.end() && found->second.kind == gcell::Hints::routed) {
      try {
        for (const auto& c : n.connections) {
          if (c.instance != "PIN") {
            const auto cell = components.find(c.instance);
            if (cell == components.end()) {
              throw std::invalid_argument("missing cell");
            }
            const auto& pos = cell->second->place;
            auto [dx, dy] = pl::placement_pin_offset(tech.macros.at(cell->second->macro), c.pin, pos.orientation, fp.dbu);
            pins[Pin_label(c.instance, c.pin)] = {pos.x + dx, pos.y + dy};
          }
        }
        out.nets.push_back({n.name.str(), guide_tree(n, *tree, grid, found->second, pins, model, capacity, caps, fp.dbu, crossings, out.nets.size())});
        continue;
      } catch (const std::logic_error& e) {
        ++out.fallback[e.what()];
      }
    } else if (found != grid.nets.end() && found->second.kind == gcell::Hints::unresolved) {
      ++out.fallback["unresolved guide"];
    }
    // Single-tile nets and nets outside global routing (e.g. clocks)
    // retain their pin-accurate Steiner estimate.
    out.nets.push_back({n.name.str(), *tree});
  }
  charge_guides(out, std::move(crossings), capacity, caps, fp.dbu);
  return out;
}

Snapshot global_route_from_sites(const ph::Floorplan& fp, const ph::Technology& tech, const pl::Net_wire_rc& wire, const gcell::Hints& hints,
                                 const pl::Layer_capacity_grid& grid, const Early_rc& model) {
  ph::Pin_locations pins;
  auto rc = pl::estimate_floorplan_rc(fp, tech, wire, {}, {}, &pins);
  // Even a wire with a guide contributes to the local track demand of a
  // single-tile wire. Charge the placement once, before overlaying guides.
  if (!grid.layers.empty()) {
    placed(fp, rc, pins, grid, model).apply(rc, ph::Parasitics::Stage::placement);
  }
  return global_route(fp, tech, rc, hints, grid, model);
}

namespace {
struct Piece {
  size_t net;
  int64_t lo, hi;
  unsigned from, to;
};
using Lines = std::map<std::tuple<std::string, bool, int64_t>, std::vector<Piece>>;

void couple(Snapshot& out, const Piece& a, const Piece& b, double ff_dbu) {
  const auto lo = std::max(a.lo, b.lo), hi = std::min(a.hi, b.hi);
  if (a.net == b.net || lo >= hi) {
    return;
  }
  // Split the parallel overlap at its ends. Interpolate to each wire's
  // local RC nodes, conserving both total charge and its first moment.
  const double half = (hi - lo) * ff_dbu / 2;
  if (!(half > 0)) {
    return;
  }
  for (auto x : {lo, hi}) {
    out.add({
        {                 uint32_t(a.net),                  uint32_t(b.net)},
        {                          a.from,                           b.from},
        {                            a.to,                             b.to},
        {double(x - a.lo) / (a.hi - a.lo), double(x - b.lo) / (b.hi - b.lo)},
        half
    });
  }
}
}  // namespace

Access take_changed_access(Access& access, const std::set<std::string>& changed) {
  Access saved;
  for (const auto& name : changed) {
    if (auto entry = access.extract(name)) {
      saved.insert(std::move(entry));
    }
  }
  return saved;
}

Snapshot detailed_route(const ph::Floorplan& fp, const ph::Technology& tech, const ph::Parasitics& rc, pl::Route_technology_rc model, const Access& access,
                        const Rules* rules, unsigned threads) {
  Snapshot out;
  const auto drivers = index(rc);
  const ph::Route_components components(fp);
  // Same uncalibrated fallback as synth.route.timing_si. At full occupancy
  // the two neighbours and ground sum to the effective platform C.
  for (const auto& [name, layer] : model.layers) {
    if (layer.c > 0) {
      model.coupling_ff_um.try_emplace(name, layer.c * 0.5, layer.c * 0.25);
    }
  }
  std::vector<Metal> metal;
  if (rules) {
    rules->configure(model);
  }
  Lines lines;
  struct Extracted {
    Net net;
    std::vector<pl::Route_geometry::Span> spans;
    std::optional<std::string> failure;
    bool unrouted = false;
  };
  using Batch = std::vector<Extracted>;
  const auto extract = [&](Batch& batch, size_t i) {
    const auto& n = fp.nets[i];
    const auto* tree = lookup(drivers, n);
    if (!tree) {
      return;
    }
    auto& result = batch.emplace_back();
    if (!n.wires.empty()) {
      try {
        const auto it = access.find(n.name.str());
        std::vector<pl::Route_rc_pin> derived;
        if (it == access.end()) {
          derived = pl::derive_route_pins(tech, fp, n, &components);
        }
        const auto& pins = it == access.end() ? derived : it->second;
        pl::Route_geometry geometry;
        geometry.include_pads = rules != nullptr;
        auto routed = pl::routed_rc(tech, fp, n, tree->driver.str(), pins, model, &components, nullptr, nullptr, &geometry);
        if (rules) {
          geometry.spans.insert(geometry.spans.end(), geometry.exposed_pads.begin(), geometry.exposed_pads.end());
        }
        result.net = {n.name.str(), std::move(routed), std::move(geometry.parallel)};
        result.spans = std::move(geometry.spans);
        return;
      } catch (const std::logic_error& e) {
        result.failure = e.what();
      }
    } else {
      result.unrouted = true;
    }
    result.net = {n.name.str(), *tree};
  };
  const auto publish = [&](Batch& batch) {
    for (auto& result : batch) {
      if (result.unrouted) {
        ++out.fallback["unrouted"];
      } else if (result.failure) {
        auto& message = *result.failure;
        ++out.fallback[message.substr(0, message.find(": "))];
        out.failed.emplace_back(result.net.name, std::move(message));
      }
      for (auto& s : result.spans) {
        if (rules) {
          if (!rules->layers.contains(s.layer)) {
            throw std::runtime_error("missing nominal-width extraction rules for routed layer " + s.layer);
          }
          metal.push_back({out.nets.size(), std::move(s)});
        } else {
          lines[{s.layer, s.horizontal, s.cross}].push_back({out.nets.size(), s.lo, s.hi, s.from, s.to});
        }
      }
      out.nets.push_back(std::move(result.net));
    }
    batch.clear();
  };
  out.nets.reserve(std::min(fp.nets.size(), rc.nets.size()));
  detail::ordered_ranges<Batch>(fp.nets.size(), threads, 128, extract, publish);
  if (rules) {
    // The power and ground wires are neighbors of the signals, and metal above and below them.
    for (const auto& n : fp.special_nets) {
      ph::visit_route_geometry(
          tech, fp, n,
          [&](const ph::Shape& s) {
            if (rules->layers.contains(s.layer)) {
              const auto& r = s.rect;
              const bool h = r.xh - r.xl >= r.yh - r.yl;
              const auto cross = std::llround(h ? (r.yl + r.yh) / 2 : (r.xl + r.xh) / 2);
              const auto lo = std::llround(h ? r.xl : r.yl), hi = std::llround(h ? r.xh : r.yh);
              metal.push_back({
                  Metal::supply, {s.layer, h, cross, lo, hi, 0, 0, h ? r.yh - r.yl : r.xh - r.xl}
              });
            }
          },
          true);
    }
    extract_metal(out, *rules, metal, fp.dbu, threads);
    return out;
  }
  // Look one nominal pitch up, visiting each pair only once. On a legal
  // track the unioned intervals do not overlap.
  const auto tracks = pl::route_track_steps(fp);
  for (auto& [key, line] : lines) {
    std::ranges::sort(line, {}, &Piece::lo);
  }
  for (const auto& [key, line] : lines) {
    const auto& [layer, h, cross] = key;
    const auto pitch = tracks.adjacent(tech, fp.dbu, layer, h);
    const auto other = lines.find({layer, h, cross + pitch});
    if (pitch <= 0 || other == lines.end() || !model.coupling_ff_um.contains(layer)) {
      continue;
    }
    const auto ff_dbu = model.coupling_ff_um.at(layer).second / fp.dbu;
    auto first = other->second.begin();
    for (const auto& a : line) {
      while (first != other->second.end() && first->hi <= a.lo) {
        ++first;
      }
      for (auto it = first; it != other->second.end() && it->lo < a.hi; ++it) {
        couple(out, a, *it, ff_dbu);
      }
    }
  }
  return out;
}

namespace {
std::string escape(std::string_view name, bool hierarchical = false) {
  if (name.empty()) {
    throw std::invalid_argument("empty SPEF identifier");
  }
  std::string out;
  for (unsigned char c : name) {
    if (std::isspace(c) || std::iscntrl(c)) {
      throw std::invalid_argument("invalid SPEF identifier: " + std::string(name));
    }
    if (!std::isalnum(c) && c != '_' && c != '[' && c != ']' && !(hierarchical && c == '/')) {
      out += '\\';
    }
    out += c;
  }
  return out;
}
double checked(double v) {
  if (!std::isfinite(v) || v < 0) {
    throw std::invalid_argument("invalid SPEF R or C");
  }
  return v;
}
}  // namespace

void Snapshot::add(const Wire_pair& pair) {
  for (const auto net : pair.net) {
    nets[net].pairs.push_back(uint32_t(pairs.size()));
  }
  pairs.push_back(pair);
}

std::vector<Coupling> Snapshot::couplings(size_t i) const {
  const auto& net = nets.at(i);
  size_t count = 4 * net.pairs.size();
  for (const auto& [bundle, _] : net.bundled) {
    count += 2 * (bundles[bundle].wires.size() - 1);
  }
  std::vector<Coupling> out;
  out.reserve(count);
  for (const auto k : net.pairs) {
    const auto& p = pairs[k];
    const auto ends = [&p](size_t wire) {
      return std::array{
          std::pair{p.lo[wire], 1 - p.at[wire]},
          std::pair{p.hi[wire],     p.at[wire]}
      };
    };
    for (const auto& [a, a_part] : ends(0)) {
      for (const auto& [b, b_part] : ends(1)) {
        if (const double ff = p.ff * a_part * b_part; ff > 0) {
          out.push_back(p.net[0] == i ? Coupling{a, p.net[1], b, ff} : Coupling{b, p.net[0], a, ff});
        }
      }
    }
  }
  for (const auto& [bundle, at] : net.bundled) {
    const auto& [wires, pair_ff] = bundles[bundle];
    const auto& wire = wires[at];
    for (const auto& other : wires) {
      if (wire.net != other.net) {
        const double shared = pair_ff * std::min(wire.scale, other.scale);
        out.push_back({wire.lo, other.net, other.lo, shared});
        out.push_back({wire.hi, other.net, other.hi, shared});
      }
    }
  }
  return out;
}

void Snapshot::drop_coupling() {
  pairs = std::vector<Wire_pair>();
  bundles = std::vector<Bundle>();
  for (auto& net : nets) {
    net.pairs = std::vector<uint32_t>();
    net.bundled = std::vector<std::pair<uint32_t, uint32_t>>();
  }
}

void Snapshot::drop_rc() {
  loop_context.clear();
  drop_coupling();
  for (auto& net : nets) {
    net.tree = ph::Rc_net();
    net.parallel = std::vector<ph::Rc_edge>();
  }
}

bool Snapshot::apply(ph::Parasitics& rc, ph::Parasitics::Stage stage, const Snapshot* baseline, std::set<std::string>* conflicts) const {
  if (conflicts) {
    conflicts->clear();
    for (const auto& failure : failed) {
      conflicts->insert(failure.first);
    }
  }
  std::map<Pin_label, size_t> slots;
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    slots.emplace(rc.nets[i].driver, i);
  }
  // Only a complete, one-to-one replacement by routed trees can certify the
  // timing view. Parallel resistors survive in SPEF but are cut in the timer.
  bool covered = stage == ph::Parasitics::Stage::detailed_route && !nets.empty() && nets.size() == rc.nets.size() && slots.size() == nets.size()
                 && fallback.empty() && failed.empty() && !rc.has_virtual_buffers();
  std::vector<bool> seen(covered ? nets.size() : 0);
  bool loops = false, unchanged = true;
  std::map<Pin_label, const Net*> old_loops;
  if (baseline && covered && rc.approximate && rc.stage == stage && baseline->fallback.empty() && baseline->failed.empty()) {
    for (const auto& old : baseline->nets) {
      if (!old.parallel.empty()) {
        old_loops.emplace(old.tree.driver, &old);
      }
    }
  }
  for (size_t i = 0; i < nets.size(); ++i) {
    const auto& net = nets[i];
    const auto [it, added] = slots.emplace(net.tree.driver, rc.nets.size());
    if (covered) {
      covered = !added && !seen[it->second];
      if (covered) {
        seen[it->second] = true;
      }
    }
    if (added) {
      rc.nets.emplace_back();
    }
    auto& target = rc.nets[it->second];
    // Include the effective coupling capacitance in the comparison with
    // the currently accepted tree, even for later rounds of the repair.
    std::optional<ph::Rc_net> previous;
    if (!net.parallel.empty()) {
      previous.emplace(std::move(target));
    }
    target = net.tree;
    for (const auto& c : couplings(i)) {
      target.nodes.at(c.node).capacitance_ff += c.ff;
    }
    if (previous) {
      loops = true;
      const auto old = old_loops.find(net.tree.driver);
      const bool same_loop = old != old_loops.end() && old->second->tree == net.tree && old->second->parallel == net.parallel;
      if (same_loop && *previous == target) {
        continue;
      }
      if (baseline && diag::enabled("pass.route", "trial-rcx")) {
        const bool same_nodes = previous->nodes.size() == target.nodes.size();
        double max_change_ff = 0;
        if (same_nodes) {
          for (size_t n = 0; n < target.nodes.size(); ++n) {
            max_change_ff = std::max(max_change_ff, std::abs(previous->nodes[n].capacitance_ff - target.nodes[n].capacitance_ff));
          }
        }
        diag::info("pass.route", "trial-rcx", "time")
            .msg("loop {} changed from {} to {} nodes, same resistors={}, same uncoupled tree={}, max effective capacitance change {}", net.name,
                 previous->nodes.size(), target.nodes.size(),
                 old != old_loops.end() && old->second->parallel == net.parallel && previous->edges == target.edges,
                 old != old_loops.end() && old->second->tree == net.tree, same_nodes ? std::format("{} fF", max_change_ff) : "unavailable")
            .emit();
      }
      unchanged = false;
      if (conflicts && covered) {
        conflicts->insert(net.name);
        if (old != old_loops.end() && previous->nodes.size() == target.nodes.size() && old->second->parallel == net.parallel
            && old->second->tree.edges == net.tree.edges) {
          // An untouched loop can gain or lose a neighbour. The neighbour
          // can also change its ground capacitance, so comparing the entire
          // original tree here would miss exactly those conflicts.
          const auto neighbours = [&](const Snapshot& frame, const Net& loop) {
            const auto index = size_t(&loop - frame.nets.data());
            for (const auto& c : frame.couplings(index)) {
              if (previous->nodes.at(c.node).capacitance_ff != target.nodes.at(c.node).capacitance_ff) {
                conflicts->insert(frame.nets.at(c.other_net).name);
              }
            }
            for (unsigned node = 0; node < target.nodes.size(); ++node) {
              if (previous->nodes[node].capacitance_ff == target.nodes[node].capacitance_ff) {
                continue;
              }
              if (const auto nearby = frame.loop_context.find({index, node}); nearby != frame.loop_context.end()) {
                for (const auto other : nearby->second) {
                  conflicts->insert(frame.nets.at(other).name);
                }
              }
            }
          };
          neighbours(*baseline, *old->second);
          neighbours(*this, net);
        }
      }
    }
  }
  rc.approximate = !covered || loops;
  rc.identity.clear();
  rc.stage = stage;
  rc.identity = std::format("rcx:{}:{:016x}", rc.model(), ph::hash_parasitics(rc));
  return covered && unchanged;
}

void write_spef(std::ostream& out, std::string_view design, const Snapshot& snapshot) {
  if (design.empty() || design.find_first_of("\"\r\n") != std::string_view::npos || snapshot.nets.empty()) {
    throw std::invalid_argument("SPEF requires a design and at least one net");
  }
  std::map<std::string, size_t> names;
  const auto instance = [&](const Pin_label& pin) -> const std::string& {
    const auto it = snapshot.verilog_instances.find(pin.instance());
    return it == snapshot.verilog_instances.end() ? pin.instance().str() : it->second;
  };
  std::map<Name, char> ports;
  std::set<std::string> seen;
  for (const auto& net : snapshot.nets) {
    ph::validate_rc_tree(net.tree);
    if (!seen.insert(net.name).second) {
      throw std::invalid_argument("duplicate SPEF net " + net.name);
    }
    names.emplace(net.name, 0);
    bool driver = false;
    for (const auto& node : net.tree.nodes) {
      if (node.pin.empty()) {
        continue;
      }
      const bool source = node.pin == net.tree.driver;
      driver |= source;
      if (node.pin.bare()) {
        ports.emplace(node.pin.pin(), source ? 'I' : 'O');
      } else {
        names.emplace(instance(node.pin), 0);
      }
    }
    if (!driver) {
      throw std::invalid_argument("missing SPEF driver on " + net.name);
    }
  }
  out << "*SPEF \"IEEE 1481-1998\"\n*DESIGN \"" << design
      << "\"\n*DATE \"\"\n*VENDOR \"LiveHD\"\n"
         "*PROGRAM \"lhd synth\"\n*VERSION \"1\"\n*DESIGN_FLOW \"PIN_CAP NONE\"\n*DIVIDER /\n*DELIMITER :\n"
         "*BUS_DELIMITER [ ]\n*T_UNIT 1 NS\n*C_UNIT 1 FF\n*R_UNIT 1 OHM\n*L_UNIT 1 HENRY\n\n*NAME_MAP\n";
  size_t next = 0;
  for (auto& [name, id] : names) {
    id = ++next;
    out << '*' << id << ' ' << escape(name, !snapshot.verilog_instances.empty()) << '\n';
  }
  if (!ports.empty()) {
    out << "\n*PORTS\n";
    for (const auto& [name, direction] : ports) {
      out << escape(name.view()) << ' ' << direction << '\n';
    }
  }
  const auto label = [&](const Net& net, unsigned index) {
    const auto& pin = net.tree.nodes.at(index).pin;
    if (pin.empty()) {
      return std::format("*{}:{}", names.at(net.name), index + 1);
    }
    return pin.bare() ? escape(pin.pin().view()) : std::format("*{}:{}", names.at(instance(pin)), escape(pin.pin().view()));
  };
  out << std::setprecision(12);
  for (size_t n = 0; n < snapshot.nets.size(); ++n) {
    const auto& net = snapshot.nets[n];
    const auto couplings = snapshot.couplings(n);
    double total = 0;
    std::vector<std::string> labels;
    for (const auto& node : net.tree.nodes) {
      total += checked(node.capacitance_ff);
      labels.push_back(label(net, labels.size()));
    }
    for (const auto& cc : couplings) {
      total += checked(cc.ff);
    }
    out << "\n*D_NET *" << names.at(net.name) << ' ' << checked(total) << "\n*CONN\n";
    for (size_t i = 0; i < labels.size(); ++i) {
      const auto& pin = net.tree.nodes[i].pin;
      if (!pin.empty()) {
        out << (pin.bare() ? "*P " : "*I ") << labels[i] << ' ' << ((pin == net.tree.driver) == pin.bare() ? 'I' : 'O') << '\n';
      }
    }
    out << "*CAP\n";
    size_t id = 0;
    for (size_t i = 0; i < labels.size(); ++i) {
      out << ++id << ' ' << labels[i] << ' ' << net.tree.nodes[i].capacitance_ff << '\n';
    }
    for (const auto& cc : couplings) {
      out << ++id << ' ' << labels.at(cc.node) << ' ' << label(snapshot.nets.at(cc.other_net), cc.other_node) << ' ' << cc.ff << '\n';
    }
    out << "*RES\n";
    id = 0;
    for (const auto* edges : {&net.tree.edges, &net.parallel}) {
      for (const auto& edge : *edges) {
        out << ++id << ' ' << labels.at(edge.from) << ' ' << labels.at(edge.to) << ' ' << checked(edge.resistance_ohm) << '\n';
      }
    }
    out << "*END\n";
  }
  if (!out) {
    throw std::runtime_error("could not write SPEF");
  }
}
}  // namespace livehd::rcx
