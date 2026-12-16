// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "rcx.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <iomanip>
#include <stdexcept>

#include "core/hash_util.hpp"
#include "steiner_net.hpp"

namespace livehd::rcx {
namespace ph = physical;
namespace pl = placement;

ph::Rc_net predict(const bsyn::Wire_fit& fit, double total_um, const std::string& driver, std::span<const std::string> sinks) {
  if (sinks.empty() || !(total_um >= 0)) {
    throw std::invalid_argument("RC prediction needs a sink and nonnegative length");
  }
  // The density model estimates total Steiner length proportional to sqrt(N).
  // Recover a mean endpoint distance, with half the span on each axis.
  const auto span = std::sqrt(double(sinks.size()));
  ph::Rc_net out;
  out.driver = driver;
  out.wire_length_um = total_um * fit.stretch;
  unsigned junction = 0;
  double shared = 0, leaf = 0.5, fork = 0;
  if (sinks.size() > 1) {
    // Match rcpred's per-load Elmore equation. The common resistance
    // sees every other pin with weight k_other and each other branch's
    // metal with weight k_branch. The path's own wire contributes C/2.
    shared = fit.k_other;
    if (shared < 0 || shared > 1) {
      throw std::invalid_argument("a passive SPEF requires wire_fit.k_other in [0,1]");
    }
    if (shared > 0) {
      leaf = fit.k_branch / shared;
      if (leaf > 0.5) {
        throw std::invalid_argument("a passive branch requires wire_fit.k_branch <= k_other/2");
      }
      junction = 1;
      fork = (0.5 - leaf) / shared;
    } else {
      leaf += (sinks.size() - 1) * fit.k_branch;
    }
  }
  // The Elmore moments constrain only capacitance behind resistance.
  // Keep the remaining metal at the driver so its cell sees the full
  // load estimated by synthesis. For very large unbuffered fanout the
  // equivalent branches alone can exceed that budget. Shorten the
  // representative path in that case, retaining a passive pi section.
  const double downstream = fork + leaf * sinks.size();
  const double paths = std::max(span, downstream + 0.5);
  const auto half = total_um / (2 * paths);
  const auto p = fit.predict(0, 0, half, half, 0, sinks.size());
  out.wire_length_um += paths * fit.access_tracks * .5 * (fit.pitch_x + fit.pitch_y);
  out.nodes.push_back({driver, p.wire_ff * (paths - downstream)});
  if (junction) {
    out.nodes.push_back({{}, p.wire_ff * fork});
    out.edges.push_back({0, 1, p.resistance_ohm * shared});
  }
  for (const auto& pin : sinks) {
    out.edges.push_back({junction, unsigned(out.nodes.size()), p.resistance_ohm * (1 - shared)});
    out.nodes.push_back({pin, p.wire_ff * leaf});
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
Cap_distribution distribution(const pl::Layer_capacity_grid& grid, const Early_rc& model, bool horizontal, int a, int b, double others = 0) {
  const double nominal = horizontal ? model.wire.horizontal_c : model.wire.vertical_c;
  int total = 0;
  for (const auto& layer : grid.layers) {
    if (horizontal == layer.horizontal) {
      total += std::max<int>(0, std::min(layer.tracks.at(a), layer.tracks.at(b)));
    }
  }
  if (!total) {
    return {nominal, 0};
  }
  Cap_distribution result;
  const auto occupied = total > 1 ? std::clamp(others / (total - 1), 0., 1.) : 0.;
  for (const auto& layer : grid.layers) {
    if (horizontal != layer.horizontal) {
      continue;
    }
    const int tracks = std::min(layer.tracks.at(a), layer.tracks.at(b));
    if (tracks <= 0) {
      continue;
    }
    if (model.rules) {
      const auto it = model.rules->layers.find(layer.name);
      if (it != model.rules->layers.end() && it->second.pitch > 0) {
        const auto& rule = it->second;
        const double isolated = rule.substrate.back().ground;
        result.ground += 2 * tracks * isolated * model.cap_scale;
        // The nearest occupied track screens the ones behind it. Condition
        // on d-1 empty positions when drawing from the remaining tracks.
        double clear = 1;
        for (int d = 1; d < tracks && clear > 0 && others > 0; ++d) {
          const double gap = d * rule.pitch - rule.width;
          if (gap > rule.substrate.back().gap) {
            break;
          }
          const auto row = Rules::sample(rule.substrate, gap);
          const double probability = std::min(1., others / (total - d));
          const double weight = model.cap_scale * 2 * (tracks - d) * clear * probability;
          result.ground += weight * (row.ground - isolated);
          result.mutual += weight * row.mutual;
          clear *= 1 - probability;
        }
        continue;
      }
    }
    double ground, adjacent;
    if (const auto k = model.layers.coupling_ff_um.find(layer.name); k != model.layers.coupling_ff_um.end()) {
      ground = k->second.first * model.cap_scale;
      adjacent = k->second.second * model.cap_scale;
    } else {
      const auto l = model.layers.layers.find(layer.name);
      const double c = l != model.layers.layers.end() && l->second.c >= 0 ? l->second.c * model.cap_scale : nominal;
      ground = c * .5;
      adjacent = c * .25;
    }
    result.ground += ground * tracks;
    result.mutual += adjacent * 2 * (tracks - 1) * occupied;
  }
  return {result.ground / total, result.mutual / total};
}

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

// The centerline tree ends at the signal pair. Keep the pin below its
// access stack, even when it lies at a Steiner junction. One path crosses
// two pin stacks plus an estimated sqrt(fanout)-1 changes of direction.
void pin_access(ph::Rc_net& tree, const Early_rc& model) {
  if (!model.rules || !model.rules->signal) {
    return;
  }
  const auto pins = std::ranges::count_if(tree.nodes, [](const auto& node) { return !node.pin.empty(); });
  if (pins < 2) {
    return;
  }
  const auto& fit = model.rules->signal->fit;
  const double stack = (1 + .5 * fit.turn_stacks(pins - 1)) * fit.via * model.cap_scale;
  const double landing = .5 * fit.access_tracks * fit.c * model.cap_scale;
  // Both constructors give each pin its own leaf edge. The Steiner
  // attachment has negligible resistance, the guide has a real stub.
  for (auto& edge : tree.edges) {
    for (const auto i : {edge.from, edge.to}) {
      const auto& pin = tree.nodes[i].pin;
      if (!pin.empty() && !pin.bare()) {
        tree.nodes[i].capacitance_ff += landing;
        edge.resistance_ohm += stack;
      }
    }
  }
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
      const auto c = distribution(grid, model, h, tile, tile, others);
      const double half = .5 * r.length * (c.ground + c.mutual) / dbu;
      tree.nodes[r.from].capacitance_ff += half;
      tree.nodes[r.to].capacitance_ff += half;
    }
    for (const auto& r : runs[i]) {
      own[r.bin] = 0;
    }
    pin_access(tree, model);
  }
}

struct Crossing {
  size_t net;
  unsigned lo, hi;  // endpoints ordered by tile index, even on reversed guides
  double scale;
};
using Crossings = std::map<std::pair<int, int>, std::vector<Crossing>>;
void charge_guides(Snapshot& out, const Crossings& crossings, const pl::Layer_capacity_grid& grid, const Early_rc& model, double dbu) {
  for (const auto& [edge, wires] : crossings) {
    const auto [a, b] = edge;
    const bool h = a / grid.cols == b / grid.cols;
    const double half_length = .5 * (h ? grid.tile_w : grid.tile_h) / dbu;
    const double others = wires.size() - 1;
    const auto c = distribution(grid, model, h, a, b, others);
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
            net.coupling.push_back({wire.lo, other.net, other.lo, shared});
            net.coupling.push_back({wire.hi, other.net, other.hi, shared});
          }
        }
      }
    }
  }
}

