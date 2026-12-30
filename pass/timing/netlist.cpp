// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "netlist.hpp"

#include <algorithm>
#include <format>
#include <numeric>
#include <span>
#include <stdexcept>
#include <tuple>

namespace livehd::timing::fast {

bool Netlist::has_falling_clock() const {
  // A falling-edge enable can map to a rising-edge flop behind an inverter.
  // Its Liberty arcs alone do not request the companion clock domain.
  for (const auto& [cell, clocks] : gate_enable_storage_) {
    if (types().type(type_of(cell)).clock_shape.kind == liberty::Clock_cell_kind::flip_flop) {
      return true;
    }
  }
  for (uint32_t cell = 0; cell < cells(); ++cell) {
    if (types().type(type_of(cell)).falling_clock) {
      return true;
    }
  }
  return false;
}

uint32_t Netlist::add_cell(uint32_t type) {
  if (type >= types_->types()) {
    throw std::invalid_argument("Netlist::add_cell: unknown cell type");
  }
  const auto cell = static_cast<uint32_t>(cell_type_.size());
  cell_type_.push_back(type);
  const auto count = types_->type(type).pin_count;
  pin_cell_.insert(pin_cell_.end(), count, cell);
  first_pin_.push_back(first_pin_.back() + count);
  return cell;
}

uint32_t Netlist::add_input_port(std::string name, bool internal, uint32_t clock) {
  const auto cell = add_cell(Cell_types::input_port_type);
  ports_.push_back({cell, std::move(name), true, internal, clock});
  return cell;
}

uint32_t Netlist::add_output_port(std::string name, bool internal, uint32_t clock) {
  const auto cell = add_cell(Cell_types::output_port_type);
  ports_.push_back({cell, std::move(name), false, internal, clock});
  return cell;
}

void Netlist::set_port_clock(uint32_t cell, uint32_t clock) { std::ranges::lower_bound(ports_, cell, {}, &Port::cell)->clock = clock; }

uint32_t Netlist::pin(uint32_t cell, std::string_view name) const {
  const auto local = types_->find_pin(cell_type_[cell], name);
  return local == no_index ? no_index : first_pin_[cell] + local;
}

void Netlist::retype(uint32_t cell, uint32_t type, bool allow_unary_flip) {
  const auto& from = types_->type(cell_type_[cell]);
  const auto& to = types_->type(type);
  const auto& a_shape = from.clock_shape;
  const auto& b_shape = to.clock_shape;
  const bool unary = allow_unary_flip && from.pin_count == 2 && !from.sequential && !from.latch && !from.clock_gate && !from.memory
                     && a_shape.kind == liberty::Clock_cell_kind::wire && b_shape.kind == a_shape.kind && a_shape.output == b_shape.output
                     && a_shape.inputs == b_shape.inputs && a_shape.polarity != b_shape.polarity;
  bool same = from.pin_count == to.pin_count && from.sequential == to.sequential && from.latch == to.latch && from.memory == to.memory
              && from.clock_gate == to.clock_gate && (unary || a_shape == b_shape);
  for (uint32_t local = 0; same && local < from.pin_count; ++local) {
    const auto& a = types_->pin(cell_type_[cell], local);
    const auto& b = types_->pin(type, local);
    same = a.name == b.name && a.direction == b.direction && a.clock == b.clock;
  }
  const auto arcs_from = types_->arcs(cell_type_[cell]), arcs_to = types_->arcs(type);
  same = same && arcs_from.size() == arcs_to.size();
  for (size_t i = 0; same && i < arcs_from.size(); ++i) {
    // Both unate senses have two transition pairs in the timer's arc storage. A non-unate
    // arc needs four and cannot reuse that storage. Clock and sequential arcs stay exact.
    const bool flip = unary && arcs_from[i].kind == Arc_kind::combinational && arcs_from[i].sense != Sense::non_unate && arcs_to[i].sense != Sense::non_unate;
    same = arcs_from[i].from == arcs_to[i].from && arcs_from[i].to == arcs_to[i].to && arcs_from[i].kind == arcs_to[i].kind
           && (arcs_from[i].sense == arcs_to[i].sense || flip) && arcs_from[i].falling == arcs_to[i].falling;
  }
  if (!same) {
    throw std::invalid_argument(std::format("Netlist::retype: {} and {} do not have the same interface", from.name, to.name));
  }
  cell_type_[cell] = type;
}

uint32_t Netlist::append_cell(uint32_t type) {
  const auto cell = add_cell(type);
  const auto& t = types_->type(type);
  untimed_.insert(untimed_.end(), t.pin_count, t.untimed());
  pin_net_.insert(pin_net_.end(), t.pin_count, no_index);
  Edit e{Edit::Kind::append_cell, cell, 0, false, {}};
  edit_log_.push_back(std::move(e));
  return cell;
}

void Netlist::set_pin_net(uint32_t pin, uint32_t net) {
  edit_log_.push_back({Edit::Kind::pin_net, pin, pin_net_[pin], false, {}});
  pin_net_[pin] = net;
}

void Netlist::set_edited_sinks(uint32_t net, std::vector<uint32_t> sinks) {
  const auto it = edited_.find(net);
  Edit e{Edit::Kind::net_sinks, net, 0, it != edited_.end(), {}};
  if (it != edited_.end()) {
    e.sinks = it->second;
  }
  edit_log_.push_back(std::move(e));
  edited_[net] = std::move(sinks);
}

uint32_t Netlist::set_net_sinks(uint32_t driver, std::span<const uint32_t> sinks, std::vector<uint32_t>* touched, std::vector<uint32_t>* removed) {
  if (driver >= pins() || (pin_net_[driver] != no_index && net_driver_[pin_net_[driver]] != driver)) {
    throw std::invalid_argument("Netlist::set_net_sinks: the driver pin is a sink of a net");
  }
  for (const auto sink : sinks) {
    if (sink >= pins() || sink == driver || (pin_net_[sink] != no_index && net_driver_[pin_net_[sink]] == sink)) {
      throw std::invalid_argument("Netlist::set_net_sinks: a sink is the driver or a driver of another net");
    }
  }
  uint32_t net = pin_net_[driver];
  if (net == no_index) {
    net = static_cast<uint32_t>(net_driver_.size());
    net_driver_.push_back(driver);
    net_sink_start_.push_back(net_sink_start_.back());
    edit_log_.push_back({Edit::Kind::net_created, net, 0, false, {}});
    set_pin_net(driver, net);
  }
  // Most sizing edits keep the order except for a small interval. Skip the
  // unchanged ends and bound membership checks on a reordered broadcast.
  auto old = sinks_of(net);
  auto changed = sinks;
  while (!old.empty() && !changed.empty() && old.front() == changed.front()) {
    old = old.subspan(1);
    changed = changed.subspan(1);
  }
  while (!old.empty() && !changed.empty() && old.back() == changed.back()) {
    old = old.first(old.size() - 1);
    changed = changed.first(changed.size() - 1);
  }
  std::vector<uint32_t> sorted;
  if (changed.size() > 64 && old.size() > 16) {
    sorted.assign(changed.begin(), changed.end());
    std::ranges::sort(sorted);
  }
  for (const auto sink : old) {
    if (sorted.empty() ? std::ranges::find(changed, sink) == changed.end() : !std::ranges::binary_search(sorted, sink)) {
      if (removed) {
        removed->push_back(sink);
      }
      set_pin_net(sink, no_index);
    }
  }
  for (const auto sink : sinks) {
    if (const auto tied = constants_.find(sink); tied != constants_.end()) {
      edit_log_.push_back({Edit::Kind::constant, sink, 0, tied->second, {}});
      constants_.erase(tied);
    }
    const auto other = pin_net_[sink];
    if (other != no_index && other != net) {
      // It leaves the other net.
      std::vector<uint32_t> rest;
      for (const auto s : sinks_of(other)) {
        if (s != sink) {
          rest.push_back(s);
        }
      }
      set_edited_sinks(other, std::move(rest));
      if (touched != nullptr && std::find(touched->begin(), touched->end(), other) == touched->end()) {
        touched->push_back(other);
      }
    }
    if (other != net) {
      set_pin_net(sink, net);
    }
  }
  set_edited_sinks(net, std::vector<uint32_t>(sinks.begin(), sinks.end()));
  return net;
}

void Netlist::edit_rollback(size_t mark) {
  while (edit_log_.size() > mark) {
    auto e = std::move(edit_log_.back());
    edit_log_.pop_back();
    switch (e.kind) {
      case Edit::Kind::append_cell: {
        const auto first = first_pin_[e.a];
        cell_type_.pop_back();
        first_pin_.pop_back();
        pin_cell_.resize(first);
        pin_net_.resize(first);
        untimed_.resize(first);
        break;
      }
      case Edit::Kind::net_created:
        net_driver_.pop_back();
        net_sink_start_.pop_back();
        edited_.erase(e.a);
        break;
      case Edit::Kind::constant: constants_[e.a] = e.had; break;
      case Edit::Kind::pin_net : pin_net_[e.a] = e.b; break;
      case Edit::Kind::net_sinks:
        if (e.had) {
          edited_[e.a] = std::move(e.sinks);
        } else {
          edited_.erase(e.a);
        }
        break;
    }
  }
}

void Netlist::connect(uint32_t driver_pin, uint32_t sink_pin) {
  if (driver_pin >= pins() || sink_pin >= pins()) {
    throw std::invalid_argument("Netlist::connect: pin out of range");
  }
  connections_.emplace_back(driver_pin, sink_pin);
}

void Netlist::find_discrete_clock_gates() {
  using Kind = liberty::Clock_cell_kind;
  discrete_gates_.clear();
  gate_enable_storage_.clear();
  sampled_controls_.clear();
  const auto shape = [&](uint32_t cell) -> const Clock_shape& { return types_->type(type_of(cell)).clock_shape; };
  bool storage = false, combinational_gate = false;
  for (auto id : cell_type_) {
    const auto kind = types_->type(id).clock_shape.kind;
    storage |= kind == Kind::latch || kind == Kind::flip_flop;
    combinational_gate |= kind == Kind::gate;
    if (storage && combinational_gate) {
      break;
    }
  }
  if (!storage || !combinational_gate) {
    return;
  }
  std::vector<bool> clocks(nets());
  for (uint32_t c = 0; c < cells(); ++c) {
    const auto& type = types_->type(type_of(c));
    if (!type.sequential && !type.clock_gate) {
      continue;
    }
    for (uint32_t i = 0; i < type.pin_count; ++i) {
      const auto p = pin(c, i);
      if (pin_type(p).clock && net_of(p) != no_index) {
        clocks[net_of(p)] = true;
      }
    }
    for (const auto& arc : types_->arcs(type_of(c))) {
      if (arc.kind != Arc_kind::launch && arc.kind != Arc_kind::setup && arc.kind != Arc_kind::hold) {
        continue;
      }
      const auto n = net_of(pin(c, arc.from));
      if (n != no_index) {
        clocks[n] = true;
      }
    }
  }
  liberty::visit_discrete_clock_gates(
      clocks,
      [&](uint32_t n) {
        const auto p = driver_of(n), c = cell_of(p);
        return shape(c).output == local_of(p) ? c : no_index;
      },
      [&](uint32_t c) { return shape(c).kind; }, [&](uint32_t c) { return shape(c).inputs.size(); },
      [&](uint32_t c, uint32_t i) { return net_of(pin(c, shape(c).inputs[i])); }, [&](uint32_t c) { return shape(c).polarity; },
      [&](uint32_t c, uint32_t i) { return bool(shape(c).levels[i]); },
      [&](uint32_t n, uint32_t c, uint32_t ck, uint32_t ctl, const auto& en, const auto&, const auto&) {
        const auto& gate = shape(c);
        const auto& latch = shape(en.driver);
        discrete_gates_.try_emplace(driver_of(n), pin(c, gate.inputs[ck]), pin(c, gate.inputs[ctl]), pin(en.driver, latch.inputs[0]),
                                    pin(en.driver, latch.inputs[1]), gate.polarity != gate.levels[ck],
                                    gate.levels[ctl] != (en.steps.back().inverted != latch.inverted_data));
        gate_enable_storage_[en.driver].push_back(pin(c, gate.inputs[ck]));
        if (latch.kind == Kind::flip_flop) {
          sampled_controls_.insert(pin(c, gate.inputs[ctl]));
        }
      });
}

namespace {
// By driver and then by sink. Both are pin numbers, so two counting passes sort them.
void sort_connections(std::vector<std::pair<uint32_t, uint32_t>>& connections, size_t pins) {
  std::vector<uint32_t> at(pins + 1);
  std::vector<std::pair<uint32_t, uint32_t>> sorted(connections.size());
  for (const auto key : {&std::pair<uint32_t, uint32_t>::second, &std::pair<uint32_t, uint32_t>::first}) {
    std::ranges::fill(at, 0);
    for (const auto& connection : connections) {
      ++at[connection.*key + 1];
    }
    std::partial_sum(at.begin(), at.end(), at.begin());
    for (const auto& connection : connections) {
      sorted[at[connection.*key]++] = connection;
    }
    connections.swap(sorted);
  }
}
}  // namespace

void Netlist::finalize() {
  const size_t pin_count = pins();
  pin_net_.assign(pin_count, no_index);
  net_driver_.clear();
  net_sink_start_.clear();
  net_sinks_.clear();

  // Nets in driver order, sinks in pin order: the same netlist always gives the same arrays.
  sort_connections(connections_, pin_count);
  connections_.erase(std::unique(connections_.begin(), connections_.end()), connections_.end());
  for (const auto& [driver, sink] : connections_) {
    if (pin_net_[sink] != no_index) {
      diagnostics_.push_back(std::format("pin {} has more than one driver: the first is kept", sink));
      continue;
    }
    if (pin_net_[driver] == no_index) {
      pin_net_[driver] = static_cast<uint32_t>(net_driver_.size());
      net_driver_.push_back(driver);
      net_sink_start_.push_back(static_cast<uint32_t>(net_sinks_.size()));
    } else if (net_driver_[pin_net_[driver]] != driver) {
      // A pin is the driver of a net or a sink of one, not both (no bidirectional pins).
      diagnostics_.push_back(std::format("pin {} is both a driver and a sink: the connection to {} is ignored", driver, sink));
      continue;
    }
    // Drivers are sorted, so the net of this driver is the last one made.
    pin_net_[sink] = pin_net_[driver];
    net_sinks_.push_back(sink);
  }
  net_sink_start_.push_back(static_cast<uint32_t>(net_sinks_.size()));
  connections_.clear();
  connections_.shrink_to_fit();

  find_discrete_clock_gates();

  // Cells the engine does not time.
  untimed_.assign(pin_count, 0);
  untimed_cells_ = 0;
  for (uint32_t cell = 0; cell < cells(); ++cell) {
    const auto& type = types_->type(cell_type_[cell]);
    if (type.untimed() || opaque_gating_latch(cell)) {
      if (!gating_latch(cell)) {
        ++untimed_cells_;
      }
      for (uint32_t p = first_pin_[cell]; p < first_pin_[cell + 1]; ++p) {
        untimed_[p] = 1;
      }
    }
  }
  // The two inputs acquire timing. Data propagation through a latch Q without its arcs remains cut.
  unchecked_clock_gate_ = false;
  // One gate can have multiple independently sampled enables. Check each storage
  // element even when the output-to-clock association is already known.
  for (const auto& [cell, clocks] : gate_enable_storage_) {
    const auto& type = types_->type(type_of(cell));
    const auto& shape = type.clock_shape;
    const auto clock = shape.inputs[0], data = shape.inputs[1];
    const bool falling = type.latch ? !shape.polarity : shape.polarity;
    bool setup = false, hold = false;
    for (const auto& arc : types_->arcs_into(type_of(cell), data)) {
      if (arc.from != clock || arc.falling != falling) {
        continue;
      }
      setup |= arc.kind == Arc_kind::setup;
      hold |= arc.kind == Arc_kind::hold;
    }
    unchecked_clock_gate_ |= !setup || !hold;
    untimed_[pin(cell, data)] = untimed_[pin(cell, clock)] = 0;
  }
  if (unchecked_clock_gate_) {
    diagnostics_.emplace_back("a discrete clock gate lacks a supported closing-edge setup or hold check");
  }
  if (untimed_cells_ != 0) {
    diagnostics_.push_back(std::format("{} cells (latches, memories, clock gates) are not timed", untimed_cells_));
  }

  levelize();
  if (!loop_pins_.empty()) {
    diagnostics_.push_back(std::format("{} combinational loops were cut, at {} pins: the timing through them is approximate", loops_, loop_pins_.size()));
  }
}

void Netlist::levelize() {
  const size_t pin_count = pins();
  // Levelization (Kahn): the edges are net edges (driver -> sink) and the delay arcs inside a cell. The arcs of a cell
  // the engine does not time (above) are no edges: the engine never propagates through it (its pins keep their seed),
  // so a latch-based register file is no combinational loop, and no cut through it can move with the cell order.
  // Only the clock goes through a recognized clock gate, its enable ends there. An enable that depends on the registers
  // behind the gate is no loop either.
  const auto timed_arc = [](const Arc& arc) { return arc.kind == Arc_kind::combinational || arc.kind == Arc_kind::launch; };
  const auto timed_cell = [&](uint32_t cell) { return !types_->type(type_of(cell)).untimed() && !opaque_gating_latch(cell); };
  std::vector<uint32_t> gate_clock(discrete_gates_.empty() ? 0 : pin_count, no_index);  // of the output of such a gate
  for (const auto& [output, gate] : discrete_gates_) {
    gate_clock[output] = gate.clock;
  }
  const auto passes = [&](uint32_t from, uint32_t to) { return gate_clock.empty() || gate_clock[to] == no_index || gate_clock[to] == from; };
  std::vector<uint32_t> waiting(pin_count, 0);
  for (uint32_t p = 0; p < pin_count; ++p) {
    if (pin_net_[p] != no_index && net_driver_[pin_net_[p]] != p) {
      ++waiting[p];
    }
  }
  // A wide cell has dozens of arcs, one per condition, between two pins: count them once per type.
  std::vector<std::vector<uint32_t>> arcs_into(types_->types());
  for (uint32_t cell = 0; cell < cells(); ++cell) {
    if (!timed_cell(cell)) {
      continue;
    }
    const auto type = cell_type_[cell];
    const uint32_t count = first_pin_[cell + 1] - first_pin_[cell];
    auto& into = arcs_into[type];
    if (into.empty() && count != 0) {
      into.resize(count);
      for (uint32_t local = 0; local < count; ++local) {
        for (const auto& link : types_->links_into(type, local)) {
          into[local] += link.timed;
        }
      }
    }
    for (uint32_t local = 0; local < count; ++local) {
      waiting[first_pin_[cell] + local] += into[local];
    }
  }
  for (const auto& [output, gate] : discrete_gates_) {
    const uint32_t cell = pin_cell_[output];
    if (timed_cell(cell)) {
      for (const auto& link : types_->links_into(cell_type_[cell], output - first_pin_[cell])) {
        if (first_pin_[cell] + link.pin != gate.clock) {
          waiting[output] -= link.timed;
        }
      }
    }
  }
  order_.clear();
  order_.reserve(pin_count);
  std::vector<uint8_t> queued(pin_count, 0);
  for (uint32_t p = 0; p < pin_count; ++p) {
    if (waiting[p] == 0) {
      order_.push_back(p);
      queued[p] = 1;
    }
  }
  loop_pins_.clear();
  loops_ = 0;
  level_start_.clear();
  uint32_t cursor = 0;  // every pin below it is queued
  // The pins in dependency order. When none is ready, the rest sit on combinational loops or behind one. A pin
  // behind a loop is never released: cutting it would drop the paths into it (a register there loses its setup
  // check) and leave the loop closed. Every pin that waits has a fan-in that waits, so going back from any of them
  // closes a loop. One pin of that loop is released as if its remaining fan-in were done (the arcs into it from pins
  // not yet ordered are cut), and the walk goes on. The output of a cell the paths already reach by another input loses
  // the feedback alone. Released anywhere else, a pin takes the paths that enter the loop before it along. Among equals
  // it is the pin with the fewest arcs still waiting; the rule only depends on the netlist.
  const auto waiting_fanin = [&](uint32_t p) {
    if (const auto net = pin_net_[p]; net != no_index && net_driver_[net] != p && !queued[net_driver_[net]]) {
      return net_driver_[net];
    }
    const uint32_t cell = pin_cell_[p];
    if (timed_cell(cell)) {
      for (const auto& arc : types_->arcs_into(cell_type_[cell], p - first_pin_[cell])) {
        if (timed_arc(arc) && passes(first_pin_[cell] + arc.from, p) && !queued[first_pin_[cell] + arc.from]) {
          return first_pin_[cell] + arc.from;
        }
      }
    }
    return no_index;
  };
  const auto entered = [&](uint32_t p) {
    const uint32_t cell = pin_cell_[p];
    return timed_cell(cell) && std::ranges::any_of(types_->arcs_into(cell_type_[cell], p - first_pin_[cell]), [&](const Arc& arc) {
             return timed_arc(arc) && passes(first_pin_[cell] + arc.from, p) && queued[first_pin_[cell] + arc.from];
           });
  };
  // The k-th pin that waits for `p`, or no_index.
  const auto reader = [&](uint32_t p, size_t k) {
    if (const auto net = pin_net_[p]; net != no_index && net_driver_[net] == p) {
      const auto sinks = sinks_of(net);
      if (k < sinks.size()) {
        return sinks[k];
      }
      k -= sinks.size();
    }
    const uint32_t cell = pin_cell_[p];
    if (timed_cell(cell)) {
      for (const auto& link : types_->links_from(cell_type_[cell], p - first_pin_[cell])) {
        const uint32_t out = first_pin_[cell] + link.pin;
        if (link.timed != 0 && passes(p, out) && k-- == 0) {
          return out;
        }
      }
    }
    return no_index;
  };
  // Groups of pins that all wait for each other (strongly connected components), among the ones nothing releases.
  const auto count_loops = [&] {
    struct Visit {
      uint32_t pin;
      size_t next = 0;
    };
    uint32_t loops = 0, seen = 0;
    std::vector<uint32_t> index(pin_count, 0), low(pin_count, 0), open;
    std::vector<uint8_t> is_open(pin_count, 0);
    std::vector<Visit> walk;
    const auto enter = [&](uint32_t p) {
      index[p] = low[p] = ++seen;
      is_open[p] = 1;
      open.push_back(p);
      walk.push_back({p});
    };
    for (uint32_t root = 0; root < pin_count; ++root) {
      if (queued[root] || index[root] != 0) {
        continue;
      }
      enter(root);
      while (!walk.empty()) {
        const uint32_t p = walk.back().pin;
        if (const uint32_t to = reader(p, walk.back().next++); to != no_index) {
          if (!queued[to] && index[to] == 0) {
            enter(to);
          } else if (is_open[to]) {
            low[p] = std::min(low[p], index[to]);
          }
          continue;
        }
        walk.pop_back();
        if (!walk.empty()) {
          low[walk.back().pin] = std::min(low[walk.back().pin], low[p]);
        }
        if (low[p] == index[p]) {
          loops += open.back() != p;
          for (uint32_t of_loop = no_index; of_loop != p;) {
            of_loop = open.back();
            open.pop_back();
            is_open[of_loop] = 0;
          }
        }
      }
    }
    return loops;
  };
  std::vector<uint32_t> trail, place;  // the walk back, and one past the place of each pin in it
  for (size_t head = 0, level_end = 0;;) {
    if (head == order_.size()) {
      while (cursor < pin_count && queued[cursor]) {
        ++cursor;
      }
      if (cursor == pin_count) {
        break;
      }
      if (loop_pins_.empty()) {
        loops_ = count_loops();
      }
      place.resize(pin_count);
      trail.clear();
      uint32_t at = cursor;
      while (at != no_index && place[at] == 0) {
        trail.push_back(at);
        place[at] = static_cast<uint32_t>(trail.size());
        at = waiting_fanin(at);
      }
      uint32_t best = cursor;
      if (at != no_index) {
        const auto rank = [&](uint32_t p) { return std::tuple{!entered(p), waiting[p], p}; };
        best = *std::ranges::min_element(std::span{trail}.subspan(place[at] - 1), {}, rank);
      }
      for (const auto p : trail) {
        place[p] = 0;
      }
      loop_pins_.push_back(best);
      waiting[best] = 0;
      queued[best] = 1;
      order_.push_back(best);
    }
    if (head == level_end) {  // the queue holds exactly what the pins of the level before released
      level_start_.push_back(static_cast<uint32_t>(head));
      level_end = order_.size();
    }
    const uint32_t p = order_[head++];
    if (pin_net_[p] != no_index && net_driver_[pin_net_[p]] == p) {
      for (const auto sink : sinks_of(pin_net_[p])) {
        if (!queued[sink] && --waiting[sink] == 0) {
          order_.push_back(sink);
          queued[sink] = 1;
        }
      }
    }
    const uint32_t cell = pin_cell_[p];
    const uint32_t local = p - first_pin_[cell];
    if (!timed_cell(cell)) {
      continue;
    }
    for (const auto& link : types_->links_from(cell_type_[cell], local)) {
      const uint32_t out = first_pin_[cell] + link.pin;
      if (link.timed != 0 && passes(p, out) && !queued[out] && (waiting[out] -= link.timed) == 0) {
        order_.push_back(out);
        queued[out] = 1;
      }
    }
  }
}

void Netlist::commit_edits() {
  if (edit_log_.empty()) {
    return;
  }
  std::vector<uint32_t> start, sinks;
  start.reserve(net_driver_.size() + 1);
  sinks.reserve(net_sinks_.size());
  for (uint32_t net = 0; net < net_driver_.size(); ++net) {
    start.push_back(static_cast<uint32_t>(sinks.size()));
    const auto of = sinks_of(net);
    sinks.insert(sinks.end(), of.begin(), of.end());
    std::sort(sinks.begin() + start.back(), sinks.end());
  }
  start.push_back(static_cast<uint32_t>(sinks.size()));
  net_sink_start_ = std::move(start);
  net_sinks_ = std::move(sinks);
  edited_.clear();
  edit_log_.clear();
  levelize();
}

size_t Netlist::bytes() const {
  const auto of = [](const auto& vector) { return vector.capacity() * sizeof(typename std::decay_t<decltype(vector)>::value_type); };
  return of(cell_type_) + of(first_pin_) + of(pin_cell_) + of(pin_net_) + of(net_driver_) + of(net_sink_start_) + of(net_sinks_) + of(order_) + of(untimed_);
}

}  // namespace livehd::timing::fast
