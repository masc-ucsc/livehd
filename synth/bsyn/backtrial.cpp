// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backtrial.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <limits>

#include "host_mem.hpp"
#include "node_util.hpp"

namespace livehd::bsyn {
namespace {
constexpr uint32_t none = fast::no_index;
}

Trial_session::Trial_session(Timer& timer, const Score& seed, const Score& current)
    : timer_(timer)
    , b_(timer.timing.bound())
    , nl_(*b_.netlist)
    , engine_(timer.timing.engine())
    , star_(nl_, timer.in.wire, b_.cell_context, b_.cell_place)
    , seed_(seed)
    , current_(current)
    , read_(std::make_shared<Read>())
    , limits_(timer.in.virtual_data_limits ? nullptr : std::make_shared<std::vector<uint32_t>>(timer.net_limits()))
    , area_(current.area - current.buffer_area) {
  for (uint32_t g = 0; g < timer.cells.size(); ++g) {
    type_.push_back(nl_.types().find(timer.cells.gate(g).name));
  }
  absl::flat_hash_map<uint32_t, Excess> nets;
  for (const auto& pin : engine_.electrical_pins()) {
    if (const auto net = nl_.net_of(pin.pin); net != none) {
      auto& at = nets[net];
      at.count += pin.count;
      at.worst = std::max(at.worst, pin.excess);
    }
  }
  auto over = std::make_shared<absl::flat_hash_map<uint32_t, Excess>>();
  for (const auto& [net, excess] : nets) {
    over->emplace(nl_.driver_of(net), excess);
    for (const auto sink : nl_.sinks_of(net)) {
      over->emplace(sink, excess);
    }
  }
  over_ = std::move(over);
  if (timer.options.mode == Mode::cells) {
    crossings_ = std::make_shared<absl::flat_hash_map<uint32_t, Timer::Crossing>>(timer.crossings());
    if ((timer.options.cell_sweeps || timer.options.cell_trade) && !engine_.constraints().single_period()) {
      guards_ = std::make_shared<fast::Engine::Setup_guards>(engine_.setup_guards(timer.options.match_window_percent, true));
    }
  }
  const void* last = nullptr;
  std::vector<uint32_t>* list = nullptr;
  for (uint32_t c = 0; c < nl_.cells(); ++c) {
    if (b_.cell_node[c].is_invalid()) {
      continue;
    }
    if (const auto* graph = b_.cell_node[c].get_graph(); graph != last) {
      last = graph;
      list = &modules_[std::string(graph->get_name())];
    }
    list->push_back(c);
  }
  auto floors = std::make_shared<std::vector<Floor>>();
  timer.each_endpoint([&](uint32_t pin, const std::string& name) {
    const auto in = [&](const Score& score) -> const Endpoint* {
      const auto at = score.endpoints.find(name);
      return at == score.endpoints.end() || !std::isfinite(at->second.setup) ? nullptr : &at->second;
    };
    const Floor floor{engine_.endpoint_place(pin), in(seed), in(current)};
    if (floor.seed || floor.current) {
      floors->push_back(floor);
    }
  });
  std::ranges::sort(*floors, {}, &Floor::place);
  floors_ = std::move(floors);
  begin();
}

Trial_session::Trial_session(const Trial_session& from, const fast::Netlist& netlist, fast::Engine& engine, std::mutex& graph)
    : timer_(from.timer_)
    , b_(from.b_)
    , nl_(netlist)
    , engine_(engine)
    , star_(nl_, timer_.in.wire, b_.cell_context, b_.cell_place)
    , seed_(from.seed_)
    , current_(from.current_)
    , type_(from.type_)
    , modules_(from.modules_)
    , read_(from.read_)
    , floors_(from.floors_)
    , guards_(from.guards_)
    , limits_(from.limits_)
    , over_(from.over_)
    , crossings_(from.crossings_)
    , area_(from.area_)
    , copy_(true)
    , graph_(&graph) {
  begin();
}

void Trial_session::begin() {
  start_ = engine_.mark();
  engine_.replan_edited_trees(true);
  engine_.defer_required(true);
  saved_.push_back({start_, 0, 0, area_});
}

Trial_session::~Trial_session() {
  engine_.group_edits(false);
  engine_.rollback(start_);
  engine_.defer_required(false);
  engine_.replan_edited_trees(false);
}

size_t Trial_session::mark() {
  engine_.group_edits(false);
  const auto at = engine_.mark();
  saved_.push_back({at, added_.size(), gone_.size(), area_});
  return at;
}

void Trial_session::undo(size_t to) {
  engine_.group_edits(false);
  engine_.rollback(to);
  while (saved_.size() > 1 && saved_.back().mark > to) {
    saved_.pop_back();
  }
  const auto& at = saved_.back();
  added_.resize(at.added);
  while (gone_.size() > at.gone) {
    gone_set_.erase(gone_.back());
    gone_.pop_back();
  }
  area_ = at.area;
}

void Trial_session::keep() {
  if (copy_) {
    engine_.accept_edits();
    start_ = engine_.mark();
    saved_.assign(1, {start_, added_.size(), gone_.size(), area_});
    return;
  }
  // Dropping entries reads the whole journal: wait until it has doubled.
  if (engine_.journaled() - start_ < 2 * kept_ + (size_t{1} << 16U)) {
    return;
  }
  (void)engine_.mark();  // settle first: the mark saved below is a state to return to
  engine_.squash(start_);
  kept_ = engine_.journaled() - start_;
  saved_.resize(1);
  saved_.push_back({engine_.journaled(), added_.size(), gone_.size(), area_});
}

Trial_session::Result Trial_session::result() { return {engine_.wns(), engine_.tns(), area_ + engine_.virtual_buffer_area()}; }

bool Trial_session::protects(const Result& next) {
  engine_.settle_slack();
  constexpr float eps = 0.0001f;
  const bool yields = next.total > current_.total + eps && next.worst + eps >= timer_.options.least_worst;
  if (guards_ && !engine_.preserves_guards(saved_.back().mark, *guards_, yields ? timer_.options.yield : 0)) {
    return false;
  }
  Score now{};
  now.worst = next.worst;
  now.total = next.total;
  return std::ranges::all_of(*floors_, [&](const Floor& floor) {
    const float setup = engine_.endpoint_slack_at(floor.place);
    if (!std::isfinite(setup)) {
      return false;
    }
    // The design that the trials start from can be below the floor of the seed: accept() leaves room for what the size of
    // the cells does to all wires. A trial does not answer for that.
    const float start = floor.current ? floor.current->setup : std::numeric_limits<float>::infinity();
    if (setup + eps >= std::min(floor.current ? start : floor.seed->setup, 0.f)) {
      return true;  // nearly all of them: a trial moves few endpoints
    }
    const auto keeps = [&](const Endpoint* e, const Score& from) { return !e || setup + eps >= std::min(start, setup_floor(*e, from, now, timer_.options)); };
    return keeps(floor.seed, seed_) && keeps(floor.current, current_);
  });
}

bool Trial_session::crowded(uint32_t net) const {
  const auto at = crossings_ ? crossings_->find(net) : absl::flat_hash_map<uint32_t, Timer::Crossing>::const_iterator{};
  if (!crossings_ || at == crossings_->end()) {
    return false;
  }
  const auto place = [&](uint32_t cell) {
    if (cell >= b_.cell_node.size()) {
      cell = std::ranges::lower_bound(added_, cell, {}, &Added::cell)->root;
    }
    return std::pair{b_.cell_context[cell], b_.cell_color[cell]};
  };
  const auto source = place(nl_.cell_of(nl_.driver_of(net)));
  const auto& cells = timer_.cells.cells();
  size_t remote = 0;
  bool held = at->second.always;
  for (const auto sink : nl_.sinks_of(net)) {
    const auto cell = nl_.cell_of(sink);
    const auto type = nl_.type_of(cell);
    const auto gate = timer_.gate[type];
    held |= gate != none && (cells.is_identity(gate) || cells.is_inverter(gate));
    // A design output is a load, never another reading partition.
    const bool port = cell < b_.cell_node.size() && b_.cell_node[cell].is_invalid() && !nl_.types().type(type).memory;
    remote += !port && place(cell) != source;
  }
  return held && remote > at->second.remote;
}

bool Trial_session::within_limits() {
  engine_.settle_slack();
  absl::flat_hash_set<uint32_t> nets;
  for (size_t i = saved_.back().added; i < added_.size(); ++i) {
    const auto c = added_[i].cell;
    for (auto pin = nl_.first_pin(c); pin < nl_.first_pin(c + 1); ++pin) {
      if (const auto net = nl_.net_of(pin); net != none && nl_.driver_of(net) != none) {
        nets.insert(net);
      }
    }
  }
  return std::ranges::all_of(nets, [&](uint32_t net) {
    if (crowded(net)) {
      return false;
    }
    // An edit gives the net another number and may replace its driver. The pins it keeps tell how the net was.
    Excess before, now;
    const auto add = [&](uint32_t pin) {
      if (const auto at = over_->find(pin); at != over_->end()) {
        before.count = std::max(before.count, at->second.count);
        before.worst = std::max(before.worst, at->second.worst);
      }
      const auto excess = engine_.pin_electrical(pin);
      now.count += excess.count;
      now.worst = std::max(now.worst, excess.excess);
    };
    add(nl_.driver_of(net));
    std::ranges::for_each(nl_.sinks_of(net), add);
    return now.count <= before.count && now.worst <= before.worst + 0.0001f;
  });
}

const std::vector<uint32_t>* Trial_session::named(const std::string& module, std::string_view name) {
  auto [it, fresh] = names_.try_emplace(module);
  if (fresh) {
    // Held while reading: the other lanes want the same module.
    const std::scoped_lock found(read_->guard);
    auto& names = read_->names[module];
    if (!names) {
      const auto lock = graph_ ? std::unique_lock(*graph_) : std::unique_lock<std::mutex>();
      auto made = std::make_shared<Names>();
      if (const auto cells = modules_.find(module); cells != modules_.end()) {
        for (const auto c : cells->second) {
          (*made)[b_.cell_node[c].get_name()].push_back(c);
        }
      }
      names = std::move(made);
    }
    it->second = names;
  }
  const auto at = it->second->find(name);
  return at == it->second->end() ? nullptr : &at->second;
}

const Cut* Trial_session::window(const Edit& edit, const std::vector<uint32_t>& members) {
  const auto read = [&]() -> std::shared_ptr<const Cut> {
    const auto lock = graph_ ? std::unique_lock(*graph_) : std::unique_lock<std::mutex>();
    std::vector<Node> nodes;
    for (const auto c : members) {
      if (b_.cell_node[c].is_invalid()) {
        return nullptr;
      }
      nodes.push_back(b_.cell_node[c]);
    }
    Pin input;
    if (edit.cross && edit.cone.size() > 1) {
      input = nodes.back().get_sink_pin(edit.cross->input).get_driver_pin();
    }
    auto cut = read_cut(nodes, edit.cone, timer_.cells, input);
    return cut ? std::make_shared<const Cut>(std::move(*cut)) : nullptr;
  };
  // A window that crosses a boundary also depends on the port it crosses at.
  auto key = members;
  if (edit.cross) {
    key.push_back(none);
    key.push_back(nl_.pin(members.back(), edit.cross->input));
  }
  auto [mine, fresh] = cuts_.try_emplace(key);
  if (fresh) {
    bool known = false;
    {
      const std::scoped_lock found(read_->guard);
      if (const auto at = read_->cuts.find(key); at != read_->cuts.end()) {
        mine->second = at->second;
        known = true;
      }
    }
    if (!known) {
      mine->second = read();
      const std::scoped_lock found(read_->guard);
      read_->cuts.try_emplace(std::move(key), mine->second);
    }
  }
  return mine->second.get();
}

uint32_t Trial_session::find(const std::string& module, std::string_view name, uint32_t context) {
  if (const auto* cells = named(module, name)) {
    for (const auto c : *cells) {
      if (b_.cell_context[c] == context) {
        return c;
      }
    }
  }
  return none;
}

void Trial_session::connect(uint32_t driver, std::vector<uint32_t> sinks) {
  // The order a fresh binding sums the loads in.
  std::ranges::sort(sinks);
  const size_t C = nl_.types().corners();
  std::vector<float> cap(C, 0.f), resistance(sinks.size(), 0.f);
  if (timer_.in.wire.active() && !sinks.empty()) {
    star_.net(nl_, driver, sinks, cap, resistance);
    const auto scale = static_cast<float>(timer_.spacing().first);
    std::ranges::for_each(cap, [&](float& c) { c *= scale; });
    std::ranges::for_each(resistance, [&](float& r) { r *= scale; });
  }
  const std::vector<float> no_delay(sinks.size() * C, 0.f);
  engine_.set_net(driver, sinks, cap, no_delay, no_delay, resistance);
}

bool Trial_session::apply(const Edit& lead, std::span<const Edit> others, unsigned revision) {
  const auto at = saved_.back().mark;
  engine_.group_edits(true);
  bool ok = false;
  try {
    ok = place(lead, revision);
    for (const auto& edit : others) {
      ok = ok && place(edit, ++revision);
    }
    if (ok) {
      engine_.settle_slack();
    }
  } catch (const std::domain_error&) {  // no place in the order for a pin
    ok = false;
  }
  engine_.group_edits(false);
  if (!ok) {
    undo(at);
  }
  return ok;
}

bool Trial_session::place(const Edit& edit, unsigned revision) {
  if (edit.cone.empty()) {
    return false;
  }
  const auto* roots = named(edit.module, edit.cone.back().name);
  if (!roots || roots->empty()) {
    return false;
  }
  const auto occurrences = *roots;
  // The pin roles of the cone, from one occurrence: they are the same in all.
  std::vector<uint32_t> members;
  for (size_t i = 0; i < edit.cone.size(); ++i) {
    auto c = none;
    if (i + 1 == edit.cone.size()) {
      c = occurrences.front();
    } else if (edit.cross) {
      const auto p = nl_.pin(occurrences.front(), edit.cross->input);
      const auto net = p == none ? none : nl_.net_of(p);
      c = net == none || nl_.driver_of(net) == none ? none : nl_.cell_of(nl_.driver_of(net));
    } else {
      c = find(edit.module, edit.cone[i].name, b_.cell_context[occurrences.front()]);
    }
    if (c == none || c >= b_.cell_node.size()) {
      return false;
    }
    members.push_back(c);
  }
  const auto* cut = window(edit, members);
  if (!cut || cut->leaves.size() != edit.request.variables) {
    return false;
  }
  return std::ranges::all_of(occurrences, [&](uint32_t root) { return place(edit, *cut, root, revision); });
}

bool Trial_session::place(const Edit& edit, const Cut& cut, uint32_t root, unsigned revision) {
  const auto& cells = timer_.cells;
  const auto context = b_.cell_context[root];
  const auto net_driver = [&](uint32_t pin) {
    const auto net = pin == none ? none : nl_.net_of(pin);
    return net == none ? none : nl_.driver_of(net);
  };
  const auto variables = edit.request.variables;
  std::vector<uint32_t> cone, outputs;
  for (size_t i = 0; i < edit.cone.size(); ++i) {
    auto c = root;
    if (i + 1 != edit.cone.size()) {
      if (edit.cross) {
        const auto d = net_driver(nl_.pin(root, edit.cross->input));
        c = d == none ? none : nl_.cell_of(d);
      } else {
        c = find(edit.module, edit.cone[i].name, context);
      }
    }
    const auto gate = edit.cone[i].gate;
    if (c == none || removed(c) || gate >= type_.size() || timer_.gate[nl_.type_of(c)] != gate) {
      return false;
    }
    cone.push_back(c);
    outputs.push_back(nl_.pin(c, cells.cells().type(gate).output));
  }
  // The signals the plan reads: the leaves, then the cone gates it may reuse. A new gate that reads one of them takes the place of a gate
  // of the cone. If that one stays on the driver of a tree, the new one does (see install).
  std::vector<uint32_t> values(variables, none);
  std::vector<uint8_t> direct(variables + cone.size());
  for (size_t i = 0; i < cone.size(); ++i) {
    const auto& names = cells.cells().type(edit.cone[i].gate).inputs;
    for (size_t j = 0; j < names.size(); ++j) {
      const auto d = net_driver(nl_.pin(cone[i], names[j]));
      const auto v = cut.inputs[i][j];
      if (d == none || (v >= variables && d != outputs[v - variables])) {
        return false;  // an earlier member of this trial changed the cone
      }
      direct[v] |= engine_.chosen_root_sink(nl_.pin(cone[i], names[j]));
      if (v < variables) {
        if (values[v] != none && values[v] != d) {
          return false;
        }
        values[v] = d;
      }
    }
  }
  if (std::ranges::find(values, none) != values.end()) {
    return false;
  }
  for (size_t i = variables; i < edit.request.available.size(); ++i) {
    values.push_back(outputs[i - variables]);
  }

  struct Join {
    uint32_t driver;
    std::vector<uint32_t> sinks;
    uint32_t tree_of = none;  // the net whose driver this one replaces
  };
  std::vector<Join> joins;
  const auto join = [&](uint32_t driver) -> Join& {
    auto at = std::ranges::find(joins, driver, &Join::driver);
    if (at == joins.end()) {
      joins.push_back({driver, {}});
      return joins.back();
    }
    return *at;
  };
  const auto add = [&](uint32_t type, unsigned id) {
    const auto c = engine_.add_cell(type);
    star_.inherit_color(c, root);
    area_ += nl_.types().type(type).area;
    added_.push_back({c, context, root, revision, std::format("bs{}_{}", revision, id)});
    return c;
  };
  const auto read = [&](unsigned value, uint32_t sink) {
    join(values.at(value)).sinks.push_back(sink);
    if (value < edit.request.available.size() && direct[value]) {
      engine_.keep_on_driver(sink);
    }
  };
  const auto readers = [&](uint32_t output) {
    const auto net = nl_.net_of(output);
    const auto sinks = net == none ? std::span<const uint32_t>{} : nl_.sinks_of(net);
    return std::vector<uint32_t>(sinks.begin(), sinks.end());
  };
  // Only pre-existing nets have a limit in this snapshot. The plan appends new values below.
  std::vector<std::pair<uint32_t, size_t>> check;
  for (const auto v : values) {
    join(v);  // existing drivers are connected before the new cells they feed
    const auto net = nl_.net_of(v);
    if (limits_ && net < limits_->size() && (*limits_)[net] >= 2) {
      check.emplace_back(net, std::max<size_t>((*limits_)[net], nl_.sinks_of(net).size()));
    }
  }
  if (edit.pair) {
    const auto& pair = *edit.pair;
    const auto type = nl_.types().find(pair.name);
    if (type == none || cone.size() < 2) {
      return false;
    }
    if (edit.binding.inverters() && (edit.inverter >= type_.size() || type_[edit.inverter] == none)) {
      return false;
    }
    unsigned id = 0;
    const auto invert = [&] {
      const auto& stage = cells.cells().type(edit.inverter);
      const auto inverter = add(type_[edit.inverter], id++);
      return std::pair{nl_.pin(inverter, stage.inputs[0]), nl_.pin(inverter, stage.output)};
    };
    const auto c = add(type, id++);
    for (size_t k = 0; k < pair.inputs.size(); ++k) {
      const auto p = nl_.pin(c, pair.inputs[k]);
      if (p == none) {
        return false;
      }
      if ((edit.binding.negated >> k) & 1U) {
        const auto [input, output] = invert();
        read(edit.binding.inputs[k], input);
        join(output).sinks.push_back(p);
      } else {
        read(edit.binding.inputs[k], p);
      }
    }
    for (unsigned l = 0; l < 2; ++l) {
      const auto from = outputs[cone.size() - 1 - (l ^ edit.binding.first)];
      auto p = nl_.pin(c, pair.lanes[l].output);
      if (p == none) {
        return false;
      }
      if ((edit.binding.flipped >> l) & 1U) {
        const auto [input, output] = invert();
        join(p).sinks.push_back(input);
        p = output;
      }
      auto& to = join(p);
      to.sinks = readers(from);
      to.tree_of = nl_.net_of(from);
    }
  } else {
    std::vector<uint32_t> moved;
    for (const auto& move : edit.move) {
      const auto c = find(edit.module, move.instance, context);
      const auto p = c == none || removed(c) ? none : nl_.pin(c, move.pin);
      if (p == none || net_driver(p) != outputs.back()) {
        return false;
      }
      moved.push_back(p);
    }
    if (moved.empty()) {
      moved = readers(outputs.back());
    }
    // A step a former member of the transaction built on the same nets (see install).
    const auto shared = [&](const Step& step) {
      const Added* best = nullptr;
      if (!edit.share || !edit.group || edit.group > revision || step.inputs.empty()) {
        return best;
      }
      const auto& names = cells.cells().type(step.gate).inputs;
      for (const auto& a : added_) {
        if (a.context != context || a.owner >= revision || a.owner + edit.group < revision || nl_.type_of(a.cell) != type_[step.gate] || removed(a.cell)
            || (best && best->name <= a.name)) {
          continue;
        }
        bool same = true;
        for (size_t k = 0; same && k < step.inputs.size(); ++k) {
          same = net_driver(nl_.pin(a.cell, names[k])) == values[step.inputs[k]];
        }
        const auto net = nl_.net_of(nl_.pin(a.cell, cells.cells().type(step.gate).output));
        if (same && net != none && nl_.sinks_of(net).size() < edit.share) {
          best = &a;
        }
      }
      return best;
    };
    for (unsigned at = 0; at < edit.plan.steps.size(); ++at) {
      const auto& step = edit.plan.steps[at];
      if (step.gate >= type_.size() || type_[step.gate] == none) {
        return false;
      }
      const auto& type = cells.cells().type(step.gate);
      if (at + edit.request.available.size() != edit.plan.output) {
        if (const auto* built = shared(step)) {
          values.push_back(nl_.pin(built->cell, type.output));
          join(values.back());
          continue;
        }
      }
      const auto c = add(type_[step.gate], at);
      for (size_t k = 0; k < step.inputs.size(); ++k) {
        read(step.inputs[k], nl_.pin(c, type.inputs[k]));
      }
      values.push_back(nl_.pin(c, type.output));
      join(values.back());
    }
    auto& to = join(values.at(edit.plan.output));
    to.sinks.insert(to.sinks.end(), moved.begin(), moved.end());
    to.tree_of = nl_.net_of(outputs.back());
  }
  // Existing drivers first, then the new cells in the order of the plan.
  for (auto& j : joins) {
    if (j.sinks.empty()) {
      continue;
    }
    const bool fresh = nl_.net_of(j.driver) == none;
    auto sinks = readers(j.driver);
    sinks.insert(sinks.end(), j.sinks.begin(), j.sinks.end());
    connect(j.driver, std::move(sinks));
    if (fresh) {
      const bool replaces = j.tree_of != none;
      engine_.inherit_tree(nl_.net_of(j.driver), replaces ? j.tree_of : nl_.net_of(outputs.back()), replaces);
    }
  }
  // Release the cone cells that lost their last reader. The edit moves every reader of the gates it replaces, or the
  // listed ones. Another gate that drives a port stays in the graph even if nothing reads that port.
  const size_t replaced = !edit.move.empty() ? 0 : edit.pair ? 2 : 1;
  for (size_t i = cone.size(); i--;) {
    const bool port = !edit.cross && i + replaced < cone.size() && cut.exported[i];
    if ((edit.cross && i == 0 && !edit.cross->writes_source) || port || !readers(outputs[i]).empty()) {
      continue;
    }
    const auto c = cone[i];
    for (const auto& name : cells.cells().type(edit.cone[i].gate).inputs) {
      const auto p = nl_.pin(c, name);
      const auto d = net_driver(p);
      if (d == none) {
        continue;
      }
      auto rest = readers(d);
      std::erase(rest, p);
      connect(d, std::move(rest));
    }
    area_ -= nl_.types().type(nl_.type_of(c)).area;
    gone_.push_back(c);
    gone_set_.insert(c);
  }
  // The published netlist holds every net to its limit. A batch is only checked as a whole, where the edit to blame is
  // expensive to find.
  for (const auto& [net, limit] : check) {
    if (nl_.sinks_of(net).size() > limit) {
      return false;
    }
  }
  return true;
}

size_t lanes_within(size_t lanes, uint64_t size, uint64_t room) { return size == 0 || room / size >= lanes ? lanes : 1 + room / size; }

Trial_pool::Trial_pool(Timer& timer, const Score& seed, const Score& current, size_t threads) {
  // The copies come first: a session starts the edits of its engine.
  auto& engine = timer.timing.engine();
  threads = lanes_within(threads, engine.bytes() + timer.timing.bound().netlist->bytes(), cost::parallel_ram_room());
  std::vector<Lane> copies(std::max<size_t>(threads, 1) - 1);
  run_workers(copies.size(), [&](size_t i) {
    copies[i].netlist = std::make_unique<fast::Netlist>(*timer.timing.bound().netlist);
    copies[i].engine = engine.replica(*copies[i].netlist);
  });
  lanes_.push_back({nullptr, nullptr, std::make_unique<Trial_session>(timer, seed, current)});
  for (auto& lane : copies) {
    if (lane.engine->wns() == engine.wns() && lane.engine->tns() == engine.tns() && lane.engine->virtual_buffer_area() == engine.virtual_buffer_area()) {
      lanes_.push_back(std::move(lane));
    }
  }
  if (lanes_.size() > 1) {
    front().share(graph_);
  }
  run_workers(lanes_.size() - 1, [&](size_t i) {
    auto& lane = lanes_[i + 1];
    lane.session = std::make_unique<Trial_session>(front(), *lane.netlist, *lane.engine, graph_);
  });
  used_ = lanes_.size();
}

void Trial_pool::narrow(size_t lanes) { used_ = std::clamp<size_t>(lanes, 1, this->lanes()); }

void Trial_pool::each(size_t count, const std::function<void(Trial_session&, size_t)>& work) {
  const auto used = std::min(lanes(), count);
  if (used < 2) {
    for (size_t i = 0; i < count; ++i) {
      work(front(), i);
    }
    return;
  }
  std::atomic<size_t> next{0};
  crew_.run(used, [&](size_t lane) {
    for (size_t i = 0; (i = next.fetch_add(1, std::memory_order_relaxed)) < count;) {
      work(*lanes_[lane].session, i);
    }
  });
}

void Trial_pool::all(const std::function<void(Trial_session&)>& work) {
  if (lanes() < 2) {
    work(front());
    return;
  }
  crew_.run(lanes(), [&](size_t lane) { work(*lanes_[lane].session); });
}
}  // namespace livehd::bsyn