ph::Rc_net guide_tree(const ph::Net& net, const ph::Rc_net& original, const gcell::Hints& grid, const gcell::Hints::Net& guide, const ph::Pin_locations& pins,
                      const Early_rc& model, const pl::Layer_capacity_grid& capacity, double dbu, Crossings& crossings, size_t index) {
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
        cx = distribution(capacity, model, true, access_tile, access_tile).ground;
        cy = distribution(capacity, model, false, access_tile, access_tile).ground;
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
    pin_access(out, model);
  }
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
        out.nets.push_back({n.name.str(), guide_tree(n, *tree, grid, found->second, pins, model, capacity, fp.dbu, crossings, out.nets.size())});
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
  charge_guides(out, crossings, capacity, model, fp.dbu);
  return out;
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
  for (auto x : {lo, hi}) {
    const double u = double(x - a.lo) / (a.hi - a.lo), v = double(x - b.lo) / (b.hi - b.lo);
    for (auto [i, wi] : {
             std::pair{a.from, 1 - u},
             std::pair{  a.to,     u}
    }) {
      for (auto [j, wj] : {
               std::pair{b.from, 1 - v},
               std::pair{  b.to,     v}
      }) {
        const auto cap = (hi - lo) * ff_dbu * wi * wj / 2;
        if (cap > 0) {
          out.nets[a.net].coupling.push_back({i, b.net, j, cap});
          out.nets[b.net].coupling.push_back({j, a.net, i, cap});
        }
      }
    }
  }
}
}  // namespace

Snapshot detailed_route(const ph::Floorplan& fp, const ph::Technology& tech, const ph::Parasitics& rc, pl::Route_technology_rc model, const Access& access,
                        const Rules* rules) {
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
  for (const auto& n : fp.nets) {
    const auto* tree = lookup(drivers, n);
    if (!tree) {
      continue;
    }
    if (!n.wires.empty()) {
      try {
        const auto it = access.find(n.name.str());
        const auto& pins = it == access.end() ? pl::derive_route_pins(tech, fp, n, &components) : it->second;
        pl::Route_geometry geometry;
        geometry.include_pads = rules != nullptr;
        auto routed = pl::routed_rc(tech, fp, n, tree->driver.str(), pins, model, &components, nullptr, nullptr, &geometry);
        if (rules) {
          geometry.spans.insert(geometry.spans.end(), geometry.exposed_pads.begin(), geometry.exposed_pads.end());
          for (auto& s : geometry.spans) {
            if (!rules->layers.contains(s.layer)) {
              throw std::runtime_error("missing nominal-width extraction rules for routed layer " + s.layer);
            }
            metal.push_back({out.nets.size(), std::move(s)});
          }
        } else {
          for (const auto& s : geometry.spans) {
            lines[{s.layer, s.horizontal, s.cross}].push_back({out.nets.size(), s.lo, s.hi, s.from, s.to});
          }
        }
        out.nets.push_back({n.name.str(), std::move(routed), std::move(geometry.parallel)});
        continue;
      } catch (const std::logic_error& e) {
        out.failed.emplace_back(n.name.str(), e.what());
        const std::string_view why = e.what();
        ++out.fallback[std::string(why.substr(0, why.find(": ")))];
      }
    } else {
      ++out.fallback["unrouted"];
    }
    out.nets.push_back({n.name.str(), *tree});
  }
  if (rules) {
    extract_metal(out, *rules, metal, fp.dbu);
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

void Snapshot::apply(ph::Parasitics& rc, ph::Parasitics::Stage stage) const {
  std::map<Pin_label, size_t> slots;
  for (size_t i = 0; i < rc.nets.size(); ++i) {
    slots.emplace(rc.nets[i].driver, i);
  }
  // Only a complete, one-to-one replacement by routed trees can certify the
  // timing view. Parallel resistors survive in SPEF but are cut in the timer.
  bool complete = stage == ph::Parasitics::Stage::detailed_route && !nets.empty() && nets.size() == rc.nets.size() && slots.size() == nets.size()
                  && fallback.empty() && failed.empty() && !rc.has_virtual_buffers();
  std::vector<bool> seen(complete ? nets.size() : 0);
  for (const auto& net : nets) {
    const auto [it, added] = slots.emplace(net.tree.driver, rc.nets.size());
    if (complete) {
      complete = !added && !seen[it->second] && net.parallel.empty();
      if (complete) {
        seen[it->second] = true;
      }
    }
    if (added) {
      rc.nets.emplace_back();
    }
    auto& target = rc.nets[it->second];
    target = net.tree;
    for (const auto& c : net.coupling) {
      target.nodes.at(c.node).capacitance_ff += c.ff;
    }
  }
  rc.approximate = !complete;
  rc.identity.clear();
  rc.stage = stage;
  rc.identity = std::format("rcx:{}:{:016x}", rc.model(), hash_util::fnv1a64(ph::serialize_parasitics(rc)));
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
  for (const auto& net : snapshot.nets) {
    double total = 0;
    std::vector<std::string> labels;
    for (const auto& node : net.tree.nodes) {
      total += checked(node.capacitance_ff);
      labels.push_back(label(net, labels.size()));
    }
    for (const auto& cc : net.coupling) {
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
    for (const auto& cc : net.coupling) {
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
