// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backsynth.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <cmath>
#include <format>
#include <ranges>
#include <set>

#include "backcache.hpp"
#include "backcontrol.hpp"
#include "backcross.hpp"
#include "backedit.hpp"
#include "backforms.hpp"
#include "backpath.hpp"
#include "backtrial.hpp"
#include "core/json_util.hpp"
#include "core/worker_pool.hpp"
#include "diag.hpp"
#include "finished.hpp"
#include "graph_library_singleton.hpp"
#include "hash_util.hpp"
#include "node_util.hpp"
#include "pass/timing/arrival_schedule.hpp"
#include "pass/timing/tree_plan.hpp"

namespace livehd::bsyn {
namespace {
constexpr auto none = fast::no_index;
using Library = hhds::GraphLibrary;
using Batch = std::vector<Edit>;
constexpr float inf = std::numeric_limits<float>::infinity();

struct Split {
  Edit root;
  std::optional<Edit> chain;
  std::optional<Edit> reverse;
  uint32_t cell = none;
  std::optional<Timer::Rank> rank{};
};
struct Requests {
  Batch balance;
  Batch lanes;
  Batch sharing;
  std::vector<Batch> tied;  // per sharing proposal: the same plan on the roots of tied endpoints
  size_t swept = ~size_t{0};  // the first sharing proposal that comes from the sweep of a cell round
  std::vector<Split> splits;
};
// What a cell round looks at and chooses from.
struct Cell_round {
  const Cell_choices* choices = nullptr;
  std::vector<std::shared_ptr<Path_arcs>>* tables = nullptr;
  Deep_forms* larger = nullptr;
  bool slowest = true;      // the slowest paths
  bool sweep = false;       // the next part of a sweep over the cells everywhere
  bool last_sweep = false;  // the sweep composes forms too, as the slowest paths do
};

struct Path_priority {
  bool blocks_aim;
  double credit;
};
using Priorities = std::map<std::string, Path_priority>;

// Trace the seed once. Endpoint names survive the graph copies made for
// trials. Only the search order uses predicted shifts. All acceptance and
// publication checks still use actual arrivals.
std::string rank_paths(Timer& timer, Priorities& order) {
  auto& engine = timer.timing.engine();
  const auto& b = timer.timing.bound();
  const auto& nl = *b.netlist;
  const auto plan = fast::trace_schedule(engine, nl, .05, timer.options.arrival_credit);
  if (!plan.skipped.empty()) {
    return std::format(R"({{"skipped":"{}"}})", plan.skipped);
  }
  for (size_t i = 1; i < plan.credit.size(); ++i) {
    if (std::abs(plan.credit[i]) > .0001) {
      const auto pin = plan.pins[i];
      timer.stats.clock_credits.emplace(std::format("{}:{}", b.name(nl.cell_of(pin)), nl.pin_type(pin).name), plan.credit[i]);
    }
  }
  const auto active = engine.setup_window(timer.options.match_window_percent);
  std::map<uint32_t, size_t> checks;
  std::map<uint32_t, Lent_slack> donors;
  for (size_t i = 0; i < plan.edges.size(); ++i) {
    const auto& e = plan.edges[i];
    // Hold edges already run in the opposite direction. Charge the
    // difference once even when both clocks move.
    if (!plan.credit.empty()) {
      const auto used = plan.credit[e.from] - plan.credit[e.to];
      if (used > .0001) {
        auto& entry = donors[e.endpoint];
        auto& floor = e.hold ? entry.hold_ps : entry.setup_ps;
        floor = std::max(floor, used);
      }
    }
    if (!e.hold && (plan.limiting[i] || e.slack_ps <= (active ? active->slack_limit : 0))) {
      checks.emplace(e.endpoint, i);
    }
  }
  std::string paths;
  timer.each_endpoint([&](uint32_t pin, const std::string& name) {
    // The inputs of a clock gate made of logic share one name.
    if (const auto entry = donors.find(pin); entry != donors.end()) {
      auto& floor = timer.stats.lent[name];
      floor.setup_ps = std::max(floor.setup_ps, entry->second.setup_ps);
      floor.hold_ps = std::max(floor.hold_ps, entry->second.hold_ps);
    }
    const auto it = checks.find(pin);
    if (it == checks.end()) {
      return;
    }
    const auto i = it->second;
    const auto& e = plan.edges[i];
    const auto capped = e.slack_ps + plan.capped.shift[e.to] - plan.capped.shift[e.from];
    const auto credit = plan.credit.empty() ? 0. : plan.credit[e.to] - plan.credit[e.from];
    // An optimistic bound can identify a long port chain even when it
    // already meets the aim. In that case preserve the actual worst path
    // for the first (and most expensive) structural search.
    const bool blocks = plan.limiting[i] && plan.free.complete && plan.free.worst_ps < -plan.noise_ps();
    if (blocks || std::abs(credit) > .0001) {
      auto& priority = order.try_emplace(name, Path_priority{blocks, credit}).first->second;
      priority.blocks_aim |= blocks;
      priority.credit = std::min(priority.credit, credit);
    }
    const bool port = !e.to || !e.from;
    const auto action = e.slack_ps >= 0                                      ? "meets"
                        : capped >= -plan.noise_ps() && plan.capped.complete ? "clock_candidate"
                        : port || e.from == e.to                             ? "logic"
                                                                             : "retime_or_logic";
    paths += std::format(R"({}{{"endpoint":"{}","setup_ps":{},"capped_ps":{},"credit_ps":{},"port":{},"limiting":{},"blocks_aim":{},"action":"{}"}})",
                         paths.empty() ? "" : ",", json_util::escape(name), e.slack_ps, capped, credit, port, bool(plan.limiting[i]), blocks, action);
  });
  std::string reserved;
  for (const auto& [name, floor] : timer.stats.lent) {
    reserved += std::format(R"({}{{"endpoint":"{}","setup_ps":{},"hold_ps":{}}})", reserved.empty() ? "" : ",", json_util::escape(name), floor.setup_ps,
                            floor.hold_ps);
  }
  const auto common = engine.constraints().common_full_cycle_period();
  const auto bound = common ? std::format(R"("free_lower_bound_ps":{},)", *common - plan.free.worst_ps) : std::string{};
  return std::format(R"({{"period_ps":{},{}"complete":{},"credited_pins":{},"reserved":[{}],"paths":[{}]}})", plan.period_ps, bound,
                     plan.free.complete && plan.capped.complete, timer.stats.clock_credits.size(), reserved, paths);
}

class Scheduler {
  Timer& timer;
  const synth::Backsynth_seeds& seeds;
  const std::vector<tmap::Paired_cell>& pairs;
  xag::Budget& work;
  std::optional<float> area_price;
  bool rank_splits;
  // Incremental scope: the colors the search may edit. Null searches every seeded color.
  const std::set<std::string, std::less<>>* open;
  const fast::Bound_graph& b;
  const fast::Netlist& nl;
  fast::Engine& engine;
  const tmap::Match_library& cells;
  Requests out;
  const Cell_choices* choices = nullptr;
  Path_price exchange;                                      // what area and delay are worth. Zero: a path may not grow
  Deep_forms* deep = nullptr;                               // Null: single cells and pairs on at most six leaves.
  std::vector<std::shared_ptr<Path_arcs>>* arcs = nullptr;  // one per lane of the selections
  struct Built {
    Edit edit;
    Path_window window;
    bool larger = false;                   // the selection adds the forms of Deep_forms
    std::vector<std::vector<Step>> forms;  // what window.forms points at then
  };
  std::vector<std::vector<Built>> waiting;  // the cell round: the windows of each path that waits for its selection
  std::vector<float> spares;                // of each of them, the time it may lose for nothing
  std::vector<uint32_t> limits;
  std::vector<uint8_t> clocked;  // nets of the clock network  // per net, the readers it may have (the cell round)
  std::map<std::pair<hhds::Gid, hhds::Nid>, std::vector<uint32_t>> occurrences;
  // Where a proposal's window sits on the traced path, to find the same window in front of a tied endpoint.
  struct Origin {
    uint32_t endpoint;
    size_t stage;  // the root among the drivers of the traced path, launch first
    unsigned transition, group;
    float slack;  // of the root before the proposal
    std::vector<uint32_t> cone;
  };
  struct Twin {
    Edit edit;
    std::vector<uint32_t> cone;
  };
  std::vector<Origin> origins;
  std::vector<uint32_t> ranked;                      // timed endpoints, worst first
  std::map<uint32_t, std::vector<uint32_t>> chains;  // per traced endpoint, the drivers of its worst path
  std::map<std::pair<uint32_t, uint32_t>, std::optional<Twin>> twins;
  std::set<std::pair<std::string, std::string>> visited;  // the cells an earlier path of the round has offered
  uint32_t at_endpoint = none;
  float match_slack = 0;
  static constexpr float kLeastGain = .001F;  // of the critical path delay
  const float least_gain;                     // a difference in ps that is worth a request
  [[nodiscard]] bool timing_match(float slack) const { return slack < 0 && slack <= match_slack; }
  size_t at_stage = 0;
  unsigned at_transition = 0, at_group = 0;
  // Tying spends its own credits: the windows of a round can use all of the round's, and a shortlist that
  // cannot move its endpoints alone would then be timed for nothing.
  xag::Budget tie{200000};

  uint32_t gate(uint32_t c) const { return timer.gate[nl.type_of(c)]; }
  bool eligible(uint32_t c) const {
    if (c == none || gate(c) == none || !b.movable(c) || b.cell_node[c].is_invalid() || b.cell_node[c].get_name().empty()
        || cells.gate(gate(c)).pins > tmap::kMaxGatePins) {
      return false;
    }
    const auto p = nl.pin(c, cells.cells().type(gate(c)).output);
    return p != none && nl.is_driver(p) && !engine.clock_network(p);
  }
  uint32_t output(uint32_t c) const { return nl.pin(c, cells.cells().type(gate(c)).output); }
  std::pair<std::string, std::string> name_of(uint32_t c) const {
    return {std::string(b.cell_node[c].get_graph()->get_name()), std::string(b.cell_node[c].get_name())};
  }
  bool in_scope(uint32_t c) const { return !open || open->contains(b.cell_node[c].get_graph()->get_name()); }
  // Had its rounds in the last run, though the color did change.
  bool finished(uint32_t c) const {
    const auto& parts = timer.options.finished.cells;
    const auto at = parts.empty() ? parts.end() : parts.find(b.cell_node[c].get_graph()->get_name());
    return at != parts.end() && at->second.contains(b.cell_node[c].get_name());
  }
  // A window rewrites only seeded colors inside the incremental scope.
  bool seeded(uint32_t c) const {
    return (seeds.regions.empty() || seeds.regions.contains(std::string(b.cell_node[c].get_graph()->get_name()))) && in_scope(c);
  }
  const std::vector<uint32_t>& same(uint32_t c) const {
    const auto key = b.cell_node[c].get_definition_index();
    return occurrences.at({key.gid, key.value});
  }

  uint32_t origin(std::span<const uint32_t> cone) {
    if (!timer.options.tie || at_endpoint == none) {
      return ~0u;
    }
    origins.push_back({
        at_endpoint, at_stage, at_transition, at_group, engine.slack(output(cone.back())), {cone.begin(), cone.end()}
    });
    return static_cast<uint32_t>(origins.size() - 1);
  }
  // Two cells of one function, whatever their strength.
  bool alike(uint32_t a, uint32_t d) const {
    return a != none && d != none && gate(a) != none && gate(d) != none && cells.sizes(gate(a)).data() == cells.sizes(gate(d)).data();
  }
  uint32_t source(uint32_t c, const std::string& pin) const {
    const auto p = nl.pin(c, pin);
    const auto net = p == none ? none : nl.net_of(p);
    const auto d = net == none ? none : nl.driver_of(net);
    return d == none ? none : nl.cell_of(d);
  }
  // The cells that stand to `root` as the cone stands to its own root: the same functions on the same pins.
  // An inner cell can be the cone's own (one select complement in front of every bit of a bus).
  std::optional<std::vector<uint32_t>> mirror(std::span<const uint32_t> cone, uint32_t root) const {
    std::vector<uint32_t> twin(cone.size(), none);
    twin.back() = root;
    for (size_t i = cone.size(); i--;) {
      const auto a = cone[i], t = twin[i];
      if (t == none || !alike(a, t) || !eligible(t) || b.cell_context[t] != b.cell_context[root]) {
        return {};
      }
      if (const auto at = std::ranges::find(cone, t); at != cone.end() && (i + 1 == cone.size() || static_cast<size_t>(at - cone.begin()) != i)) {
        return {};
      }
      const auto& pins = cells.cells().type(gate(a)).inputs;
      const auto& twin_pins = cells.cells().type(gate(t)).inputs;
      const auto head = cone.first(i);
      for (size_t j = 0; j < pins.size() && j < twin_pins.size(); ++j) {
        const auto at = std::ranges::find(head, source(a, pins[j]));
        if (at == head.end()) {
          continue;
        }
        auto& slot = twin[static_cast<size_t>(at - head.begin())];
        const auto d = source(t, twin_pins[j]);
        if (d == none || (slot != none && slot != d)) {
          return {};
        }
        slot = d;
      }
    }
    auto distinct = twin;
    std::ranges::sort(distinct);
    if (std::ranges::adjacent_find(distinct) != distinct.end()) {
      return {};
    }
    return twin;
  }
  // The window in front of `endpoint` that the origin's window is in front of its own: walk back from the
  // endpoint through the pins the traced path used.
  const std::optional<Twin>& twin(uint32_t id, uint32_t endpoint) {
    auto [it, fresh] = twins.try_emplace({id, endpoint});
    if (!fresh || !tie.spend(64)) {
      return it->second;
    }
    const auto o = origins[id];
    const auto& chain = chains.at(o.endpoint);
    const auto net = nl.net_of(endpoint);
    const auto d = net == none ? none : nl.driver_of(net);
    auto c = d == none ? none : nl.cell_of(d);
    for (size_t i = chain.size(); --i > o.stage;) {
      if (!alike(chain[i], c)) {
        return it->second;
      }
      const auto& pins = cells.cells().type(gate(chain[i])).inputs;
      const auto& twin_pins = cells.cells().type(gate(c)).inputs;
      size_t j = 0;
      while (j < pins.size() && source(chain[i], pins[j]) != chain[i - 1]) {
        ++j;
      }
      if (j >= pins.size() || j >= twin_pins.size()) {
        return it->second;
      }
      c = source(c, twin_pins[j]);
    }
    if (c == none || c == o.cone.back() || !eligible(c) || !seeded(c)) {
      return it->second;
    }
    auto cone = mirror(o.cone, c);
    if (!cone) {
      return it->second;
    }
    const auto keep = at_endpoint;
    at_endpoint = none;
    auto edit = window(*cone, o.transition, o.group);
    at_endpoint = keep;
    if (edit && !edit->cross) {
      it->second = Twin{std::move(*edit), std::move(*cone)};
    }
    return it->second;
  }
  // Endpoints as late as the proposal can make its own keep the worst slack where it is: the area of a lone
  // edit then buys nothing, and its trial is refused. Offer the same plan in front of each of them in the same
  // trial. Every member is an ordinary truth-checked edit of its own cone.
  Batch followers(const Edit& lead) {
    Batch group;
    if (!timer.options.tie || lead.origin >= origins.size() || lead.cross || lead.pair || !lead.move.empty() || lead.plan.steps.empty()) {
      return group;
    }
    const auto o = origins[lead.origin];
    const float reach = engine.endpoint_setup_slack(o.endpoint) + std::max(0.f, o.slack - lead.priority) + least_gain;
    const unsigned share = timer.options.max_fanout >= 2 ? timer.options.max_fanout : 16;
    std::vector<std::vector<uint32_t>> cones{o.cone};
    std::set<std::pair<std::string, std::string>> roots{
        {lead.module, lead.cone.back().name}
    };
    const auto& r = lead.request;
    for (auto ep : ranked) {
      if (group.size() >= 63 || !tie.spend(8) || engine.endpoint_setup_slack(ep) > reach) {
        break;
      }
      if (ep == o.endpoint) {
        continue;
      }
      const auto& other = twin(lead.origin, ep);
      if (!other) {
        continue;
      }
      const auto& q = other->edit.request;
      if (q.variables != r.variables || q.truth != r.truth || q.high != r.high || q.available.size() != r.available.size()
          || !std::ranges::equal(q.available, r.available, {}, &Value::truth, &Value::truth)
          || roots.contains({other->edit.module, other->edit.cone.back().name})) {
        continue;
      }
      // Members may share an inner cell in the same place. Any other overlap would let one edit change the
      // cone another was checked against.
      const auto& mine = other->cone;
      const bool apart = std::ranges::all_of(cones, [&](const auto& theirs) {
        for (size_t i = 0; i < mine.size(); ++i) {
          const auto at = std::ranges::find(theirs, mine[i]);
          if (at != theirs.end() && (i + 1 == mine.size() || at + 1 == theirs.end() || static_cast<size_t>(at - theirs.begin()) != i)) {
            return false;
          }
        }
        return true;
      });
      if (!apart || !verify(q, cells, lead.plan)) {
        continue;
      }
      roots.emplace(other->edit.module, other->edit.cone.back().name);
      cones.push_back(mine);
      auto member = other->edit;
      member.plan = lead.plan;
      member.priority = lead.priority;
      member.group = static_cast<unsigned>(group.size()) + 1;
      member.share = share;
      group.push_back(std::move(member));
    }
    return group;
  }

  std::optional<Sites> sites;
  std::optional<Link> crossing(uint32_t a, uint32_t d) {
    if (!sites) {
      sites = child_sites(*b.cell_node[d].get_graph()->get_io()->get_library());
    }
    bool repeated = false;
    auto pin = b.cell_node[a].get_driver_pin(cells.cells().type(gate(a)).output);
    auto& counters = timer.stats.boundary;
    for (const auto& input : cells.cells().type(gate(d)).inputs) {
      auto p = nl.pin(d, input);
      if (p == none || nl.net_of(p) == none || nl.driver_of(nl.net_of(p)) != output(a)) {
        continue;
      }
      auto sink = b.cell_node[d].get_sink_pin(input);
      if (!sink.is_invalid() && sink.get_driver_pins().size() == 1) {
        if (auto link = trace_link(*sites, pin, sink.get_driver_pin(), input, repeated)) {
          counters.packed += link->packed;
          counters.nested += link->up.size() != 1 || link->down.size() != 1;
          return link;
        }
      }
    }
    if (repeated) {
      ++counters.repeated;
    } else {
      ++counters.wiring;
    }
    return {};
  }

  // A definition edit changes every occurrence. Price its hardest load and
  // tightest launch-specific requirement. Full rebind checks all siblings.
  std::optional<Edit> window(std::span<const uint32_t> path, unsigned transition, unsigned group, bool pair = false, Cut* boundary = nullptr,
                             bool* critical = nullptr) {
    const auto root = path.back();
    Edit edit;
    auto& r = edit.request;
    edit.module = b.cell_node[root].get_graph()->get_name();
    std::optional<Link> link;
    if (path.size() == 2 && !pair && b.cell_context[path.front()] != b.cell_context[root]) {
      link = crossing(path.front(), root);
    }
    std::vector<Node> nodes;
    for (auto c : path) {
      if (!eligible(c) || (!link && b.cell_context[c] != b.cell_context[root])) {
        return {};
      }
      nodes.push_back(b.cell_node[c]);
      edit.cone.push_back({std::string(nodes.back().get_name()), gate(c)});
    }
    auto cut = read_cut(nodes, edit.cone, cells, link ? link->in : Pin{});
    if (!cut || cut->leaves.empty()) {
      timer.stats.boundary.cut += link.has_value();
      return {};
    }
    if (link) {
      auto source = std::string(nodes.front().get_graph()->get_name());
      auto a = seeds.regions.find(source), d = seeds.regions.find(edit.module);
      if (a == seeds.regions.end() || d == seeds.regions.end()) {
        ++timer.stats.boundary.unbound;
        return {};
      }
      edit.structure = d->second->structure;
      edit.cross = link->record;
      edit.cross->structure = a->second->structure;
      edit.support = crossing_support(*cut, edit, *a->second, *d->second, cells, link->in);
      if (edit.support.size() != cut->leaves.size()) {
        ++timer.stats.boundary.unbound;
        return {};
      }
      ++timer.stats.boundary.untimed;
    } else if (const auto seed = seeds.regions.find(edit.module); seed != seeds.regions.end()) {
      edit.structure = seed->second->structure;
      edit.support = support_keys(*cut, edit, *seed->second, cells);
    }
    r.variables = static_cast<unsigned>(cut->leaves.size());
    r.truth = cut->values.back();
    if (pair && r.variables > tmap::kMaxLeaves) {
      return {};
    }
    r.high = cut->high;
    r.deadline = inf;
    float slack = inf, arrival = -inf;
    for (auto c : same(root)) {
      auto p = output(c);
      if (nl.net_of(p) == none) {
        continue;  // nothing reads this one
      }
      r.load = std::max(r.load, engine.net_load_ff(nl.net_of(p), 0));
      slack = std::min(slack, engine.slack(p));
      for (size_t g = 0; g < engine.groups(); ++g) {
        for (unsigned t = 0; t < 2; ++t) {
          if (std::isfinite(engine.arrival(p, 0, t, g))) {
            r.deadline = std::min(r.deadline, engine.required(p, 0, t, g));
          }
        }
      }
      arrival = std::max(arrival, engine.arrival(p, 0, transition, group));
    }
    if (!std::isfinite(r.deadline) || !std::isfinite(arrival) || !std::isfinite(slack)) {
      return {};
    }
    const auto target = std::min(0.f, engine.wns() + least_gain);
    r.deadline -= target;
    // Physical sources on the boundary are identified through their sink
    // connections. A port can have a driver in another definition.
    for (unsigned k = 0; k < (link || r.variables > tmap::kMaxLeaves ? r.variables : cut->values.size() - (pair ? 2 : 1)); ++k) {
      Value value{cut->values[k], -inf, 0, 0};
      value.arrivals = {-inf, -inf};
      for (unsigned i = 0; i < path.size(); ++i) {
        const auto& ins = cut->inputs[i];
        for (unsigned j = 0; j < ins.size(); ++j) {
          if (ins[j] != k) {
            continue;
          }
          for (auto c : same(path[i])) {
            auto p = nl.pin(c, cells.cells().type(gate(c)).inputs[j]);
            if (p == none || nl.net_of(p) == none) {
              return {};
            }
            const auto d = nl.driver_of(nl.net_of(p));
            if (d == none || engine.clock_network(d)) {
              return {};
            }
            if (timer.geometry) {
              for (auto other : same(root)) {
                if (link && i == 0) {
                  // Match physical instances across the selected wire,
                  // including repeated copies of the common parent.
                  auto input = nl.pin(other, link->record.input);
                  if (input == none || nl.net_of(input) != nl.net_of(output(c))) {
                    continue;
                  }
                } else if (b.cell_context[other] != b.cell_context[c]) {
                  continue;
                }
                const auto estimate = timer.geometry->path(d, nl.sinks_of(nl.net_of(output(other))), nl.sinks_of(nl.net_of(d)).size());
                if (estimate.distance > value.path.distance) {
                  value.path = estimate;
                }
              }
            }
            for (unsigned t = 0; t < 2; ++t) {
              const auto at = engine.arrival(d, 0, t, group);
              if (!std::isfinite(at)) {
                continue;
              }
              value.arrival = std::max(value.arrival, at);
              value.slew = std::max(value.slew, engine.slew(d, 0, t));
              value.arrivals[t] = std::max(value.arrivals[t], at);
              value.slews[t] = std::max(value.slews[t], engine.slew(d, 0, t));
              value.wire = std::max(value.wire, engine.arrival(p, 0, t, group) - at);
            }
            if (!std::isfinite(value.arrival)) {
              value.arrival = std::max(engine.arrival(d, 0, 0), engine.arrival(d, 0, 1));
            }
          }
        }
      }
      if (!std::isfinite(value.arrival)) {
        return {};
      }
      // A side input from another group has only a scalar estimate. Within
      // the group, keep an unlaunched transition absent through the path.
      if (!std::isfinite(value.arrivals[0]) && !std::isfinite(value.arrivals[1])) {
        value.arrivals.fill(value.arrival);
        value.slews.fill(value.slew);
      }
      r.available.push_back(value);
    }
    if (pair) {
      edit.companion = cut->values[cut->values.size() - 2];
    }
    float late = -inf, second = -inf;
    for (unsigned k = 0; k < r.variables; ++k) {
      const auto a = r.available[k].arrival + r.available[k].wire;
      if (a > late) {
        second = late;
        late = a;
        r.late = k;
      } else {
        second = std::max(second, a);
      }
    }
    if (link) {
      --timer.stats.boundary.untimed;
      ++timer.stats.cross_windows;
    }
    if (critical) {
      *critical = timing_match(slack);
    }
    r.speculate = timing_match(slack) && late - second > least_gain && r.variables >= 3;
    edit.priority = slack - arrival;
    if (boundary) {
      *boundary = std::move(*cut);
    }
    return edit;
  }

  // Expanding a shared term leaves its other users alive. If this would
  // add a reader to a full buffer/inverter, bring that unary stage inside
  // the truth boundary and duplicate it for the new logic. The new load
  // one level up is subject to the usual whole-design checks.
  void isolate(Edit& candidate, const Cut& cut, std::span<const uint32_t> path, unsigned t, unsigned group) {
    const auto limit = timer.options.max_fanout;
    if (limit < 2 || candidate.plan.steps.empty() || candidate.plan.steps.size() >= 16 || path.size() >= 8) {
      return;
    }
    const unsigned base = candidate.request.available.size();
    std::vector<unsigned> refs;
    for (const auto& p : cut.leaves) {
      refs.push_back(p.out_edges().size());
    }
    for (const auto& p : cut.outputs) {
      refs.push_back(p.out_edges().size());
    }
    for (const auto& step : candidate.plan.steps) {
      for (auto input : step.inputs) {
        if (input < base) {
          ++refs[input];
        }
      }
    }
    refs.back() = 0;
    for (size_t i = path.size(); i--;) {
      if (!refs[cut.leaves.size() + i]) {
        for (auto ref : cut.inputs[i]) {
          --refs[ref];
        }
      }
    }
    for (unsigned leaf = 0; leaf < cut.leaves.size(); ++leaf) {
      if (refs[leaf] <= limit || refs[leaf] <= cut.leaves[leaf].out_edges().size()) {
        continue;
      }
      const auto node = cut.leaves[leaf].get_master_node();
      const auto key = node.get_definition_index();
      auto it = occurrences.find({key.gid, key.value});
      if (it == occurrences.end()) {
        continue;
      }
      for (auto c : it->second) {
        if (b.cell_context[c] != b.cell_context[path.back()] || !eligible(c) || cells.gate(gate(c)).pins != 1 || std::ranges::find(path, c) != path.end()) {
          continue;
        }
        if (!work.spend(1u << cut.leaves.size())) {
          return;
        }
        std::vector<uint32_t> extended{c};
        extended.insert(extended.end(), path.begin(), path.end());
        Cut larger;
        auto updated = window(extended, t, group, false, &larger);
        if (!updated || larger.leaves.size() != cut.leaves.size()) {
          continue;
        }
        const unsigned next = updated->request.available.size();
        Plan plan;
        plan.steps.push_back({gate(c), larger.inputs.front()});
        std::vector<unsigned> map;
        for (unsigned i = 0; i < base; ++i) {
          if (i == leaf) {
            map.push_back(next);
          } else if (i >= cut.leaves.size()) {
            map.push_back(i + 1);
          } else {
            auto at = std::ranges::find(larger.leaves, cut.leaves[i]);
            if (at == larger.leaves.end()) {
              return;
            }
            map.push_back(at - larger.leaves.begin());
          }
        }
        for (auto step : candidate.plan.steps) {
          for (auto& input : step.inputs) {
            input = map.at(input);
          }
          map.push_back(next + plan.steps.size());
          plan.steps.push_back(std::move(step));
        }
        plan.output = map.at(candidate.plan.output);
        if (verify(updated->request, cells, plan)) {
          updated->priority = candidate.priority;
          updated->plan = std::move(plan);
          updated->origin = origin(extended);
          candidate = std::move(*updated);
        }
        return;
      }
    }
  }

  void sharing(std::span<const uint32_t> path, unsigned t, unsigned group, unsigned disjoint_leaves = 0) {
    Cut boundary;
    bool critical = false;
    auto edit = window(path, t, group, false, &boundary, &critical);
    if (!edit || (disjoint_leaves && edit->request.variables != disjoint_leaves)) {
      return;
    }
    ++timer.stats.windows;
    edit->origin = origin(path);
    auto budget = work.slice(60000);
    auto& r = edit->request;
    // Outside the window keep a fast and a cheap completion for sharing.
    if (match_slack == 0) {
      critical = engine.slack(output(path.back())) < 0;
    }
    const auto plans = solve(r, cells, budget, critical ? 6 : 2);
    work.absorb(budget);
    for (const auto& choice : plans) {
      // Avoid rebuilding an identical root under another name.
      if (choice.steps.size() == 1 && choice.steps.front().gate == gate(path.back())) {
        auto cut = read_cut({b.cell_node[path.back()]}, {edit->cone.back()}, cells);
        if (path.size() == 1 && cut && choice.steps.front().inputs == cut->inputs.front()) {
          continue;
        }
      }
      auto candidate = *edit;
      candidate.plan = choice;
      candidate.priority += choice.arrival;
      if (!edit->cross) {
        isolate(candidate, boundary, path, t, group);
      }
      timer.stats.boundary.plans += candidate.cross.has_value();
      out.sharing.push_back(std::move(candidate));
    }
  }

  // The cell round. Every stage of a traced path competes at once, in every form and strength (backpath.hpp): the
  // choice for one stage is made with the choices in front of it and behind it, and the timer sees it as one
  // transaction. A stage that an earlier path of the round has offered stands as it is. The path may lose `spare` ps for nothing.
  bool select(std::span<const uint32_t> run, std::span<const unsigned> transitions, unsigned group, float spare = 0) {
    std::vector<Built> built;
    std::vector<uint8_t> fixed(run.size());
    bool fresh = false;
    for (size_t i = 0; i < run.size(); ++i) {
      const auto c = run[i];
      // A buffer competes as any other stage: a stronger gate in front of it can drive its readers. The nets a window reads
      // have their fanout checked below, and its root takes over the readers of one cell.
      fixed[i] = !seeded(c) || visited.contains(name_of(c));
      fresh |= !fixed[i];
    }
    if (!fresh) {
      return false;
    }
    // The side cells a window can take in with its stages: the drivers of their other inputs that nothing else
    // reads. With them inside, the window sees the leaves a wide cell of the library would read (an AOI22 in place
    // of a NAND2 behind two NAND2), and the function a simple stage and an inverted pin make together.
    std::vector<uint32_t> absorbed;
    const auto side_cells = [&](std::span<const uint32_t> chain) {
      std::vector<uint32_t> side;
      for (const auto c : chain) {
        for (const auto& name : cells.cells().type(gate(c)).inputs) {
          const auto pin = nl.pin(c, name);
          const auto net = pin == none ? none : nl.net_of(pin);
          const auto from = net == none ? none : nl.driver_of(net);
          const auto d = from == none ? none : nl.cell_of(from);
          if (d == none || std::ranges::contains(run, d) || std::ranges::contains(side, d) || !eligible(d) || output(d) != from || !seeded(d)
              || b.cell_context[d] != b.cell_context[chain.back()] || visited.contains(name_of(d)) || side.size() + chain.size() >= 8
              || !std::ranges::all_of(nl.sinks_of(net), [&](uint32_t sink) { return std::ranges::contains(chain, nl.cell_of(sink)); })) {
            continue;
          }
          side.push_back(d);
        }
      }
      return side;
    };
    // The gates of a cone, inverters aside, and the nets it reads.
    const auto extent = [&](std::span<const uint32_t> cone) {
      std::set<uint32_t> leaves;
      size_t logic = 0;
      for (const auto c : cone) {
        logic += cells.gate(gate(c)).pins > 1;
        for (const auto& name : cells.cells().type(gate(c)).inputs) {
          const auto net = nl.net_of(nl.pin(c, name));
          if (net != none && (nl.driver_of(net) == none || !std::ranges::contains(cone, nl.cell_of(nl.driver_of(net))))) {
            leaves.insert(net);
          }
        }
      }
      return std::pair{logic, leaves.size()};
    };
    const auto fits = [&](std::span<const uint32_t> cone) {
      const auto [logic, leaves] = extent(cone);
      return logic <= timer.options.cell_gates && leaves <= timer.options.cell_inputs && cone.size() <= kMaxCone;
    };
    // The side cells of a larger window: from the stages back, the cells nothing else reads, while the window stays
    // within its inputs and gates. First those that bring the fewest inputs, so that it holds more of them. Drivers
    // come before their readers.
    const auto grown = [&](std::span<const uint32_t> chain) {
      std::vector<uint32_t> cone(chain.begin(), chain.end());
      for (bool more = true; more;) {
        more = false;
        std::vector<uint32_t> best;
        size_t fewest = ~size_t{0};
        for (const auto c : cone) {
          for (const auto& name : cells.cells().type(gate(c)).inputs) {
            const auto net = nl.net_of(nl.pin(c, name));
            const auto from = net == none ? none : nl.driver_of(net);
            const auto d = from == none ? none : nl.cell_of(from);
            if (d == none || std::ranges::contains(run, d) || std::ranges::contains(cone, d) || !eligible(d) || output(d) != from || !seeded(d)
                || b.cell_context[d] != b.cell_context[chain.back()] || visited.contains(name_of(d))
                || !std::ranges::all_of(nl.sinks_of(net), [&](uint32_t sink) { return std::ranges::contains(cone, nl.cell_of(sink)); })) {
              continue;
            }
            std::vector<uint32_t> next{d};
            next.insert(next.end(), cone.begin(), cone.end());
            if (const auto leaves = extent(next).second; leaves < fewest && fits(next)) {
              fewest = leaves;
              best = std::move(next);
            }
          }
        }
        if (!best.empty()) {
          cone = std::move(best);
          more = true;
        }
      }
      cone.resize(cone.size() - chain.size());
      return cone;
    };
    // One window: `stages` consecutive stages that end at stage i, behind the side cells it takes in.
    enum class Made { yes, no, opaque };
    const auto add = [&](size_t i, size_t stages, std::span<const uint32_t> side) {
      std::vector<uint32_t> cone(side.begin(), side.end());
      cone.insert(cone.end(), run.begin() + static_cast<ptrdiff_t>(i + 1 - stages), run.begin() + static_cast<ptrdiff_t>(i + 1));
      const size_t k = cone.size();
      Cut cut;
      auto edit = window(cone, transitions[i], group, false, &cut);
      const auto variables = edit ? edit->request.variables : 0;
      bool ok = edit && !edit->cross && variables <= tmap::kMaxGatePins && edit->request.available.size() >= variables;
      Path_window w;
      w.first = static_cast<unsigned>(i + 1 - stages);
      w.last = static_cast<unsigned>(i);
      // The cone cells that go away with the root: the ones nothing else reads.
      std::vector<uint8_t> dies(k);
      for (size_t j = k; ok && j--;) {
        const auto sinks = nl.sinks_of(nl.net_of(output(cone[j])));
        dies[j] = j + 1 == k || std::ranges::all_of(sinks, [&](uint32_t sink) {
                    const auto at = std::ranges::find(cone, nl.cell_of(sink));
                    return at != cone.end() && dies[static_cast<size_t>(at - cone.begin())];
                  });
        w.retired += dies[j] ? cells.gate(gate(cone[j])).area : 0;
      }
      w.leaves.resize(variables);
      std::vector<uint32_t> nets(variables, none);
      std::vector<unsigned> mine(variables);  // pins of the retiring cells on each leaf
      for (size_t j = 0; ok && j < k; ++j) {
        const auto& type = cells.cells().type(gate(cone[j]));
        const auto& g = cells.gate(gate(cone[j]));
        for (size_t pin = 0; pin < cut.inputs[j].size(); ++pin) {
          const auto ref = cut.inputs[j][pin];
          if (ref >= variables) {
            continue;
          }
          const auto net = nl.net_of(nl.pin(cone[j], type.inputs[pin]));
          auto& leaf = w.leaves[ref];
          nets[ref] = net;
          leaf.own += dies[j] ? g.cap[pin] : 0;
          mine[ref] += dies[j];
          if (w.first && nl.driver_of(net) == output(run[w.first - 1])) {
            w.from = static_cast<int>(ref);
          }
        }
      }
      for (unsigned ref = 0; ok && ref < variables; ++ref) {
        auto& leaf = w.leaves[ref];
        const auto net = nets[ref];
        if (net == none) {
          ok = false;
          break;
        }
        const auto& value = edit->request.available[ref];
        leaf.arrival = value.arrivals;
        leaf.slew = value.slews;
        leaf.wire = value.wire;
        leaf.load = engine.net_load_ff(net, 0);
        const auto driver = nl.cell_of(nl.driver_of(net));
        if (const auto id = gate(driver); id != none) {
          const auto& g = cells.gate(id);
          for (unsigned pin = 0; pin < g.pins; ++pin) {
            leaf.slope = std::max(leaf.slope, g.loaded_delay(pin, value.slew, leaf.load + 1) - g.loaded_delay(pin, value.slew, leaf.load));
          }
        } else {
          leaf.slope = 0.4f * value.slew / std::max(leaf.load, 0.5f);  // a register or a port: from its transition
        }
        const auto limit = net < limits.size() ? limits[net] : 0;
        const auto count = nl.sinks_of(net).size();
        const bool tree = timer.in.virtual_data_limits && engine.timed_as_tree(net);
        leaf.room = net < clocked.size() && clocked[net]    ? mine[ref]
                    : limit >= 2 && count <= limit && !tree ? limit - static_cast<unsigned>(count) + mine[ref]
                                                            : ~0u;
      }
      ok = ok && (!w.first || w.from >= 0);
      if (!ok) {
        return Made::opaque;
      }
      w.load = edit->request.load;
      w.readers = static_cast<unsigned>(nl.sinks_of(nl.net_of(output(cone.back()))).size());
      const bool alone = stages == 1 && side.empty();
      if (alone) {
        w.kept = {
            Step{gate(cone.front()), cut.inputs.front()}
        };
        w.sized = !fixed[i];
      }
      if (!fixed[i] && variables >= 2 && variables <= tmap::kMaxLeaves && edit->request.high.empty()) {
        w.forms = choices->forms(edit->request.truth, variables);
      }
      const bool larger = deep && !fixed[i] && variables >= 2 && variables <= timer.options.cell_inputs;
      if (!alone && !larger && w.forms.empty()) {
        return Made::no;
      }
      timer.stats.windows += !fixed[i];
      absorbed.insert(absorbed.end(), side.begin(), side.end());
      built.push_back({std::move(*edit), std::move(w), larger, {}});
      return Made::yes;
    };
    for (size_t i = 0; i < run.size(); ++i) {
      for (size_t k = 1; k <= std::min<size_t>(i + 1, deep ? kMaxCone : 3); ++k) {
        const auto chain = run.subspan(i + 1 - k, k);
        if (k > 3 && !fits(chain)) {
          break;
        }
        if (k > 1 && (fixed[i + 1 - k] || b.cell_context[chain.front()] != b.cell_context[chain.back()])) {
          break;
        }
        if (add(i, k, {}) == Made::opaque && k == 1) {
          // The model cannot follow this stage: each side of it is a path of its own.
          const bool before = select(run.first(i), transitions.first(i), group, spare);
          const bool after = select(run.subspan(i + 1), transitions.subspan(i + 1), group, spare);
          return before || after;
        }
        if (fixed[i]) {
          continue;
        }
        std::vector<uint32_t> larger;
        if (deep) {
          larger = grown(chain);
          if (!larger.empty()) {
            add(i, k, larger);
          }
          if (k > 3) {
            continue;
          }
        }
        // With every side cell, and where that is more than a cell can read, with those of the last stage alone.
        if (const auto side = side_cells(chain); !side.empty() && side != larger && add(i, k, side) != Made::yes && k > 1) {
          if (const auto near = side_cells(chain.last(1)); !near.empty() && near.size() < side.size() && near != larger) {
            add(i, k, near);
          }
        }
      }
    }
    // One credit a window: the work is a ceiling on the paths looked at, and a path is never looked at in part.
    if (!work.spend(built.size())) {
      ++timer.stats.path_interrupted;
      return true;
    }
    for (const auto c : run) {
      visited.insert(name_of(c));
    }
    for (const auto c : absorbed) {
      visited.insert(name_of(c));
    }
    waiting.push_back(std::move(built));
    spares.push_back(spare);
    return true;
  }

  // Adds the forms of the larger search to those of the index. A path with time to spare looks for smaller ones alone.
  static void enlarge(Built& item, Deep_forms& deep, bool smaller) {
    auto& w = item.window;
    const auto& r = item.edit.request;
    std::vector<unsigned> order(r.variables);
    std::iota(order.begin(), order.end(), 0u);
    std::ranges::stable_sort(order, {}, [&](unsigned ref) { return std::ranges::max(w.leaves[ref].arrival) + w.leaves[ref].wire; });
    item.forms = deep.forms(r.truth, r.high, order, w.load, smaller ? w.retired : std::numeric_limits<double>::infinity());
    std::erase_if(item.forms, [&](const auto& form) { return std::ranges::find(w.forms, form) != w.forms.end(); });
    item.forms.insert(item.forms.end(), w.forms.begin(), w.forms.end());
    w.forms = item.forms;
  }

  // Select every traced path of the round, side by side: a selection reads nothing that another one writes.
  void selections() {
    std::vector<Path_selection> found(waiting.size());
    const auto lanes = std::min<size_t>({std::max<size_t>(1, timer.in.threads), std::max<size_t>(1, arcs ? arcs->size() : 1), waiting.size()});
    std::atomic<size_t> next{0};
    const auto lane = [&](size_t at) {
      xag::Budget paid{xag::unlimited_work};  // select() has charged the windows
      for (size_t i = 0; (i = next.fetch_add(1, std::memory_order_relaxed)) < waiting.size();) {
        std::vector<Path_window> windows;
        for (auto& item : waiting[i]) {
          if (item.larger) {
            enlarge(item, *deep, spares[i] > 0);
          }
          windows.push_back(item.window);
        }
        found[i] = select_path(windows, cells, paid, 3, arcs ? (*arcs)[at].get() : nullptr, exchange, spares[i]);
      }
    };
    if (lanes < 2) {
      lane(0);
    } else {
      run_workers(lanes, lane);
    }
    for (size_t path = 0; path < waiting.size(); ++path) {
      const auto& built = waiting[path];
      const auto& selection = found[path];
      ++timer.stats.paths;
      timer.stats.path_candidates += selection.candidates;
      timer.stats.path_thinned += selection.thinned;
      const auto make = [&](const Path_choice& choice, const Path_plan& plan) {
        auto edit = built[choice.window].edit;
        const auto variables = edit.request.variables;
        const auto base = static_cast<unsigned>(edit.request.available.size());
        edit.plan.steps = choice.steps;
        for (auto& step : edit.plan.steps) {
          for (auto& input : step.inputs) {
            input = input < variables ? input : base + (input - variables);
          }
          edit.plan.area += cells.gate(step.gate).area;
        }
        edit.plan.output = base + static_cast<unsigned>(choice.steps.size()) - 1;
        edit.plan.arrival = plan.arrival;
        edit.priority = plan.arrival - selection.arrival;
        if (!verify(edit.request, cells, edit.plan)) {
          throw std::logic_error("path cell choice failed cut verification");
        }
        return edit;
      };
      std::vector<std::pair<unsigned, std::vector<Step>>> alone;
      for (const auto& plan : selection.plans) {
        Batch members;
        for (const auto& choice : plan.choices) {
          members.push_back(make(choice, plan));
        }
        out.sharing.push_back(std::move(members.front()));
        out.tied.emplace_back(std::make_move_iterator(members.begin() + 1), std::make_move_iterator(members.end()));
        ++timer.stats.path_plans;
        alone.emplace_back(plan.choices.front().window, plan.choices.front().steps);  // offered with its transaction
        // Each change of the fastest plan also stands for itself: the rest of the design may refuse the others.
        for (size_t i = 1; &plan == &selection.plans.front() && i < plan.choices.size(); ++i) {
          std::pair single{plan.choices[i].window, plan.choices[i].steps};
          if (std::ranges::find(alone, single) == alone.end()) {
            alone.push_back(std::move(single));
            out.sharing.push_back(make(plan.choices[i], plan));
            out.tied.emplace_back();
          }
        }
      }
      for (const auto& plan : selection.singles) {
        std::pair single{plan.choices.front().window, plan.choices.front().steps};
        if (std::ranges::find(alone, single) == alone.end()) {
          alone.push_back(std::move(single));
          out.sharing.push_back(make(plan.choices.front(), plan));
          out.tied.emplace_back();
        }
      }
    }
    waiting.clear();
    spares.clear();
  }

  // The slack a path keeps: the delay of the slowest one less the timing window, or of the requested clock where that is met.
  float slack_to_keep() const {
    const auto missed = std::min(engine.wns(), 0.F);
    const auto window = timer.options.match_window_percent / 100 * (timer.options.trade_period - missed);
    return std::max(0.F, missed + static_cast<float>(window));
  }

  // Give a turn to every cell, not only to those on the slowest paths. A chain goes from a cell that had none back through the
  // latest inputs, to one that had or to a register. What its slack leaves above slack_to_keep() it may lose for nothing. A chain
  // that is not among the slowest looks for area alone: the design gains nothing when it gets faster.
  size_t sweep(size_t most, std::span<const float> room) {
    constexpr size_t held = 1024;     // chains whose windows wait together
    constexpr float nothing = 1e-3f;  // of a ps: time to spare for no edit
    // The path search above can still improve a port. The area sweep
    // must not trade away its final buffer's drive for spare slack.
    // Mark the definition so a different occurrence cannot shrink it.
    for (const auto& port : nl.ports()) {
      if (port.input || port.internal || !(engine.output_load_ff(port.cell) > 0)) {
        continue;
      }
      const auto net = nl.net_of(nl.pin(port.cell, 0U));
      if (net != none && nl.driver_of(net) != none) {
        const auto driver = nl.cell_of(nl.driver_of(net));
        if (eligible(driver) && cells.cells().is_identity(gate(driver))) {
          visited.insert(name_of(driver));
        }
      }
    }
    const auto keep = slack_to_keep();
    size_t count = 0;
    for (const auto pin : nl.order() | std::views::reverse) {
      if (count == most || !work.available()) {
        break;
      }
      if (!nl.is_driver(pin) || nl.net_of(pin) == none) {
        continue;
      }
      const auto turn = [&](uint32_t c) {
        return eligible(c) && seeded(c) && std::isfinite(engine.slack(output(c))) && !finished(c) && !visited.contains(name_of(c))
               && !had_turn.contains(name_of(c));
      };
      const auto last = nl.cell_of(pin);
      if (!turn(last) || output(last) != pin) {
        continue;
      }
      if (!room.empty() && (!(room[pin] > nothing) || !std::isfinite(room[pin]))) {
        continue;
      }
      uint32_t group = 0;
      const auto slack = engine.slack(pin, group);
      std::vector<uint32_t> run;
      std::vector<unsigned> transitions;
      for (auto c = last; c != none && run.size() < 64;) {
        run.push_back(c);
        transitions.push_back(engine.arrival(output(c), 0, 1, group) > engine.arrival(output(c), 0, 0, group));
        auto next = none;
        float latest = -inf;
        for (const auto& name : cells.cells().type(gate(c)).inputs) {
          const auto p = nl.pin(c, name);
          const auto net = p == none ? none : nl.net_of(p);
          const auto d = net == none ? none : nl.driver_of(net);
          const auto at = d == none ? -inf : std::max(engine.arrival(p, 0, 0, group), engine.arrival(p, 0, 1, group));
          if (at > latest) {
            latest = at;
            next = nl.cell_of(d);
          }
        }
        c = next != none && turn(next) && !std::ranges::contains(run, next) ? next : none;
      }
      std::ranges::reverse(run);
      std::ranges::reverse(transitions);
      const float spare = room.empty() ? std::max(slack > engine.wns() + nothing ? nothing : 0.F, slack - keep) : room[pin];
      count += select(run, transitions, group, spare);
      visited.insert(name_of(last));
      if (waiting.size() >= held) {
        selections();
      }
    }
    return count;
  }

  // A traced path enters just one branch of a sum of products. Expose
  // sibling terms together so a three-product cover can actually request
  // a nine-input cell. Only build disjoint two-level cuts. read_cut still
  // derives the exact function and rejects non-topological boundaries.
  void grouped(uint32_t root, unsigned t, unsigned group) {
    const auto& pins = cells.cells().type(gate(root)).inputs;
    if (!cells.has_grouped() || pins.size() < 2 || pins.size() > tmap::kMaxLeaves) {
      return;
    }
    std::vector<uint32_t> parents;
    for (const auto& pin : pins) {
      const auto sink = nl.pin(root, pin);
      if (sink == none || nl.net_of(sink) == none) {
        continue;
      }
      const auto d = nl.driver_of(nl.net_of(sink));
      if (d == none) {
        continue;
      }
      const auto c = nl.cell_of(d);
      if (eligible(c) && b.cell_context[c] == b.cell_context[root] && cells.gate(gate(c)).pins >= 2 && std::ranges::find(parents, c) == parents.end()) {
        parents.push_back(c);
      }
    }
    for (unsigned mask = (1u << parents.size()) - 1; mask && work.available() && timer.stats.windows < 512; --mask) {
      const auto count = std::popcount(mask);
      if (count < 2 || count > 3) {
        continue;
      }
      unsigned leaves = pins.size() - count;
      std::vector<uint32_t> cone;
      for (unsigned i = 0; i < parents.size(); ++i) {
        if (mask & (1u << i)) {
          cone.push_back(parents[i]);
          leaves += cells.gate(gate(parents[i])).pins;
        }
      }
      if (leaves <= tmap::kMaxLeaves || leaves > tmap::kMaxGatePins || !work.spend(1u << leaves)) {
        continue;
      }
      cone.push_back(root);
      sharing(cone, t, group, leaves);
    }
  }

  // Visit the entire worst path before recursive factoring can spend the
  // round on its launch end. A high-load stage (including a unary cell)
  // may only need another strength of exactly the same function.
  void drive(uint32_t c, unsigned t, unsigned group, Batch& proposals) {
    const auto id = gate(c);
    const auto sizes = cells.sizes(id);
    if (sizes.size() < 2 || !work.spend(sizes.size() * cells.gate(id).pins)) {
      return;
    }
    Cut cut;
    auto edit = window(std::array{c}, t, group, false, &cut);
    if (!edit) {
      return;
    }
    const auto& r = edit->request;
    const auto delay = [&](uint32_t type) {
      float at = -inf;
      for (unsigned i = 0; i < cut.inputs.front().size(); ++i) {
        const auto& a = r.available[cut.inputs.front()[i]];
        at = std::max(at, a.arrival + a.wire + cells.gate(type).loaded_delay(i, a.slew, r.load));
      }
      return at;
    };
    const float original = delay(id);
    auto best = id;
    float fastest = original;
    for (auto type : sizes) {
      auto at = delay(type);
      if (at < fastest) {
        fastest = at;
        best = type;
      }
    }
    if (best != id && std::isfinite(original)) {
      edit->plan.steps.push_back({best, cut.inputs.front()});
      edit->plan.output = r.variables;
      edit->priority = engine.slack(output(c)) + fastest - original;
      edit->origin = origin(std::array{c});
      proposals.push_back(std::move(*edit));
    }
  }

  // A bus may have several equally late endpoint drivers. Growing any
  // one of them alone cannot pass the WNS guard. Try one bounded joint
  // size change for the same unary master on failing endpoint nets.
  // Include already passing lanes only for an electrical overload.
  void lanes(std::span<const uint32_t> endpoints) {
    std::set<std::pair<hhds::Gid, hhds::Nid>> seen;
    uint32_t type = none;
    for (auto ep : endpoints.first(std::min<size_t>(64, endpoints.size()))) {
      if (!std::isfinite(engine.endpoint_setup_slack(ep))) {
        continue;
      }
      if (out.lanes.size() >= 16 || !work.available()) {
        break;
      }
      auto net = nl.net_of(ep);
      auto d = net == none ? none : nl.driver_of(net);
      auto c = d == none ? none : nl.cell_of(d);
      if (!eligible(c) || cells.gate(gate(c)).pins != 1 || (type != none && gate(c) != type) || !seeded(c)
          || (engine.endpoint_setup_slack(ep) >= 0 && engine.pin_electrical(d).count == 0)) {
        if (type == none) {
          break;
        }
        continue;
      }
      type = gate(c);
      const auto key = b.cell_node[c].get_definition_index();
      if (!seen.emplace(key.gid, key.value).second) {
        continue;
      }
      uint32_t group = 0;
      static_cast<void>(engine.slack(ep, group));
      drive(c, std::isfinite(engine.arrival(d, 0, 0, group)) ? 0 : 1, group, out.lanes);
    }
  }

  // A chain of NAND pairs applies y = (x & p) | ~b at each stage.
  // Compute the response to x=0 and the product of the propagates in
  // parallel. The late input now crosses just two gates per window.
  // Exchanging NAND and NOR throughout gives the Boolean dual.
  void clock_prefix(std::span<const uint32_t> path, unsigned transition, unsigned group) {
    if (out.balance.size() >= 16 || timer.stats.windows >= 512 || !work.spend(24u << (path.size() + 1))) {
      return;
    }
    Cut cut;
    auto edit = window(path, transition, group, false, &cut);
    if (!edit || edit->request.variables != path.size() + 1 || !edit->request.speculate || edit->request.late >= 2) {
      return;
    }
    ++timer.stats.windows;
    const auto& r = edit->request;
    std::vector<unsigned> side;
    for (unsigned i = 0; i < path.size(); ++i) {
      const auto prev = i ? r.variables + i - 1 : r.late;
      const auto& pins = cut.inputs[i];
      if (pins[0] != prev && pins[1] != prev) {
        return;
      }
      side.push_back(pins[pins[0] == prev ? 1 : 0]);
    }
    auto& plan = edit->plan;
    const auto append = [&](uint32_t master, std::vector<unsigned> pins) {
      unsigned index = r.available.size() + plan.steps.size();
      plan.steps.push_back({master, std::move(pins)});
      return index;
    };
    const auto inv = [&](unsigned input) { return append(cells.inverter(), {input}); };
    const auto combine = [&](unsigned a, unsigned d) { return append(gate(path.front()), {a, d}); };
    auto generated = inv(side[1]);
    std::vector<unsigned> prop{side[0]};
    for (size_t i = 2; i < path.size(); i += 2) {
      prop.push_back(side[i]);
      generated = combine(combine(generated, side[i]), side[i + 1]);
    }
    // Prefer one actual gate for the product/sum or a De Morgan
    // implementation with the opposite gate on the second level.
    const auto propagate = [&]() {
      constexpr auto a = tmap::kVar[0], d = tmap::kVar[1];
      const bool product = cells.gate(gate(path.front())).truth == ~(a & d);
      uint64_t truth = a;
      for (unsigned i = 1; i < prop.size(); ++i) {
        truth = product ? truth & tmap::kVar[i] : truth | tmap::kVar[i];
      }
      for (const auto& m : cells.matches(truth, prop.size())) {
        if (!m.neg) {
          return append(m.gate, prop);
        }
      }
      if (prop.size() == 4) {
        for (const auto& m : cells.matches(product ? ~(a | d) : ~(a & d), 2)) {
          if (!m.neg) {
            return append(m.gate, {combine(prop[0], prop[1]), combine(prop[2], prop[3])});
          }
        }
      }
      const auto left = inv(combine(prop[0], prop[1]));
      if (prop.size() == 2) {
        return left;
      }
      const auto right = prop.size() == 3 ? prop[2] : inv(combine(prop[2], prop[3]));
      return inv(combine(left, right));
    };
    const auto pass = combine(r.late, propagate());
    plan.output = append(gate(path.back()), {pass, inv(generated)});
    if (verify(r, cells, plan)) {
      out.balance.push_back(std::move(*edit));
    }
  }

  void balance_control(std::span<const fast::Path_point> trace, unsigned group) {
    constexpr auto a = tmap::kVar[0], d = tmap::kVar[1];
    std::vector<uint32_t> run;
    unsigned transition = 0;
    const auto flush = [&] {
      if (run.size() >= 4) {
        clock_prefix(std::span(run).first(run.size() & ~size_t{1}), transition, group);
      }
      run.clear();
    };
    for (const auto& point : trace) {
      if (!nl.is_driver(point.pin)) {
        continue;
      }
      const auto c = nl.cell_of(point.pin);
      if (!eligible(c) || cells.gate(gate(c)).pins != 2
          || (!seeds.regions.empty() && !seeds.regions.contains(std::string(b.cell_node[c].get_graph()->get_name())))) {
        flush();
        continue;
      }
      const auto truth = cells.gate(gate(c)).truth;
      if (!run.empty() && (b.cell_context[run.front()] != b.cell_context[c] || cells.gate(gate(run.front())).truth != truth)) {
        flush();
      }
      if (truth == ~(a & d) || truth == ~(a | d)) {
        run.push_back(c);
        if (run.size() % 2 == 0) {
          transition = point.transition;
        }
        if (run.size() == 8) {
          flush();
        }
      }
    }
    flush();
    // Install consumer windows first so every recorded support still
    // refers to the original producer when the journal is replayed.
    std::ranges::reverse(out.balance);
  }

  // Four three-input stages form a nine-leaf cut. For
  // y[i] = (y[i-1] | a[i]) & b[i], compute y(0) and AND(b) in
  // parallel and request y(0) | (late & AND(b)) at the endpoint.
  // The dual follows by exchanging AND and OR. Derive the pin roles
  // from truth, and check all 512 rows before scheduling a trial.
  void prefix(std::span<const uint32_t> path, unsigned t, unsigned group) {
    if (path.size() < 4) {
      return;
    }
    path = path.last(4);
    constexpr auto x = tmap::kVar[0], y = tmap::kVar[1], z = tmap::kVar[2];
    constexpr auto oa = (x | y) & z, ao = (x & y) | z;
    const auto f = cells.gate(gate(path.front())).truth;
    if ((f != oa && f != ao) || !std::ranges::all_of(path, [&](auto c) { return cells.gate(gate(c)).pins == 3 && cells.gate(gate(c)).truth == f; })
        || !work.spend(512 * 9)) {
      return;
    }
    Cut cut;
    auto edit = window(path, t, group, false, &cut);
    if (!edit || edit->request.variables != 9 || !edit->request.speculate) {
      return;
    }
    auto& plan = edit->plan;
    const auto add = [&](uint64_t truth, std::vector<unsigned> args) {
      for (const auto& m : cells.matches(truth, static_cast<unsigned>(args.size()))) {
        if (m.neg) {
          continue;
        }
        auto pins = args;
        for (unsigned i = 0; i < args.size(); ++i) {
          pins[m.leaf_pin[i]] = args[i];
        }
        plan.steps.push_back({m.gate, std::move(pins)});
        return true;
      }
      return false;
    };
    std::vector<unsigned> prop;
    const unsigned late = edit->request.late;
    for (unsigned i = 0; i < 4; ++i) {
      auto pins = cut.inputs[i];
      const unsigned prev = i ? 8 + i : late;
      if (pins[1] == prev) {
        std::swap(pins[0], pins[1]);
      }
      if (pins[0] != prev) {
        return;
      }
      prop.push_back(pins[2]);
      if (i == 0) {
        if (!add(f == oa ? x & y : x | y, {pins[1], pins[2]})) {
          return;
        }
      } else {
        plan.steps.push_back({gate(path[i]), std::move(pins)});
      }
    }
    if (!add(f == oa ? x & y & z & tmap::kVar[3] : x | y | z | tmap::kVar[3], prop) || !add(f == oa ? ao : oa, {late, 13, 12})) {
      return;
    }
    plan.output = 14;
    if (verify(edit->request, cells, plan)) {
      edit->priority
          += edit->request.available[late].arrival + cells.gate(plan.steps.back().gate).loaded_delay(0, edit->request.available[late].slew, edit->request.load);
      edit->origin = origin(path);
      out.sharing.push_back(std::move(*edit));
    }
  }

  // A root and the cells in front of it down to a few nets, in topological order. Inverters are always part of the cone, so
  // that two cones that use a net in different phases end on the same one.
  struct Small_cone {
    std::vector<uint32_t> cells;  // the last one is the root
    std::vector<uint32_t> nets;   // sorted
  };
  static constexpr size_t kLaneCells = 8, kLaneNets = 5, kPartners = 32;

  // The cones of `root` on the net counts the paired masters have.
  std::vector<Small_cone> small_cones(uint32_t root) const {
    std::vector<Small_cone> found;
    std::vector<uint32_t> inside{root};
    const auto source_of = [&](uint32_t net) {
      const auto d = nl.driver_of(net);
      const auto c = d == none ? none : nl.cell_of(d);
      return c != none && eligible(c) && output(c) == d && b.cell_context[c] == b.cell_context[root] ? c : none;
    };
    const auto fanin = [&](uint32_t c, std::vector<uint32_t>& nets) {
      for (const auto& name : cells.cells().type(gate(c)).inputs) {
        const auto p = nl.pin(c, name);
        if (p == none || nl.net_of(p) == none) {
          return false;
        }
        nets.push_back(nl.net_of(p));
      }
      return true;
    };
    while (inside.size() <= kLaneCells) {
      std::vector<uint32_t> nets;
      for (const auto c : inside) {
        if (!fanin(c, nets)) {
          return found;
        }
      }
      std::ranges::sort(nets);
      const auto same = std::ranges::unique(nets);
      nets.erase(same.begin(), same.end());
      std::erase_if(nets, [&](uint32_t net) { return std::ranges::contains(inside, source_of(net)); });
      // The next cell is the one that adds the fewest nets. An inverter adds none and always joins.
      auto next = none;
      size_t least = kLaneNets + 1;
      bool unary = false;
      for (const auto net : nets) {
        const auto c = source_of(net);
        if (c == none) {
          continue;
        }
        std::vector<uint32_t> front;
        if (!fanin(c, front)) {
          continue;
        }
        size_t count = nets.size() - 1;
        for (size_t k = 0; k < front.size(); ++k) {
          count += !std::ranges::contains(nets, front[k]) && std::ranges::find(front, front[k]) == front.begin() + static_cast<ptrdiff_t>(k)
                   && !std::ranges::contains(inside, source_of(front[k]));
        }
        const bool single = front.size() == 1;
        if (count <= kLaneNets && (single > unary || (single == unary && count < least))) {
          next = c;
          least = count;
          unary = single;
        }
      }
      if (!unary && std::ranges::any_of(pairs, [&](const auto& pair) { return pair.inputs.size() == nets.size(); })) {
        auto order = inside;
        std::ranges::reverse(order);
        // A cell that joined late can still drive one that joined before it.
        std::vector<uint32_t> sorted;
        while (sorted.size() < order.size()) {
          const auto at = std::ranges::find_if(order, [&](uint32_t c) {
            std::vector<uint32_t> front;
            fanin(c, front);
            return !std::ranges::contains(sorted, c) && std::ranges::all_of(front, [&](uint32_t net) {
              const auto d = source_of(net);
              return !std::ranges::contains(order, d) || std::ranges::contains(sorted, d);
            });
          });
          if (at == order.end()) {
            return found;
          }
          sorted.push_back(*at);
        }
        found.push_back({std::move(sorted), nets});
      }
      if (next == none) {
        break;
      }
      inside.push_back(next);
    }
    return found;
  }

  // One master with two outputs for two functions of the same nets. Neither has to be a single cell now: a carry is often a
  // few gates beside its sum, and an inverter they share with other logic stays.
  // The function of a cone over its nets, on 64 rows.
  uint64_t function(const Small_cone& cone) const {
    std::map<uint32_t, uint64_t> values;
    for (size_t k = 0; k < cone.nets.size(); ++k) {
      values.emplace(cone.nets[k], tmap::kVar[k]);
    }
    uint64_t truth = 0;
    for (const auto c : cone.cells) {
      const auto& type = cells.cells().type(gate(c));
      std::vector<uint64_t> in;
      for (const auto& name : type.inputs) {
        in.push_back(values.at(nl.net_of(nl.pin(c, name))));
      }
      truth = 0;
      for (unsigned row = 0; row < 64; ++row) {
        unsigned pattern = 0;
        for (size_t k = 0; k < in.size(); ++k) {
          pattern |= static_cast<unsigned>((in[k] >> row) & 1U) << k;
        }
        truth |= static_cast<uint64_t>(type.evaluate(pattern)) << row;
      }
      values.insert_or_assign(nl.net_of(output(c)), truth);
    }
    return truth;
  }

  void joint(uint32_t root, unsigned t, unsigned group) {
    if (pairs.empty()) {
      return;
    }
    // Two single gates may share only some inputs. A master with such lanes needs the union of their nets, so the
    // equal-net cone search below cannot find it. Look for neighbors on every input, including the heavily used ones.
    if (std::ranges::any_of(
            pairs, [](const auto& pair) { return pair.lanes[0].pins.size() != pair.inputs.size() || pair.lanes[1].pins.size() != pair.inputs.size(); })) {
      std::set<uint32_t> seen;
      for (const auto& name : cells.cells().type(gate(root)).inputs) {
        const auto pin = nl.pin(root, name);
        if (pin == none || nl.net_of(pin) == none) {
          continue;
        }
        for (const auto sink : nl.sinks_of(nl.net_of(pin))) {
          if (seen.size() == kPartners) {
            break;
          }
          const auto c = nl.cell_of(sink);
          if (c == root || !eligible(c) || nl.net_of(output(c)) == none || b.cell_context[c] != b.cell_context[root] || !seen.insert(c).second) {
            continue;
          }
          offer_pair({c}, {root}, t, group);
        }
      }
    }
    for (const auto& mine : small_cones(root)) {
      // The partner reads the same nets: look forward from the one with the fewest readers.
      const auto from = *std::ranges::min_element(mine.nets, {}, [&](uint32_t net) { return nl.sinks_of(net).size(); });
      std::vector<uint32_t> near;
      const auto visit = [&](uint32_t net) {
        for (const auto sink : nl.sinks_of(net)) {
          const auto c = nl.cell_of(sink);
          if (near.size() < kPartners && eligible(c) && nl.net_of(output(c)) != none && b.cell_context[c] == b.cell_context[root]
              && !std::ranges::contains(near, c)) {
            near.push_back(c);
          }
        }
      };
      visit(from);
      for (size_t i = 0; i < near.size() && near.size() < kPartners; ++i) {
        visit(nl.net_of(output(near[i])));
      }
      if (!work.spend(near.size() * 16)) {
        return;
      }
      for (const auto c : near) {
        if (c == root) {
          continue;
        }
        for (const auto& other : small_cones(c)) {
          if (other.nets == mine.nets) {
            offer_pair(other.cells, mine.cells, t, group);
          }
        }
      }
    }
  }

  // The area of the cells of a cone, in topological order, that go away with its last `roots` ones.
  double retired(std::span<const uint32_t> cone, size_t roots) const {
    std::vector<uint32_t> gone;
    double area = 0;
    for (size_t i = cone.size(); i--;) {
      const auto sinks = nl.sinks_of(nl.net_of(output(cone[i])));
      if (i + roots >= cone.size() || std::ranges::all_of(sinks, [&](uint32_t sink) { return std::ranges::contains(gone, nl.cell_of(sink)); })) {
        gone.push_back(cone[i]);
        area += cells.gate(gate(cone[i])).area;
      }
    }
    return area;
  }

  // With `smaller`, only a master that takes less area than what it replaces.
  void offer_pair(const std::vector<uint32_t>& first, const std::vector<uint32_t>& second, unsigned t, unsigned group, bool smaller = false) {
    const auto c = first.back(), root = second.back();
    if (std::ranges::contains(first, root) || std::ranges::contains(second, c)) {
      return;
    }
    std::vector<uint32_t> cone(first.begin(), first.end() - 1);
    std::ranges::copy_if(second.begin(), second.end() - 1, std::back_inserter(cone), [&](uint32_t inner) { return !std::ranges::contains(first, inner); });
    cone.insert(cone.end(), {c, root});
    if (cone.size() > kMaxCone) {
      return;
    }
    const auto budget = smaller ? retired(cone, 2) : std::numeric_limits<double>::infinity();
    if (std::ranges::none_of(pairs, [&](const auto& pair) { return pair.area < budget; })) {
      return;
    }
    auto edit = window(cone, t, group, true);
    if (!edit) {
      return;
    }
    const auto stage = cells.gate(cells.sizes(cells.inverter()).front()).area;
    for (const auto& pair : pairs) {
      const auto& r = edit->request;
      auto bindings = bind_pair(pair, {r.truth, edit->companion}, r.variables, work);
      std::erase_if(bindings, [&](const auto& binding) {
        const auto fits = [&](unsigned lane, uint32_t cell) {
          return pair.lanes[lane].fits((binding.flipped >> lane) & 1U ? 1 : nl.sinks_of(nl.net_of(output(cell))).size());
        };
        return !fits(binding.first, root) || !fits(1 - binding.first, c) || pair.area + binding.inverters() * stage >= budget;
      });
      const auto best = std::ranges::min_element(bindings, {}, &Pair_binding::inverters);
      if (best == bindings.end()) {
        continue;
      }
      edit->pair = pair;
      edit->priority = engine.slack(output(root));
      // Boolean symmetry does not imply equal pin delays. Let the timer compare the pin orders with the fewest inverters.
      for (const auto& binding : bindings) {
        if (binding.inverters() != best->inverters()) {
          continue;
        }
        edit->binding = binding;
        if (!binding.inverters()) {
          out.sharing.push_back(*edit);
          continue;
        }
        // The load behind the inverter decides its strength. The timer picks among a few.
        const auto sizes = cells.sizes(cells.inverter());
        for (const auto gate : std::set<uint32_t>{cells.inverter(), sizes.front(), sizes[sizes.size() / 2], sizes.back()}) {
          if (pair.area + binding.inverters() * cells.gate(gate).area < budget) {
            edit->inverter = gate;
            out.sharing.push_back(*edit);
          }
        }
      }
    }
  }

  // The paired masters the whole design has room for, on failing paths or not. A cone counts when its function is one of the
  // two of a master, so the cones that meet on the same nets are few.
  void everywhere() {
    // Which lanes of which masters a function can be, with inverters: two bits for each master.
    std::map<std::pair<size_t, uint64_t>, uint64_t> lanes;
    for (size_t at = 0; at < std::min<size_t>(pairs.size(), 32); ++at) {
      const auto& pair = pairs[at];
      const auto count = pair.inputs.size();
      if (count < 2 || count > kLaneNets) {
        continue;
      }
      std::vector<unsigned> pins(count);
      std::iota(pins.begin(), pins.end(), 0);
      do {
        for (unsigned negated = 0; negated < (1U << count); ++negated) {
          for (unsigned l = 0; l < 2; ++l) {
            uint64_t truth = 0;
            for (unsigned row = 0; row < 64; ++row) {
              unsigned pattern = negated;
              for (size_t k = 0; k < count; ++k) {
                pattern ^= ((row >> pins[k]) & 1U) << k;
              }
              truth |= ((pair.lanes[l].truth >> pattern) & 1U) << row;
            }
            lanes[{count, truth}] |= uint64_t{1} << (2 * at + l);
            lanes[{count, ~truth}] |= uint64_t{1} << (2 * at + l);
          }
        }
      } while (std::ranges::next_permutation(pins).found);
    }
    std::map<std::pair<uint32_t, std::vector<uint32_t>>, std::vector<std::pair<Small_cone, uint64_t>>> meet;
    for (uint32_t c = 0; c < nl.cells() && !lanes.empty(); ++c) {
      if (!eligible(c) || nl.net_of(output(c)) == none || !seeded(c) || same(c).front() != c) {
        continue;
      }
      if (!work.spend(16)) {
        break;
      }
      for (auto& cone : small_cones(c)) {
        if (const auto lane = lanes.find({cone.nets.size(), function(cone)}); lane != lanes.end()) {
          auto nets = cone.nets;
          meet[{b.cell_context[c], std::move(nets)}].emplace_back(std::move(cone), lane->second);
        }
      }
    }
    for (const auto& [where, cones] : meet) {
      for (size_t i = 1; i < std::min(cones.size(), kPartners); ++i) {
        const auto& [cone, lane] = cones[i];
        const auto p = output(cone.cells.back());
        for (unsigned group = 0; group < engine.groups(); ++group) {
          const auto t = std::isfinite(engine.arrival(p, 0, 0, group)) ? 0U : 1U;
          if (std::isfinite(engine.arrival(p, 0, t, group))) {
            for (size_t j = 0; j < i; ++j) {
              if (finished(cone.cells.back()) && finished(cones[j].first.cells.back())) {
                continue;
              }
              constexpr uint64_t kFirst = 0x5555555555555555;  // of each master
              const auto other = cones[j].second;
              if ((lane & (other >> 1U) & kFirst) || ((lane >> 1U) & other & kFirst)) {
                offer_pair(cones[j].first.cells, cone.cells, t, group, true);
              }
            }
            break;
          }
        }
      }
    }
  }

  // Try both assignments to the original and clone. The one extra
  // upstream cell is considered only after the complete root trials.
  void splits(uint32_t root, uint32_t parent, unsigned t, unsigned group) {
    if (!timing_match(engine.slack(output(root)))) {
      return;
    }
    auto base = window(std::array{root}, t, group);
    if (!base) {
      return;
    }
    const auto make_copy = [&](Edit& edit, const std::vector<Node>& nodes) {
      auto cut = read_cut(nodes, edit.cone, cells);
      if (!cut) {
        return false;
      }
      auto& r = edit.request;
      r.available.resize(r.variables);
      for (unsigned i = 0; i < nodes.size(); ++i) {
        edit.plan.steps.push_back({edit.cone[i].gate, cut->inputs[i]});
      }
      edit.plan.output = r.variables + static_cast<unsigned>(nodes.size()) - 1;
      return verify(r, cells, edit.plan);
    };
    if (!make_copy(*base, {b.cell_node[root]})) {
      return;
    }
    std::optional<Edit> chain;
    if (parent != none && eligible(parent)) {
      chain = window(std::array{parent, root}, t, group);
      if (chain && make_copy(*chain, {b.cell_node[parent], b.cell_node[root]})) {
        chain->upstream = true;
      } else {
        chain.reset();
      }
    }
    const auto sinks = nl.sinks_of(nl.net_of(output(root)));
    if (sinks.size() < 2) {
      return;
    }
    struct Load {
      Reader reader;
      float deadline;
    };
    std::vector<Load> readers;
    for (auto p : sinks) {
      const auto c = nl.cell_of(p);
      if (b.cell_node[c].is_invalid() || b.cell_context[c] != b.cell_context[root] || !b.target_editable(c)) {
        continue;
      }
      const auto& name = nl.pin_type(p).name;
      auto sink = b.cell_node[c].get_sink_pin(name);
      if (sink.is_invalid() || sink.get_driver_pins().size() != 1
          || sink.get_driver_pin() != b.cell_node[root].get_driver_pin(cells.cells().type(gate(root)).output)) {
        continue;
      }
      float required = inf;
      for (auto other : same(c)) {
        auto q = nl.pin(other, name);
        for (unsigned edge = 0; edge < 2; ++edge) {
          for (size_t g = 0; g < engine.groups(); ++g) {
            required = std::min(required, engine.required(q, 0, edge, g));
          }
        }
      }
      readers.push_back({
          {std::string(b.cell_node[c].get_name()), name},
          required
      });
    }
    std::stable_sort(readers.begin(), readers.end(), [](const auto& a, const auto& other) {
      return std::tie(a.deadline, a.reader.instance, a.reader.pin) < std::tie(other.deadline, other.reader.instance, other.reader.pin);
    });
    if (readers.empty()) {
      return;
    }
    const auto offer = [&](unsigned n, bool swap) {
      Edit a = *base, bcopy = *base;
      for (unsigned i = 0; i < readers.size(); ++i) {
        const bool move = swap ? (i == n ? true : i == n - 1 ? false : i < n) : i < n;
        (move ? a : bcopy).move.push_back(readers[i].reader);
      }
      const auto add = [&](const Edit& first, const Edit& other) {
        if (first.move.empty() || first.move.size() >= sinks.size()) {
          return;
        }
        Split split{first, chain, chain, root};
        if (chain) {
          split.chain->move = first.move;
          if (other.move.empty()) {
            split.reverse.reset();
          } else {
            split.reverse->move = other.move;
          }
        }
        split.root.priority = engine.slack(output(root)) - float(n * (sinks.size() - n)) / float(sinks.size() * sinks.size());
        out.splits.push_back(std::move(split));
      };
      add(a, bcopy);
      // When every sink is movable and there are no coordinates, the
      // complementary root split only exchanges two identical masters.
      // The upstream trials still test both directions.
      if (timer.geometry || readers.size() != sinks.size()) {
        add(bcopy, a);
      }
    };
    std::set<unsigned> sizes{1, static_cast<unsigned>(readers.size() / 2), static_cast<unsigned>(readers.size() - 1)};
    // A balanced split can leave both drivers behind trees. Try moving just
    // enough urgent readers to eliminate a stage on either side. The original
    // driver's load includes sinks outside this editable occurrence.
    const unsigned cap = timer.options.max_fanout;
    if (cap >= 2 && sinks.size() > cap) {
      sizes.insert(cap);
      if (sinks.size() - cap <= readers.size()) {
        sizes.insert(static_cast<unsigned>(sinks.size() - cap));
      }
    }
    for (unsigned n : sizes) {
      if (n && n <= readers.size()) {
        offer(n, false);
        if (n < readers.size() && readers.size() > 2) {
          offer(n, true);
        }
      }
    }
  }

public:
  std::set<std::pair<std::string, std::string>> had_turn;  // the cells the present sweep has been at
  size_t swept = 0;                                        // the chains this round added to it
  bool swept_all = false;                                  // no cell is left without a turn
  // `price`: what the worst slack pays for the design growing by its own area, in ps. None: splits are not priced.
  Scheduler(Timer& tm, const synth::Backsynth_seeds& snapshots, const std::vector<tmap::Paired_cell>& masters, xag::Budget& budget,
            std::optional<float> price = {}, const std::set<std::string, std::less<>>* scope = nullptr, bool rank = true)
      : timer(tm)
      , seeds(snapshots)
      , pairs(masters)
      , work(budget)
      , area_price(price)
      , rank_splits(rank)
      , open(scope)
      , b(tm.timing.bound())
      , nl(*b.netlist)
      , engine(tm.timing.engine())
      , cells(tm.cells)
      , least_gain(kLeastGain * engine.critical_path_ps()) {
    for (uint32_t c = 0; c < nl.cells(); ++c) {
      if (b.cell_node[c].is_invalid()) {
        continue;
      }
      const auto key = b.cell_node[c].get_definition_index();
      occurrences[{key.gid, key.value}].push_back(c);
    }
  }

  // Only proposals of paired masters, over the whole design.
  Requests paired() {
    everywhere();
    out.tied.resize(out.sharing.size());
    return std::move(out);
  }

  Requests run(const Priorities& priorities, double area, const std::set<uint32_t>* restrict_to = nullptr, Control_audit* controls = nullptr,
               const Cell_round& round = {}) {
    choices = round.choices;
    deep = round.larger;
    arcs = round.tables;
    if (timer.options.cell_trade) {
      const auto exponent = timer.options.delay_exponent < 0 ? 2. : timer.options.delay_exponent;
      exchange = {area, std::max(1., timer.options.trade_period - engine.wns()), exponent};
    }
    if (choices) {
      limits = timer.net_limits(&clocked);
    }
    const bool match = !restrict_to && !choices && !timer.options.clock_priority && !timer.options.clock_balance && engine.wns() < 0;
    auto endpoints = engine.endpoint_pins();
    // No single area/delay exchange rate applies to independent clocks.
    // Slow paths keep priority. Leave the others to the area sweep with
    // the least spare time across every setup window through each pin.
    const auto room = round.sweep && !engine.constraints().single_period() ? engine.window_room(timer.options.match_window_percent) : std::vector<float>{};
    if (!room.empty()) {
      std::erase_if(endpoints, [&](auto pin) { return room[pin] > 0; });
    }
    // A short path can share a cut with a critical one. Test the slack of
    // the cut across all readers and instances, not just the traced endpoint.
    if (match) {
      if (const auto active = engine.setup_window(timer.options.match_window_percent)) {
        match_slack = std::min(0.f, active->slack_limit);
        if (timer.options.local_sizing) {
          endpoints = active->pins;
        }
      }
    }
    if (restrict_to) {
      std::erase_if(endpoints, [&](auto pin) { return !restrict_to->contains(pin); });
    }
    std::stable_sort(endpoints.begin(), endpoints.end(), [&](auto a, auto d) { return engine.endpoint_setup_slack(a) < engine.endpoint_setup_slack(d); });
    if (open) {
      // Keep the worst endpoints whose traced path has a driver in an open color.
      // A path entirely in unchanged colors was searched by the run that saved the journal.
      std::vector<uint32_t> touched;
      size_t traced = 0;
      for (auto ep : endpoints) {
        if (touched.size() >= 128 || traced >= 4096) {
          break;
        }
        if (!std::isfinite(engine.endpoint_setup_slack(ep))) {
          continue;
        }
        ++traced;
        if (std::ranges::any_of(engine.worst_path(ep), [&](const auto& point) {
              const auto c = nl.cell_of(point.pin);
              return nl.is_driver(point.pin) && !b.cell_node[c].is_invalid() && in_scope(c);
            })) {
          touched.push_back(ep);
        }
      }
      endpoints = std::move(touched);
    }
    if (!restrict_to && timer.options.tie) {
      if (!choices) {
        lanes(endpoints);
      }
      for (auto ep : endpoints) {
        if (ranked.size() >= 128) {
          break;
        }
        if (std::isfinite(engine.endpoint_setup_slack(ep))) {
          ranked.push_back(ep);
        }
      }
    }
    // Preserve the original order for tied lanes and their slack cutoffs.
    // Only the bounded path walk gets a different first endpoint. No more than one: the loops of a wide datapath have more
    // checks than the walk has places, and they can miss the aim in every round.
    if (match && !priorities.empty()) {
      std::map<uint32_t, Path_priority> priority;
      timer.each_endpoint([&](uint32_t pin, const std::string& name) {
        if (const auto it = priorities.find(name); it != priorities.end()) {
          priority.emplace(pin, it->second);
        }
      });
      const auto hint = [&](uint32_t pin) {
        const auto it = priority.find(pin);
        return it == priority.end() ? Path_priority{} : it->second;
      };
      const auto slack = [&](uint32_t pin) { return engine.endpoint_setup_slack(pin) + hint(pin).credit; };
      std::stable_sort(endpoints.begin(), endpoints.end(), [&](auto a, auto d) { return slack(a) < slack(d); });
      if (const auto first = std::ranges::find_if(endpoints, [&](auto pin) { return hint(pin).blocks_aim && engine.endpoint_setup_slack(pin) < 0; });
          first != endpoints.end()) {
        std::rotate(endpoints.begin(), first, first + 1);
      }
    }
    auto promoted = none;
    if (!restrict_to && (timer.options.clock_priority || timer.options.clock_balance)) {
      auto first = std::ranges::find_if(endpoints, [&](auto pin) {
        return engine.endpoint_setup_slack(pin) < 0 && clock_control(nl, pin) && std::isfinite(engine.hold_slack(pin));
      });
      if (first != endpoints.end() && first != endpoints.begin()) {
        promoted = *first;
        std::rotate(endpoints.begin(), first, first + 1);
      }
    }
    std::set<std::pair<uint32_t, uint32_t>> crossed;
    unsigned paths = 0, traced = 0;
    for (auto ep : endpoints) {
      if (!std::isfinite(engine.endpoint_setup_slack(ep))) {
        continue;
      }
      // The cell round counts the paths that bring a stage no earlier path has offered.
      if (choices ? !round.slowest || paths >= 32 || traced++ >= 1024 || !work.available() : paths++ >= 12) {
        break;
      }
      uint32_t group = 0;
      static_cast<void>(engine.slack(ep, group));
      const auto trace = engine.worst_path(ep);
      if (choices) {
        std::vector<uint32_t> run;
        std::vector<unsigned> transitions;
        bool fresh = false;
        const auto flush = [&] {
          fresh = (!run.empty() && select(run, transitions, group)) || fresh;
          run.clear();
          transitions.clear();
        };
        for (const auto& point : trace) {
          if (!nl.is_driver(point.pin)) {
            continue;
          }
          const auto c = nl.cell_of(point.pin);
          if (!eligible(c) || output(c) != point.pin) {
            flush();
            continue;
          }
          run.push_back(c);
          transitions.push_back(point.transition);
        }
        flush();
        paths += fresh;
        if (controls && clock_control(nl, ep)) {
          controls->visit(ep, false, fresh, !work.available());
        }
        continue;
      }
      const bool observe = controls && clock_control(nl, ep);
      bool editable = false;
      if (timer.options.tie) {
        auto& chain = chains[ep];
        chain.clear();
        for (const auto& point : trace) {
          if (nl.is_driver(point.pin)) {
            chain.push_back(nl.cell_of(point.pin));
          }
        }
      }
      at_endpoint = restrict_to ? none : ep;
      at_group = group;
      size_t stage = 0;
      std::vector<uint32_t> path;
      // Keep counting distinct boundary edges after the search credits
      // run out. These traces must not enqueue more requests.
      bool searching = work.available() && timer.stats.windows < 512;
      if (!choices && searching && paths == 1 && engine.endpoint_setup_slack(ep) < 0) {
        if (!restrict_to && timer.options.clock_balance && clock_control(nl, ep)) {
          balance_control(trace, group);
        }
        for (const auto& point : trace) {
          if (!nl.is_driver(point.pin)) {
            continue;
          }
          at_stage = stage++;
          at_transition = point.transition;
          auto c = nl.cell_of(point.pin);
          if (!eligible(c) || !seeded(c)) {
            path.clear();
            continue;
          }
          if (!path.empty() && b.cell_context[c] != b.cell_context[path.back()]) {
            path.clear();
          }
          path.push_back(c);
          drive(c, point.transition, group, out.sharing);
          prefix(path, point.transition, group);
          if (!work.available()) {
            break;
          }
        }
        path.clear();
      }
      auto previous = none;
      stage = 0;
      for (const auto& point : trace) {
        if (!nl.is_driver(point.pin)) {
          continue;
        }
        at_stage = stage++;
        at_transition = point.transition;
        auto c = nl.cell_of(point.pin);
        if (!choices && !restrict_to && previous != none && b.cell_context[previous] != b.cell_context[c] && crossed.emplace(previous, c).second) {
          auto& counters = timer.stats.boundary;
          ++counters.edges;
          if (!eligible(previous) || !eligible(c)) {
            ++counters.ineligible;
          } else if (!in_scope(previous) && !in_scope(c)) {
            // Both colors are unchanged: the saved search already tried this edge.
          } else if (!searching || timer.stats.windows >= 512 || !work.spend()) {
            ++counters.limited;
          } else {
            const std::array edge{previous, c};
            sharing(edge, point.transition, group);
          }
        }
        previous = c;
        if (observe && !editable && eligible(c)) {
          editable = seeded(c);
        }
        if (!searching) {
          continue;
        }
        // The final netlist already has its mandatory distribution buffers.
        // Do not fold one into the adjacent logic, even for an equivalent cut.
        if (!eligible(c) || (choices && cells.cells().is_identity(gate(c)))) {
          path.clear();
          continue;
        }
        if (!path.empty() && b.cell_context[c] != b.cell_context[path.back()]) {
          path.clear();
        }
        path.push_back(c);
        auto module = std::string(b.cell_node[c].get_graph()->get_name()), name = std::string(b.cell_node[c].get_name());
        if (!visited.emplace(module, name).second) {
          continue;
        }
        if (!seeded(c)) {
          continue;
        }
        if (!work.spend(1 + nl.sinks_of(nl.net_of(point.pin)).size()) || timer.stats.windows >= 512) {
          searching = false;
          continue;
        }
        if (choices) {
          for (size_t k = 1; k <= std::min<size_t>(path.size(), 3); ++k) {
            sharing(std::span(path).last(k), point.transition, group);
          }
          continue;
        }
        if (!restrict_to) {
          splits(c, path.size() > 1 ? path[path.size() - 2] : none, point.transition, group);
        }
        joint(c, point.transition, group);
        grouped(c, point.transition, group);
        for (size_t k = 1; k <= std::min<size_t>(path.size(), 5); ++k) {
          sharing(std::span(path).last(k), point.transition, group);
        }
      }
      if (observe) {
        controls->visit(ep, ep == promoted, editable, !searching || !work.available() || timer.stats.windows >= 512);
      }
      at_endpoint = none;
    }
    at_endpoint = none;
    if (choices) {
      selections();
      if (round.sweep) {
        out.swept = out.sharing.size();
        deep = round.last_sweep ? deep : nullptr;
        // Keep the critical path proposals first. A larger area batch shares
        // one full rebind across more independent local transactions.
        const auto part = std::max<size_t>(256, nl.cells() / std::max(1u, timer.options.cell_batches));
        swept = sweep(part, room);
        swept_all = swept < part;
        selections();
        had_turn.merge(visited);
      }
      return std::move(out);  // transactions of whole paths, already with their members
    }
    std::stable_sort(out.sharing.begin(), out.sharing.end(), [](const auto& a, const auto& d) { return a.priority < d.priority; });
    // A divisor can recur in several nested cuts. Give other roots
    // a turn before spending the shortlist on near-identical bindings.
    std::map<std::pair<std::string, std::string>, unsigned> seen;
    Batch first, rest;
    for (auto& edit : out.sharing) {
      (seen[{edit.module, edit.cone.back().name}]++ < 2 ? first : rest).push_back(std::move(edit));
    }
    for (auto& edit : rest) {
      first.push_back(std::move(edit));
    }
    // Tie the shortlist to the endpoints it cannot move alone. A proposal that an earlier one already carries as
    // a member would time the same transaction again: it waits behind the others.
    const auto key = [](const Edit& edit) {
      auto text = std::format("{}", edit.plan.output);
      for (const auto& step : edit.plan.steps) {
        text += std::format("|{}", step.gate);
        for (auto input : step.inputs) {
          text += std::format(",{}", input);
        }
      }
      return std::tuple{edit.module, edit.cone.back().name, std::move(text)};
    };
    std::set<std::tuple<std::string, std::string, std::string>> carried;
    out.sharing.clear();
    rest.clear();
    for (auto& edit : first) {
      if (!timer.options.tie || out.sharing.size() >= 24 || !carried.contains(key(edit))) {
        out.tied.push_back(out.sharing.size() < 24 ? followers(edit) : Batch{});
        for (const auto& member : out.tied.back()) {
          carried.insert(key(member));
        }
        out.sharing.push_back(std::move(edit));
      } else {
        rest.push_back(std::move(edit));
      }
    }
    for (auto& edit : rest) {
      out.sharing.push_back(std::move(edit));
    }
    out.tied.resize(out.sharing.size());
    timer.stats.tie_work += tie.consumed;
    std::stable_sort(out.splits.begin(), out.splits.end(), [](const auto& a, const auto& d) { return a.root.priority < d.root.priority; });
    if (!rank_splits) {
      return std::move(out);  // the caller times every proposal
    }
    // Journal only affected nets, at a fixed design-wide spacing. Rank
    // a bounded pool. A reused definition requires a full hierarchy trial.
    const auto limit = std::min<size_t>(out.splits.size(), area_price ? 64 : 16);
    for (size_t i = 0; i < limit && (area_price || timer.stats.calls + 12 <= timer.options.calls); ++i) {
      auto& item = out.splits[i];
      if (same(item.cell).size() != 1) {
        continue;
      }
      std::vector<uint32_t> moved;
      for (auto p : nl.sinks_of(nl.net_of(output(item.cell)))) {
        auto c = nl.cell_of(p);
        if (b.cell_node[c].is_invalid() || b.cell_context[c] != b.cell_context[item.cell]) {
          continue;
        }
        Reader reader{std::string(b.cell_node[c].get_name()), nl.pin_type(p).name};
        if (std::ranges::find(item.root.move, reader) != item.root.move.end()) {
          moved.push_back(p);
        }
      }
      if (moved.size() == item.root.move.size()) {
        item.rank = timer.split_rank(item.cell, moved, area);
      }
      if (item.rank && area_price) {
        // The journal kept the spacing. Charge the copy for its own area.
        item.rank->first -= *area_price * static_cast<float>(cells.gate(gate(item.cell)).area / area);
      }
    }
    if (area_price) {
      // Growth has to improve the worst slack: a copy that does not is refused whatever else it does. Its slot goes
      // to another proposal. The rest lead with the one that leaves the most.
      const float worst = engine.wns();
      timer.stats.priced_out += static_cast<unsigned>(std::erase_if(out.splits, [&](const Split& s) { return s.rank && s.rank->first <= worst + 0.0001f; }));
      std::stable_sort(out.splits.begin(), out.splits.end(), [](const auto& a, const auto& d) { return a.rank > d.rank; });
    }
    return std::move(out);
  }
};

std::shared_ptr<hhds::Graph> root(Library& lib, std::string_view name) {
  const auto io = lib.find_io(name);
  if (!io || !io->get_graph()) {
    throw std::runtime_error("missing backward mapping top");
  }
  return io->get_graph();
}

// Decides if a cell round may exchange area and delay in a design that starts at `start`, and the terms. `aimed`: the period is
// not the requested one, and being faster is worth something at any speed.
void set_trade(Options& options, const fast::Constraints& constraints, const Score& start, bool aimed) {
  const auto single = constraints.single_period();
  auto period = single.value_or(0.F);
  const bool enabled
      = options.cell_trade && options.mode == Mode::cells && std::isfinite(options.delay_exponent) && options.delay_exponent != 0 && start.area > 0;
  // Without a price per ps, a cell round cannot spend any area even
  // on the worst path. Price a gain against the limiting check's own
  // delay. This never changes another check's deadline or slack guard.
  if (enabled && !single) {
    period = start.limiting_budget();
  }
  options.cell_sweeps = options.cell_sweeps && enabled && !constraints.clocks.empty();
  options.cell_trade = enabled && period > 0;
  options.trade_period = period;
  options.trade_floor = options.cell_trade && single && !aimed ? period * (1 - options.match_window_percent / 100) : 0;
  constexpr double kYield = .0005;  // of the longest delay: about what one more load costs a net with many
  const bool yields = options.cell_trade && start.worst < 0;
  options.yield = yields ? static_cast<float>(kYield * (period - start.worst)) : 0;
  options.least_worst = yields ? start.worst - options.yield : std::numeric_limits<float>::infinity();
  options.trade_failing
      = static_cast<size_t>(std::ranges::count_if(start.endpoints, [](const auto& e) { return std::isfinite(e.second.setup) && e.second.setup < 0; }));
}
}  // namespace

Stats optimize(Library& library, std::string_view top, const fast::Report_inputs& given, const tmap::Match_library& cells, const synth::Backsynth_seeds& seeds,
               const Options& requested) {
  // Timer and the scheduler observe the same invocation-local call limit, and the periods that the search moves.
  auto options = requested;
  auto inputs = given;
  Stats stats;
  const unsigned cover_calls = options.covers ? options.covers->calls : options.prior_cover_calls;
  stats.calls = cover_calls;
  if (options.calls < cover_calls + 2) {
    throw std::invalid_argument("backward synthesis needs at least two timing calls");
  }
  xag::Budget work{options.work};
  std::unique_ptr<Library> kept;
  Library seed;
  const auto prepare = [&](Library& copy, Library& source) {
    if (!copy_with_callees(copy, source, top)) {
      throw std::runtime_error("cannot copy backward seed");
    }
    if (options.prepare_timing) {
      options.prepare_timing(copy);
    }
  };
  prepare(seed, library);
  std::vector<Edit> installed;
  auto* current = &seed;
  Timer timer(*root(seed, top), inputs, cells, options, stats);
  // The netlist of the search keeps its buffer trees through the trials. They are put in order again each time the search goes on with
  // another netlist. The accepted batches bound these timings, so they are no calls.
  const bool keeps_trees = timer.timing.plans_trees();
  const auto order_trees = [&](Library& graph, Score& now, const std::function<bool(const Score&)>& good) {
    const auto calls = stats.calls;
    if (auto next = timer.order_trees(*root(graph, top), good)) {
      now = std::move(*next);
      ++stats.reordered;
    }
    stats.calls = calls;
  };
  // A complete replay already includes the winning tree order. Optimizing it once more on each cache hit can change the delivered buffers.
  const bool restored = options.mode == Mode::cells && !options.mapped.empty()
                        && std::ranges::all_of(options.mapped, [&](const auto& entry) { return options.finished.modules.contains(entry.first); });
  if (keeps_trees && !timer.timing.tree_plan()) {
    const auto calls = stats.calls;
    timer.initial = timer.keep_trees(*root(seed, top));
    stats.calls = calls;
  } else if (!restored) {
    order_trees(seed, timer.initial, [&](const Score& next) { return better(next, timer.initial); });
  }
  Priorities priorities;
  const auto path_report = options.local_sizing && options.mode == Mode::upstream ? rank_paths(timer, priorities) : std::string{};
  if (options.mode == Mode::upstream) {
    options.lent = stats.lent;
  }
  Control_audit controls;
  controls.capture(timer, true);
  // A new clock-directed trial cannot be judged by setup alone. A shared
  // load change can move a gate even when the edited root is on a data path.
  if ((options.clock_balance || options.clock_priority || inputs.predict_gate_insertion || inputs.clock_plan) && !clock_checks_complete(timer)) {
    options.replay = Replay::off;
    options.rounds = 0;
    stats.budget_reason = "incomplete_clock_checks";
  }
  // A replan that changes virtual buffer area needs a second timing
  // evaluation for global spacing. Explicit area controls use one call.
  const unsigned rebind_calls = inputs.virtual_data_limits && !options.placement ? 2 : 1;
  auto incumbent = timer.initial;
  // The first cover still supplies endpoint floors when a different cover starts the search, unless that one was a trade
  // (Score::traded). Replay and fresh edits must use the same controls.
  auto* baseline = options.covers && options.covers->original ? options.covers->original.get() : &seed;
  auto reference = baseline == &seed ? timer.initial : options.covers->base;
  const auto admissible = [&](Library& incumbent_graph, const Score& next) {
    const bool same = &incumbent_graph == baseline;
    std::optional<Score> original, previous;
    // A control differs from the score it stretches only when the wires move.
    const auto moves = [&](const Score& s) { return timer.geometry || timer.spread(next.area) != timer.spread(s.area); };
    const bool first_moves = moves(reference), last_moves = !same && moves(incumbent);
    if (!options.strict && (next.area > reference.area + 1e-6 || next.area > incumbent.area + 1e-6) && (first_moves || last_moves)) {
      if (stats.calls + 2 * rebind_calls + unsigned(first_moves) + unsigned(last_moves) > options.calls) {
        stats.exhausted = true;
        return false;
      }
      if (first_moves) {
        original = timer.measure(*root(*baseline, top), next.area, Timer::Loads::defer);
      }
      if (last_moves) {
        previous = timer.measure(*root(incumbent_graph, top), next.area, Timer::Loads::defer);
      }
    }
    const auto& first = original ? *original : reference;
    const auto& last = previous ? *previous : same ? first : incumbent;
    std::string reason;
    const bool fine = accept(reference, incumbent, next, first, last, options, &reason);
    if (!fine) {
      livehd::diag::info("pass.tmap", "backward-batch", "time").msg("refused: {}", reason).emit();
    }
    return fine;
  };
  const auto order_current = [&] {
    order_trees(*current, incumbent,
                [&](const Score& next) { return better(next, incumbent) && accept(reference, incumbent, next, reference, incumbent, options, nullptr); });
  };
  stats.before = incumbent.worst;
  stats.tns_before = incumbent.total;
  stats.area_before = incumbent.area;
  stats.period = timer.shortest_period();
  std::vector<tmap::Paired_cell> pairs;
  if ((options.rounds || options.replay != Replay::off) && options.calls > 2) {
    auto timing = liberty::timing::parse(inputs.liberty_text);
    pairs = tmap::paired_cells(inputs.liberty_text, &timing, true);
    if (options.available) {
      std::erase_if(pairs, [&](const auto& p) { return !options.available(p); });
    }
  }
  const bool cells_only = options.mode == Mode::cells;
  // An edit does not answer for a net that broke a fanout rule before the first one.
  const auto broken_before = cells_only && options.rounds ? timer.broken_drivers() : Timer::Drivers{};
  // The one period the cover ranking measures delay against, when the design has one.
  double period = 0;
  const auto terms_of_trade = [&] {
    options.cell_trade = requested.cell_trade;
    options.cell_sweeps = requested.cell_sweeps;
    set_trade(options, timer.timing.engine().constraints(), reference, timer.timing.aimed());
    period = options.trade_period;
  };
  terms_of_trade();
  // With every path on target there is nothing left to improve. A target that was only an aim then moves on, and every score is
  // measured again. The timer holds `current`, before and after, and none of this counts against the budget of the trials.
  const auto move_aim = [&] {
    if (!options.next_aim || !std::isfinite(incumbent.worst) || incumbent.worst < 0) {
      return;
    }
    auto next = options.next_aim(timer.clock_reach());
    if (!next || *next == inputs.setup_periods) {
      return;
    }
    const auto calls = stats.calls;
    inputs.setup_periods = std::move(*next);
    timer.initial = timer.measure(*root(seed, top));
    controls.capture(timer, true);
    reference = baseline == &seed ? timer.initial : timer.measure(*root(*baseline, top));
    incumbent = timer.measure(*root(*current, top));
    controls.capture(timer, false);
    stats.calls = calls;
    stats.before = timer.initial.worst;
    stats.tns_before = timer.initial.total;
    stats.period = timer.shortest_period();
    ++stats.aims;
    terms_of_trade();
  };
  options.wire_drift = inputs.wire.color ? 0.001 : 0;
  Cache cache(options, top, seeds, inputs);
  unsigned revision = 0;
  Replay_timing previous;
  // Colors whose journaled edits are not installed after replay: the search must be able to redo them.
  std::set<std::string, std::less<>> dropped;
  if (options.replay != Replay::off && !cells_only) {  // the cell rounds have no seed to find their edits in
    const auto records = cache.load(cells, pairs, previous);
    // Replay only recorded transactions. Look up dependencies by the producing
    // transaction, never by the net or cell number after earlier removals.
    const auto attempt = [&](std::string_view omit) {
      std::set<unsigned> live;
      // A port created or repurposed by an earlier crossing has no
      // producer transaction in the local cell graph. Carry that dependency
      // across the two written colors, never through a read-only neighbor.
      std::set<std::string> stale_ports;
      const auto bound = [&](std::string_view key) {
        if (!key.starts_with("transaction/")) {
          return true;
        }
        key.remove_prefix(std::string_view("transaction/").size());
        unsigned id = 0;
        const auto [end, error] = std::from_chars(key.begin(), key.end(), id);
        return error == std::errc{} && end != key.end() && *end == '_' && live.contains(id);
      };
      installed.clear();
      kept.reset();
      current = &seed;
      revision = 0;
      for (size_t i = 0; i < records.size(); ++i) {
        const auto& edit = records[i];
        const auto skip_boundary = [&] {
          if (edit.cross) {
            stale_ports.insert(edit.module);
            stale_ports.insert(edit.cross->wrappers.begin(), edit.cross->wrappers.end());
            if (edit.cross->writes_source) {
              stale_ports.insert(edit.cross->source);
            }
          }
        };
        const Backseed* source = nullptr;
        if (edit.cross) {
          const auto& x = *edit.cross;
          auto it = seeds.regions.find(x.source);
          if (std::ranges::any_of(x.wrappers, [&](const auto& name) { return name == omit || stale_ports.contains(name); }) || it == seeds.regions.end()
              || it->second->structure != x.structure || (x.writes_source && omit == x.source) || stale_ports.contains(x.source)) {
            skip_boundary();
            continue;
          }
          source = it->second.get();
        }
        const auto at = seeds.regions.find(edit.module);
        if (edit.module == omit || stale_ports.contains(edit.module) || at == seeds.regions.end() || at->second->structure != edit.structure
            || !std::ranges::all_of(edit.support, bound)) {
          skip_boundary();
          continue;
        }
        // A tied bus can have 64 members. Reuse one private copy for consecutive members
        // in the same definition, with the same binding checks as individual replay.
        size_t end = i + 1;
        while (!edit.cross && !edit.group && end < records.size()) {
          const auto& next = records[end];
          if (next.cross || next.group != end - i || next.transaction != edit.transaction + next.group || next.module != edit.module
              || next.structure != edit.structure || !std::ranges::all_of(next.support, bound)) {
            break;
          }
          ++end;
        }
        // All records share one private copy. A failed install may have written it: build it again from the members
        // that did install.
        const auto fresh = [&] {
          kept = std::make_unique<Library>();
          if (!copy_with_callees(*kept, seed, top)) {
            throw std::runtime_error("cannot copy backward replay");
          }
          for (const auto& done : installed) {
            if (!install(*kept, done, cells, done.transaction)) {
              throw std::runtime_error("backward replay is not repeatable");
            }
          }
        };
        const auto apply = [&](size_t stop) {
          if (!kept) {
            fresh();
          }
          for (size_t j = i; j < stop; ++j) {
            if (!install(*kept, records[j], cells, records[j].transaction, at->second.get(), source)) {
              fresh();
              return false;
            }
          }
          return true;
        };
        bool placed = apply(end);
        if (!placed && end > i + 1) {
          // Retry this member alone and let the loop check the others independently.
          end = i + 1;
          placed = apply(end);
        }
        if (!placed) {
          skip_boundary();
          continue;
        }
        for (size_t j = i; j < end; ++j) {
          installed.push_back(records[j]);
          live.insert(records[j].transaction);
        }
        i = end - 1;
        revision = records[i].transaction + 1;
        if (keeps_trees && records[i].reordered) {
          // The search chose the later edits with the trees in this order.
          const auto calls = stats.calls;
          auto now = timer.measure(*root(*kept, top));
          order_trees(*kept, now, [&](const Score& next) { return better(next, now) && accept(reference, now, next, reference, now, options, nullptr); });
          stats.calls = calls;
        }
      }
      stats.skipped = static_cast<unsigned>(records.size() - installed.size());
      if (installed.empty()) {
        kept.reset();
        return false;
      }
      current = kept.get();
      // Reserve a fresh rebind (or seed restoration) and publication.
      if (stats.calls + 3 * rebind_calls > options.calls) {
        stats.exhausted = true;
        return false;
      }
      auto replay = timer.measure(*root(*kept, top));
      // The graph under test is private. The incumbent is the selected seed.
      const auto calls = stats.calls;
      if (!admissible(seed, replay)) {
        return false;
      }
      // A spacing control left the timer on another graph.
      if (stats.calls != calls && timer.measure(*root(*kept, top)) != replay) {
        return false;
      }
      incumbent = std::move(replay);
      return true;
    };
    bool ok = attempt({});
    if (!ok && kept && options.replay == Replay::recover) {
      // Every changed color can affect a failing path through side loads or
      // area stretch. Test one omission at a time within the same call cap.
      std::set<std::string> colors;
      for (const auto& edit : installed) {
        colors.insert(edit.module);
        if (edit.cross) {
          colors.insert(edit.cross->wrappers.begin(), edit.cross->wrappers.end());
          if (edit.cross->writes_source) {
            colors.insert(edit.cross->source);
          }
        }
      }
      for (const auto& module : colors) {
        if (colors.size() == 1 || stats.exhausted) {
          break;
        }
        ++stats.retries;
        if (attempt(module)) {
          ok = true;
          break;
        }
      }
    }
    if (ok) {
      if (stats.skipped || !installed.back().reordered) {
        order_current();
      }
      stats.replayed = static_cast<unsigned>(installed.size());
      controls.capture(timer, false);
    } else if (kept || stats.retries) {
      stats.reverted = true;
      installed.clear();
      kept.reset();
      current = &seed;
      revision = 0;
      if (stats.calls + rebind_calls <= options.calls) {
        incumbent = timer.measure(*root(seed, top));
      } else {
        incumbent = timer.initial;
        stats.exhausted = true;
      }
    }
    move_aim();
    if (options.replay == Replay::adaptive) {
      if (!ok || stats.skipped) {
        stats.budget_reason = records.empty() ? "no_edits" : stats.reverted ? "rejected" : "partial";
      } else {
        stats.budget_reason = previous.compare(Replay_timing::capture(timer, incumbent));
        if (stats.budget_reason == "stable") {
          // Covers and replay can already consume a quarter of the budget.
          // Shorten only the remaining search. Reserve pricing, one complete
          // trial, both spacing controls, retrace and publication if possible.
          const unsigned remaining = requested.calls - stats.calls;
          const unsigned minimum = 1 + 4 * rebind_calls + 2;
          options.calls = stats.calls + std::min(remaining, std::max(minimum, remaining / 4));
        }
      }
    }
    std::set<unsigned> kept_edits;
    for (const auto& edit : installed) {
      kept_edits.insert(edit.transaction);
    }
    for (const auto& edit : records) {
      if (kept_edits.contains(edit.transaction)) {
        continue;
      }
      dropped.insert(edit.module);
      if (edit.cross) {
        dropped.insert(edit.cross->wrappers.begin(), edit.cross->wrappers.end());
        if (edit.cross->writes_source) {
          dropped.insert(edit.cross->source);
        }
      }
    }
  }
  stats.call_limit = options.calls;
  const bool search = options.replay == Replay::off || options.replay == Replay::resume || options.replay == Replay::adaptive;
  // The timer holds the search's starting graph here: the seed or the verified replay.
  // Later trials leave it on other graphs, so a run that publishes nothing saves these slacks.
  Replay_timing entry;
  const bool journal = search && !options.cache_directory.empty();
  if (journal) {
    entry.regions = Replay_timing::region_slack(timer);
  }
  // An unchanged color reopens when its worst slack lost more than this since its last search and is now below what the whole
  // design ended with the last time. A color that got slower beside faster logic than that has nothing to win back. Neither
  // has one that still meets the requested clock.
  constexpr float kReopen = .01F;  // of the critical path delay
  std::set<std::string, std::less<>> open;
  if (journal && options.scope && options.replay == Replay::adaptive) {
    previous.regions = cache.load_regions();
  }
  // Color -> its netlist is the one the last run ended with.
  std::map<std::string, bool> colors;
  if (cells_only) {
    for (const auto& [name, slack] : entry.regions) {
      colors.emplace(name, options.finished.modules.contains(name));
    }
  } else {
    for (const auto& [name, region] : seeds.regions) {
      colors.emplace(name, region->cached_nodes && !dropped.contains(name));
    }
  }
  const bool scoped = journal && options.scope && options.replay == Replay::adaptive && !previous.regions.empty()
                      && (cells_only ? !options.finished.empty() : !colors.empty());
  if (scoped) {
    const float reopen_ps = kReopen * timer.timing.engine().critical_path_ps();
    auto ended = std::ranges::min(previous.regions | std::views::values);
    if (options.trade_floor > 0) {
      ended = std::min(ended, 0.f);
    }
    for (const auto& [name, same] : colors) {
      if (!same) {
        open.insert(name);
        continue;
      }
      const auto now = entry.regions.find(name);
      const auto before = previous.regions.find(name);
      if (now != entry.regions.end() && (before == previous.regions.end() || (now->second < before->second - reopen_ps && now->second < ended))) {
        open.insert(name);
        ++stats.reopened;
      }
    }
    stats.open_colors = static_cast<unsigned>(open.size());
    stats.colors = static_cast<unsigned>(colors.size());
  }
  // One exchange rate between area and time for this design: the slack lost when the same netlist is spaced for 1%
  // more area. Every copy is charged its own area at that rate before it may spend a trial.
  std::optional<float> area_price;
  if (search && options.price_copies && !timer.geometry && options.mode != Mode::cells && options.rounds && incumbent.area > 0 && std::isfinite(incumbent.worst)
      && incumbent.worst < 0 && stats.calls + 1 + 4 * rebind_calls <= options.calls) {
    constexpr double grown = 0.01;
    const double at = timer.spaced();
    const auto spaced = timer.respace(at * (1 + grown));
    if (std::isfinite(spaced.worst)) {
      area_price = std::max(0.f, incumbent.worst - spaced.worst) / static_cast<float>(grown);
      stats.area_price = *area_price;
    }
    if (timer.respace(at, Timer::Loads::record) != incumbent) {
      throw std::runtime_error("backward timing changed after the spacing control");
    }
  }
  bool cells_cut = false;
  std::optional<Cell_choices> choices;
  std::optional<Deep_forms> deep;
  std::vector<std::shared_ptr<Path_arcs>> arcs;
  for (unsigned lane = 0; cells_only && lane < std::max(1u, inputs.threads); ++lane) {
    arcs.push_back(path_arcs(cells));
  }
  stats.cell_stop = scoped && open.empty() ? "unchanged" : "rounds";
  // A large window takes the cells beside a path, and the paths through them wait. When a round gains nothing the next
  // one looks at the small windows alone. The large ones come back with the next gain.
  bool narrow = false;
  bool adders = cells_only && !pairs.empty();  // the next round is the one of the paired masters
  // A round looks at the slowest paths, unless the requested clock is met, and at the next part of a sweep over all cells. The
  // cells off the slowest paths give back the area they do not need for their speed. There are two sweeps: composed forms cost
  // several times the search of the others and wait for the second one. More of them save next to nothing.
  bool sweeping = cells_only && options.cell_sweeps, last_sweep = false;
  std::set<std::pair<std::string, std::string>> had_turn;
  const auto end_of_sweep = [&] {
    sweeping = deep && !std::exchange(last_sweep, true);
    had_turn.clear();
  };
  const auto slow_paths = [&] { return !(options.trade_floor > 0 && incumbent.worst >= 0); };
  // After a round without a gain: is there anything left to look at?
  // A paired master is slower than the gates it replaces, and a late path refuses it. After a sweep, or when nothing else is
  // left, the pairs have another round if the paths have more slack than they had then.
  std::pair<float, float> paired{-inf, -inf};
  const auto pair_again = [&] {
    return adders = cells_only && !pairs.empty() && (incumbent.worst > paired.first + 0.001f || incumbent.total > paired.second + 0.001f);
  };
  const auto go_on = [&] { return sweeping || (deep && slow_paths() && !std::exchange(narrow, true)) || pair_again(); };
  for (unsigned round = 0; search && (!scoped || !open.empty()) && round < options.rounds && std::isfinite(incumbent.worst); ++round) {
    if (round) {
      move_aim();
    }
    if (stats.calls + 3 * rebind_calls > options.calls || !work.available()) {
      stats.exhausted = true;
      stats.cell_stop = work.available() ? "calls" : "work";
      break;
    }
    // The cell rounds end when no path gains. Their credits are one ceiling for all of them, not a share per round.
    // The round of the paired masters visits each cell once. It has no share in them.
    const bool pairing = std::exchange(adders, false);
    const unsigned part_of = sweeping ? 1 + last_sweep : 0;
    if (pairing) {
      paired = {incumbent.worst, incumbent.total};
    }
    xag::Budget sweep{xag::unlimited_work};
    auto round_work = pairing ? sweep : work.slice(xag::unlimited_work, cells_only ? 1 : options.rounds - round);
    if (cells_only && !choices) {
      choices.emplace(cells);
      if (options.cell_inputs > tmap::kMaxLeaves || options.cell_gates > 2) {
        deep.emplace(*choices, cells, options.cell_gates);
      }
    }
    if (deep) {
      deep->trim();
    }
    stats.cell_rounds += cells_only;
    const auto before_round = stats.calls;
    // Edits are timed in the graph the timer holds, and only where they change it. Measured wires and planned clocks
    // need a new binding per trial.
    const bool in_place = !timer.geometry && !inputs.clock_plan && timer.timing.bound().netlist->types().corners() == 1;
    Scheduler scheduler(timer, seeds, pairs, round_work, area_price, scoped ? &open : nullptr, !in_place);
    Requests batch;
    if (pairing) {
      batch = scheduler.paired();
    } else {
      const Cell_round terms{.choices = choices ? &*choices : nullptr,
                             .tables = &arcs,
                             .larger = !deep || narrow ? nullptr : &*deep,
                             .slowest = slow_paths(),
                             .sweep = sweeping,
                             .last_sweep = last_sweep};
      scheduler.had_turn = std::move(had_turn);
      batch = scheduler.run(priorities, incumbent.area, nullptr, options.clock_report ? &controls : nullptr, terms);
      had_turn = std::move(scheduler.had_turn);
      // The cells that this round builds had their turn: a sweep does not come back for them.
      if (sweeping && scheduler.swept_all) {
        end_of_sweep();
        pair_again();
      }
    }
    if (cells_only) {
      livehd::diag::info("pass.tmap", "backward-batch", "time")
          .msg("round {} {}: {} proposals, {} swept, {} windows", round,
               pairing ? "pairs" : part_of ? part_of == 2 ? "sweep 2" : "sweep 1" : narrow ? "paths, small" : "paths", batch.sharing.size(), scheduler.swept,
               stats.windows)
          .emit();
    }
    if (!pairing) {
      work.absorb(round_work);
    } else if (batch.sharing.empty()) {
      continue;
    }
    // The single cell round has no later round to notice that its credits ran out on the index or the windows.
    cells_cut |= cells_only && (round_work.exhausted || !work.available());
    if (cells_only && batch.sharing.empty() && !cells_cut && go_on()) {
      continue;
    }
    if (cells_only && batch.sharing.empty()) {
      stats.cell_stop = cells_cut ? "work" : "converged";
      break;
    }
    // Check the first successful journal against a newly bound hierarchy
    // before relying on its ordering in this revision.
    // A priced rank is already an estimate of the grown design: it orders trials and proves nothing.
    if (auto check = std::ranges::find_if(batch.splits, [](const auto& split) { return split.rank.has_value(); });
        !in_place && !area_price && check != batch.splits.end()) {
      Library fresh;
      if (copy_with_callees(fresh, *current, top) && install(fresh, check->root, cells, revision)) {
        const auto score = timer.measure(*root(fresh, top), incumbent.area, Timer::Loads::defer);
        if (std::abs(check->rank->first - score.worst) < 0.001f && std::abs(check->rank->second - score.total) < 0.001f) {
          ++stats.matched;
          std::stable_sort(batch.splits.begin(), batch.splits.end(), [](const auto& a, const auto& b) { return a.rank > b.rank; });
        } else {
          ++stats.fallback;
        }
      }
    }
    // Shared leaves can create a new cross-color broadcast. Reject that
    // proposal on the private graph before it reaches the published netlist.
    const auto timed_illegal = [&]() -> std::vector<uint32_t> {
      if (!cells_only) {
        return {};
      }
      auto broken = timer.new_fanout_violations(broken_before);
      if (!broken.empty()) {
        const auto& bound = timer.timing.bound();
        const auto pin = bound.netlist->driver_of(broken.front());
        livehd::diag::info("pass.tmap", "backward-batch", "time")
            .msg("round {} breaks a fanout rule at {}.{}", round, bound.name(bound.netlist->cell_of(pin)), bound.netlist->pin_type(pin).name)
            .emit();
      }
      return broken;
    };
    // Set while the timer still holds the winner, timed in full.
    bool timed_winner = false;
    Score best = incumbent;
    std::unique_ptr<Library> winner;
    Batch chosen;
    bool balanced = false;
    const auto trial = [&](const Edit& edit, std::span<const Edit> others = {}) -> std::optional<Score> {
      // Always reserve one retrace and the final publication check.
      if (stats.calls + 3 * rebind_calls > options.calls) {
        stats.exhausted = true;
        return {};
      }
      auto scratch = std::make_unique<Library>();
      if (!copy_with_callees(*scratch, *current, top)) {
        throw std::runtime_error("cannot copy backward mapping trial");
      }
      if (!install(*scratch, edit, cells, revision)) {
        stats.boundary.invalid += edit.cross.has_value();
        ++stats.invalid;
        return {};
      }
      unsigned index = revision;
      for (const auto& lane : others) {
        if (!install(*scratch, lane, cells, ++index)) {
          ++stats.invalid;
          return {};
        }
      }
      ++stats.trials;
      const bool balancing = !batch.balance.empty() && &edit == &batch.balance.front();
      stats.balance_trials += balancing;
      controls.edits(edit, others, Control_audit::Event::trial);
      stats.boundary.timed += edit.cross.has_value();
      auto result = timer.measure(*root(*scratch, top), 0, Timer::Loads::defer);
      livehd::diag::info("pass.tmap", "backward-trial", "time")
          .msg(
              "{} root {} cone {} new {} moved {} worst {:.4f} area {:.5f} coverage {} over {} TNS {:.4f} violations {} ({:+}) excess {:+.7f} cuts {:+} unresolved {:+} edits {}",
              edit.module, edit.cone.back().name, edit.cone.size(), edit.plan.steps.size(), edit.move.size(), result.worst, result.area,
              result.endpoints.size(), result.over, result.total, result.violations, int64_t(result.violations) - int64_t(incumbent.violations),
              result.electrical - incumbent.electrical, int64_t(result.cuts) - int64_t(incumbent.cuts),
              int64_t(result.unresolved) - int64_t(incumbent.unresolved), 1 + others.size())
          .emit();
      // A split needs its score for coupled upstream replication even when rejected.
      // A rejected group must leave the lead eligible for a separate trial.
      const auto reject = [&]() -> std::optional<Score> {
        ++stats.rejected;
        controls.edits(edit, others, Control_audit::Event::rejected);
        if (!others.empty()) {
          return {};
        }
        return std::move(result);
      };
      if (!better(result, best)) {
        return reject();
      }
      // A failed necessary condition cannot be rescued by a spacing
      // control. Keep its timing for the coupled upstream request.
      if ((result.area > incumbent.area + 1e-6
           && (result.worst <= incumbent.worst + 0.0001f || !growth_pays(incumbent.worst, incumbent.area, result.worst, result.area, period, options)))
          || (result.area > reference.area + 1e-6 && result.worst <= reference.worst + 0.0001f) || result.total + 0.0001f < incumbent.total
          || result.over > incumbent.over || result.excess > incumbent.excess || result.cuts > incumbent.cuts || result.unresolved > incumbent.unresolved
          || result.unclocked > incumbent.unclocked || result.unsupported > incumbent.unsupported || (options.max_area > 0 && result.area > options.max_area)) {
        return reject();
      }
      // Ranking and guards need the engine's actual loads, but only an
      // installable result needs a named snapshot for the rebind check.
      timer.record_loads(result);
      // admissible() may rebind the timer to a spacing control.
      if (!timed_illegal().empty() || !admissible(*current, result)) {
        return reject();
      }
      best = result;
      winner = std::move(scratch);
      balanced = balancing;
      chosen = {edit};
      chosen.insert(chosen.end(), others.begin(), others.end());
      return result;
    };
    // The proposals in the order of the request lists. Time each one alone, then add them up by what they leave, in
    // one netlist: the windows of one color rarely touch those of another, and a round can take all of them.
    struct Candidate {
      const Edit* lead;
      std::span<const Edit> others;
      bool once = false;  // from a sweep: a refusal is final
      Trial_session::Result alone{};
    };
    std::vector<Candidate> pool, opaque;
    std::vector<std::pair<Candidate, Trial_session::Result>> picked;  // with the running result
    std::vector<Candidate> timed;                                     // every proposal the session timed
    if (in_place) {
      const size_t pool_limit = cells_only ? 65536 : 512;
      // A cell transaction that moves no endpoint yet can do so behind another one: its trials are in place.
      const unsigned passes = cells_only ? 16 : 3;
      const auto offer = [&](const Edit& lead, std::span<const Edit> others = {}, bool once = false) {
        if (pool.size() < pool_limit) {
          pool.push_back({&lead, others, once});
        }
      };
      if (!batch.balance.empty()) {
        offer(batch.balance.front(), std::span(batch.balance).subspan(1));
      }
      if (batch.lanes.size() > 1) {
        offer(batch.lanes.front(), std::span(batch.lanes).subspan(1));
      }
      for (size_t i = 0; i < std::max(batch.sharing.size(), batch.splits.size()); ++i) {
        if (i < batch.sharing.size()) {
          offer(batch.sharing[i], batch.tied[i], i >= batch.swept);
          if (!batch.tied[i].empty()) {
            offer(batch.sharing[i], {}, i >= batch.swept);
          }
        }
        if (i < batch.splits.size()) {
          const auto& split = batch.splits[i];
          offer(split.root);
          if (split.chain) {
            offer(*split.chain);
          }
          if (split.reverse) {
            offer(*split.reverse);
          }
        }
      }
      // A lane costs an evaluation of the design and a copy of its timing: a few trials pay for it, and with many lanes the
      // copies wait for the memory more than they compute.
      constexpr size_t kMaxLanes = 32;
      Trial_pool trials(timer, reference, incumbent, std::min<size_t>({std::max(1u, inputs.threads), kMaxLanes, 1 + pool.size() / 8}));
      livehd::diag::info("pass.tmap", "backward-batch", "time").msg("round {}: {} proposals on {} lanes", round, pool.size(), trials.lanes()).emit();
      const auto start = trials.front().result();
      const auto left = [&](const Trial_session::Result& next, double from) {
        return next.worst - area_price.value_or(0.f) * static_cast<float>(std::max(0.0, next.area - from) / incumbent.area);
      };
      // The conditions of accept() that an edit of its own has to meet: growth pays in worst slack.
      const auto gains = [&](const Trial_session::Result& next, const Trial_session::Result& from) {
        constexpr float eps = 0.0001f;
        if (options.cell_trade && !(options.max_area > 0 && next.area > options.max_area)
            && trade_pays(from.worst, from.total, from.area, next.worst, next.total, next.area, options)) {
          return true;
        }
        if (!std::isfinite(next.worst) || next.total + eps < from.total || next.worst + eps < from.worst
            || (options.max_area > 0 && next.area > options.max_area)) {
          return false;
        }
        if (next.area > from.area + 1e-6) {
          return !cells_only && left(next, from.area) > from.worst + eps && growth_pays(from.worst, from.area, next.worst, next.area, period, options);
        }
        return next.worst > from.worst + eps || next.total > from.total + eps || next.area < from.area - 1e-6;
      };
      std::vector<uint8_t> placed(pool.size());
      trials.each(pool.size(), [&](Trial_session& session, size_t i) {
        auto& candidate = pool[i];
        const auto at = session.mark();
        placed[i] = session.apply(*candidate.lead, candidate.others, revision);
        candidate.alone = placed[i] ? session.result() : Trial_session::Result{-inf, 0, 0};
        session.undo(at);
      });
      stats.journaled += static_cast<unsigned>(pool.size());
      for (size_t i = 0; i < pool.size(); ++i) {
        const auto& candidate = pool[i];
        if (!placed[i]) {
          opaque.push_back(candidate);
          continue;
        }
        timed.push_back(candidate);
        controls.edits(*candidate.lead, candidate.others, Control_audit::Event::trial);
        stats.balance_trials += !batch.balance.empty() && candidate.lead == &batch.balance.front();
        livehd::diag::info("pass.tmap", "backward-trial", "time")
            .msg("{} root {} cone {} new {} moved {} worst {:.4f} area {:.5f} TNS {:.4f} edits {} in place", candidate.lead->module,
                 candidate.lead->cone.back().name, candidate.lead->cone.size(), candidate.lead->plan.steps.size(), candidate.lead->move.size(),
                 candidate.alone.worst, candidate.alone.area, candidate.alone.total, 1 + candidate.others.size())
            .emit();
        const bool split = !candidate.lead->move.empty();
        stats.priced_out += split && candidate.alone.worst > start.worst + 0.0001f && left(candidate.alone, start.area) <= start.worst + 0.0001f;
      }
      // An edit that loses slack alone does not earn it back behind another one. One that changes nothing may, unless a refusal
      // is final.
      std::erase_if(pool, [&](const Candidate& c) {
        return c.once ? !gains(c.alone, start)
                      : !(c.alone.worst + 0.0001f >= start.worst && c.alone.total + 0.0001f >= start.total)
                            && !trade_pays(start.worst, start.total, start.area, c.alone.worst, c.alone.total, c.alone.area, options);
      });
      std::stable_sort(pool.begin(), pool.end(), [&](const Candidate& a, const Candidate& d) {
        if (options.cell_trade) {
          return trade_cost(a.alone.worst, a.alone.total, a.alone.area, options) < trade_cost(d.alone.worst, d.alone.total, d.alone.area, options);
        }
        return std::tuple{left(a.alone, start.area), a.alone.total, -a.alone.area} > std::tuple{left(d.alone, start.area), d.alone.total, -d.alone.area};
      });
      auto now = start;
      unsigned next_revision = revision;
      const auto pays = [&](Trial_session& session, const Trial_session::Result& next) {
        return gains(next, now) && session.protects(next) && (!cells_only || session.within_limits());
      };
      // Most edits of a sweep are kept. Lanes would repeat each of them and discard what they tried behind it, so one session
      // adds them up after the others.
      const auto swept = std::stable_partition(pool.begin(), pool.end(), [](const Candidate& c) { return !c.once; });
      const std::vector<Candidate> rest(swept, pool.end());
      pool.erase(swept, pool.end());
      // Add the candidates up in order. The lanes try the next ones on the same state. The first that gains is kept on
      // every lane, and the ones after it are tried behind it. Most turns end after a few trials, so more lanes would mostly
      // repeat kept edits. The result does not depend on their number.
      constexpr size_t kPickLanes = 8;
      trials.narrow(kPickLanes);
      enum class Outcome : uint8_t { blocked, refused, accepted };
      const size_t lanes = trials.lanes();
      for (unsigned pass = 0; pass < passes; ++pass) {
        const auto before = picked.size();
        std::vector<Candidate> again;
        for (size_t next = 0; next < pool.size();) {
          // Only the prefix up to the first accepted edit is consumed.
          // Bound speculative work and scratch space independently of the
          // number of remaining proposals. Keep the same acceptance order.
          const auto count = std::min(pool.size() - next, lanes);
          std::vector<Outcome> outcome(count, Outcome::blocked);  // an earlier pick took its window
          std::vector<Trial_session::Result> results(count);
          std::atomic<size_t> accepted{count};
          trials.each(count, [&](Trial_session& session, size_t i) {
            if (i > accepted.load(std::memory_order_relaxed)) {
              return;  // behind a pick of this turn: tried again on the state it leaves
            }
            const auto& candidate = pool[next + i];
            const auto at = session.mark();
            if (session.apply(*candidate.lead, candidate.others, next_revision)) {
              results[i] = session.result();
              outcome[i] = pays(session, results[i]) ? Outcome::accepted : Outcome::refused;
              if (outcome[i] == Outcome::accepted) {
                auto nearest = accepted.load();
                while (i < nearest && !accepted.compare_exchange_weak(nearest, i)) {
                }
              }
            }
            if (lanes > 1 || outcome[i] != Outcome::accepted) {
              session.undo(at);
            } else {
              session.keep();
            }
          });
          size_t used = 0;
          while (used < count && outcome[used] != Outcome::accepted) {
            if (outcome[used] == Outcome::refused) {
              again.push_back(pool[next + used]);
            }
            ++used;
          }
          if (used < count) {
            const auto& candidate = pool[next + used];
            if (lanes > 1) {
              trials.all([&](Trial_session& session) {
                (void)session.mark();
                if (!session.apply(*candidate.lead, candidate.others, next_revision)) {
                  throw std::runtime_error("backward trial is not repeatable");
                }
                session.keep();
              });
            }
            now = results[used++];
            picked.emplace_back(candidate, now);
            next_revision += 1 + static_cast<unsigned>(candidate.others.size());
          }
          stats.journaled += static_cast<unsigned>(used);
          next += used;
        }
        pool = std::move(again);
        if (picked.size() == before) {
          break;
        }
      }
      auto& session = trials.front();
      for (const auto& candidate : rest) {
        const auto at = session.mark();
        if (!session.apply(*candidate.lead, candidate.others, next_revision)) {
          continue;  // an earlier pick took its window
        }
        const auto next = session.result();
        if (!pays(session, next)) {
          session.undo(at);
          continue;
        }
        session.keep();
        now = next;
        picked.emplace_back(candidate, now);
        next_revision += 1 + static_cast<unsigned>(candidate.others.size());
      }
      stats.journaled += static_cast<unsigned>(rest.size());
    }
    // Install the first `count` picks on a copy. A pick that does not install is returned in `failed`.
    struct Picked_batch {
      std::unique_ptr<Library> graph;
      Batch members;
      std::optional<size_t> failed;
    };
    const auto assemble = [&](size_t count) {
      Picked_batch out{.graph = std::make_unique<Library>()};
      if (!copy_with_callees(*out.graph, *current, top)) {
        throw std::runtime_error("cannot copy backward mapping trial");
      }
      for (size_t i = 0; i < count; ++i) {
        const auto& pick = picked[i].first;
        for (size_t j = 0; j <= pick.others.size(); ++j) {
          auto edit = j ? pick.others[j - 1] : *pick.lead;
          const auto at = seeds.regions.find(edit.module);
          const auto from = edit.cross ? seeds.regions.find(edit.cross->source) : seeds.regions.end();
          const bool known = at != seeds.regions.end() && !edit.support.empty() && (!edit.cross || from != seeds.regions.end());
          if (!install(*out.graph, edit, cells, revision + static_cast<unsigned>(out.members.size()), known ? at->second.get() : nullptr,
                       known && edit.cross ? from->second.get() : nullptr, known ? &edit.support : nullptr)) {
            stats.boundary.invalid += edit.cross.has_value();
            ++stats.invalid;
            out.failed = i;
            return out;
          }
          out.members.push_back(std::move(edit));
        }
      }
      return out;
    };
    // The picks that built a cell on one of these nets of the batch the timer holds, the last one of each net. A cell
    // carries the number of the edit that built it.
    const auto makers = [&](std::span<const uint32_t> nets, size_t count) {
      std::vector<size_t> owner;  // of each edit of the batch
      for (size_t i = 0; i < count; ++i) {
        owner.insert(owner.end(), 1 + picked[i].first.others.size(), i);
      }
      const auto& bound = timer.timing.bound();
      const auto edit_of = [&](uint32_t pin) -> std::optional<size_t> {
        const auto& node = bound.cell_node[bound.netlist->cell_of(pin)];
        const auto made = node.is_invalid() ? std::nullopt : built_by(node.get_name());
        return made && *made >= revision && *made - revision < owner.size() ? std::optional{owner[*made - revision]} : std::nullopt;
      };
      std::set<size_t> found;
      for (const auto net : nets) {
        auto last = edit_of(bound.netlist->driver_of(net));
        for (const auto sink : bound.netlist->sinks_of(net)) {
          last = std::max(last, edit_of(sink));
        }
        if (last) {
          found.insert(*last);
        }
      }
      return found;
    };
    // Bind and time the picked edits together. The full check also covers hold, the electrical limits and the real
    // spacing. If it refuses the batch, try shorter prefixes, then go on without the first pick.
    constexpr unsigned max_illegal = 32;
    unsigned illegal = 0;
    for (size_t take = picked.size(), tries = 0; take && tries < 6; ++tries) {
      if (stats.calls + 3 * rebind_calls > options.calls) {
        stats.exhausted = true;
        break;
      }
      auto [scratch, members, failed] = assemble(take);
      if (failed) {
        picked.erase(picked.begin() + static_cast<std::ptrdiff_t>(*failed));
        take = std::min(take, picked.size());
        continue;
      }
      ++stats.trials;
      for (size_t i = 0; i < take; ++i) {
        stats.boundary.timed += picked[i].first.lead->cross.has_value();
      }
      auto result = timer.measure(*root(*scratch, top), 0, Timer::Loads::defer);
      const auto& expected = picked[take - 1].second;
      const bool match = std::abs(expected.worst - result.worst) < 0.001f && std::abs(expected.total - result.total) < 0.001f + 1e-5f * std::abs(result.total);
      ++(match ? stats.matched : stats.fallback);
      livehd::diag::info("pass.tmap", "backward-batch", "time")
          .msg("round {} picks {} edits {} worst {:.4f} -> {:.4f} (in place {:.4f}) TNS {:.4f} -> {:.4f} (in place {:.4f}) area {:.5f} -> {:.5f}", round, take,
               members.size(), incumbent.worst, result.worst, expected.worst, incumbent.total, result.total, expected.total, incumbent.area, result.area)
          .emit();
      bool ok = better(result, incumbent) || trade_pays(incumbent.worst, incumbent.total, incumbent.area, result.worst, result.total, result.area, options);
      if (const auto broken = ok ? timed_illegal() : std::vector<uint32_t>{}; !broken.empty()) {
        ok = false;
        // Shorter prefixes keep the first picks. One pick that breaks the fanout rules there would refuse them all, so
        // find the picks that break them and drop those alone. This needs no timing.
        if (illegal < max_illegal) {
          if (const auto culprits = makers(broken, take); !culprits.empty()) {
            illegal += static_cast<unsigned>(culprits.size());
            stats.rejected += static_cast<unsigned>(culprits.size());
            --tries;
            for (const auto i : culprits | std::views::reverse) {
              picked.erase(picked.begin() + static_cast<std::ptrdiff_t>(i));
            }
            take = std::min(take - culprits.size(), picked.size());
            continue;
          }
          // No cell of the nets is new: the pick only moved readers. Look for it by halves.
          size_t good = 0, bad = take;
          while (bad - good > 1 && !failed) {
            const auto middle = good + (bad - good) / 2;
            auto prefix = assemble(middle);
            failed = prefix.failed;
            if (!failed) {
              (timer.new_fanout_violations(broken_before, root(*prefix.graph, top).get()).empty() ? good : bad) = middle;
            }
          }
          ++illegal;
          ++stats.rejected;
          --tries;
          picked.erase(picked.begin() + static_cast<std::ptrdiff_t>(failed.value_or(bad - 1)));
          take = std::min(take, picked.size());
          continue;
        }
      }
      if (ok) {
        const auto calls = stats.calls;
        timer.record_loads(result);
        ok = admissible(*current, result);
        timed_winner = ok && stats.calls == calls;
      }
      if (ok) {
        best = std::move(result);
        winner = std::move(scratch);
        chosen = std::move(members);
        for (size_t i = 0; i < take; ++i) {
          std::erase_if(timed, [&](const Candidate& c) { return c.lead == picked[i].first.lead && c.others.size() == picked[i].first.others.size(); });
        }
        balanced = !batch.balance.empty()
                   && std::ranges::any_of(picked | std::views::take(take), [&](const auto& p) { return p.first.lead == &batch.balance.front(); });
        break;
      }
      ++stats.rejected;
      if (stats.exhausted) {
        break;
      }
      if (take > 1) {
        take /= 2;
      } else {
        picked.erase(picked.begin());
        take = picked.size();
      }
    }
    for (const auto& candidate : timed) {
      controls.edits(*candidate.lead, candidate.others, Control_audit::Event::rejected);
    }
    // What the session cannot patch still gets a few full trials.
    if (in_place && !winner) {
      for (size_t i = 0; i < std::min<size_t>(opaque.size(), 4) && !stats.exhausted; ++i) {
        trial(*opaque[i].lead, opaque[i].others);
      }
    }
    std::optional<Score> split_score;
    const Split* split = nullptr;
    size_t k = 0, j = 0;
    // Interleave late-function requests and reader splits. The upstream
    // allowance never displaces a root from the 24-root shortlist.
    for (unsigned n = 0; !in_place && n < 24 && !stats.exhausted; ++n) {
      if (n == 0 && !batch.balance.empty()) {
        trial(batch.balance.front(), std::span(batch.balance).subspan(1));
      } else if (n == unsigned(!batch.balance.empty()) && batch.lanes.size() > 1) {
        trial(batch.lanes.front(), std::span(batch.lanes).subspan(1));
      } else if (k < batch.sharing.size() && (n % 2 == 0 || j >= batch.splits.size())) {
        const auto& lead = batch.sharing[k];
        const auto& tied = batch.tied[k++];
        // A failed install or a rejected group can still have a profitable lead.
        if (!trial(lead, tied) && !tied.empty() && !stats.exhausted) {
          trial(lead);
        }
      } else if (j < batch.splits.size()) {
        const auto& candidate = batch.splits[j++];
        auto score = trial(candidate.root);
        if (score && candidate.chain && (!split_score || better(*score, *split_score))) {
          split_score = std::move(*score);
          split = &candidate;
        }
      } else {
        break;
      }
    }
    if (split && !stats.exhausted) {
      trial(*split->chain);
      if (split->reverse) {
        trial(*split->reverse);
      }
    }
    if (!winner) {
      if (!stats.exhausted && stats.calls + 3 * rebind_calls <= options.calls && (pairing || go_on())) {
        // A refused batch leaves the timer on its own netlist, which is gone. The next round reads the current one.
        if (stats.calls != before_round && timer.measure(*root(*current, top)) != incumbent) {
          throw std::runtime_error("backward timing changed after a refused batch");
        }
        continue;
      }
      stats.cell_stop = stats.exhausted ? "calls" : "converged";
      break;
    }
    // The batch check may leave the timer on the winner. Otherwise bind it again. Both count as a call: the limit bounds
    // the rounds, and a cheaper check must not turn into more of them.
    stats.calls += timed_winner;
    auto check = timed_winner ? std::move(best) : timer.measure(*root(*winner, top));
    if (!timed_winner && check != best) {
      throw std::runtime_error("backward trial changed on full rebind");
    }
    kept = std::move(winner);
    current = kept.get();
    narrow = false;
    if (chosen.front().cross) {
      const auto& x = *chosen.front().cross;
      stats.boundary.search_wire_delta_ff += check.wire_cap_ff - incumbent.wire_cap_ff;
      diag::info("pass.tmap", "backward-boundary", "time")
          .msg("{} {} to {} {} ports {} WNS {:+.4f} ps wire {:+.4f} fF", x.source, chosen.front().cone.front().name, chosen.front().module,
               chosen.front().cone.back().name, x.ports, check.worst - incumbent.worst, check.wire_cap_ff - incumbent.wire_cap_ff)
          .emit();
    }
    stats.balance_commits += balanced;
    incumbent = std::move(check);
    const auto orders = stats.reordered;
    order_current();
    chosen.back().reordered = stats.reordered != orders;
    if (options.yield > 0) {  // the hairs do not add up
      options.least_worst = std::max(options.least_worst, incumbent.worst - options.yield);
    }
    controls.edits(chosen.front(), std::span(chosen).subspan(1), Control_audit::Event::accepted);
    controls.capture(timer, false);
    for (auto& edit : chosen) {
      edit.transaction = revision++;
      ++stats.commits;
      stats.splits += !edit.move.empty();
      stats.upstream += edit.upstream;
      stats.paired += edit.pair.has_value();
      stats.tied += edit.group != 0;
      installed.push_back(std::move(edit));
    }
  }
  Replay_timing published_timing;
  if (kept) {
    // Replay edits on the original, pre-SRAM representation. Macro
    // generation consumes memory bodies, so verify a separate copy before
    // publishing the netlist that the ordinary downstream stages expect.
    Library verify;
    Library published;
    if (!copy_with_callees(published, library, top)) {
      throw std::runtime_error("cannot copy backward publication");
    }
    for (unsigned index = 0; index < installed.size(); ++index) {
      if (!install(published, installed[index], cells, installed[index].transaction)) {
        throw std::runtime_error("backward publication has stale bindings");
      }
    }
    prepare(verify, published);
    if (keeps_trees) {
      fast::copy_tree_plan(*kept, verify, top);
      fast::copy_tree_plan(*kept, published, top);
    }
    const auto check = timer.measure(*root(verify, top));
    if (check != incumbent) {
      throw std::runtime_error(std::format(
          "published backward mapping differs from timed candidate: WNS {}/{} TNS {}/{} area {}/{} endpoints {}/{} equal {} loads {}/{} equal {} electrical {}/{} coverage {}/{}",
          check.worst, incumbent.worst, check.total, incumbent.total, check.area, incumbent.area, check.endpoints.size(), incumbent.endpoints.size(),
          check.endpoints == incumbent.endpoints, check.loads.size(), incumbent.loads.size(), check.loads == incumbent.loads, check.electrical,
          incumbent.electrical, check.unsupported, incumbent.unsupported));
    }
    if (stats.commits && !options.cache_directory.empty()) {
      published_timing = Replay_timing::capture(timer, check);
    }
    if (journal) {
      entry.regions = Replay_timing::region_slack(timer);  // the published graph
    }
    if (options.measure_clocks && (check.worst < 0 || !inputs.setup_periods.empty())) {
      stats.clocks = timer.clock_reach();
    }
    for (const auto gid : library.all_gids()) {
      library.delete_graphio(library.find_io(gid));
    }
    if (!copy_with_callees(library, published, top)) {
      throw std::runtime_error("cannot publish backward mapping");
    }
  }
  if (!kept && keeps_trees) {
    fast::copy_tree_plan(seed, library, top);
  }
  if (!kept && options.measure_clocks && (incumbent.worst < 0 || !inputs.setup_periods.empty())) {
    timer.measure(*root(*current, top));
    stats.clocks = timer.clock_reach();
  }
  std::map<std::string, uint64_t, std::less<>> history;  // module -> a digest of the edits in it so far
  std::vector<Finished::Names> linked;                   // the modules of each group that edits across colors link
  for (const auto& edit : installed) {
    stats.edited.insert(edit.module);
    // An edit can read a cell that an earlier one built.
    auto& own = history[edit.module];
    own = hash_util::fnv1a64(std::format("{:x} {}", own, describe(edit, cells, false)));
    if (edit.cross) {
      const auto& x = *edit.cross;
      ++stats.crossed;
      stats.boundary.ports += x.ports;
      stats.read_only += !x.writes_source;
      const auto digest = hash_util::fnv1a64(std::format("{:x} {:x}", own, history[x.source]));
      history[x.source] = digest;
      Finished::Names touched(x.wrappers.begin(), x.wrappers.end());
      touched.insert({edit.module, x.source});
      auto changed = touched;
      changed.insert(x.parent);  // its wires alone, if it is none of the others
      for (const auto& module : changed) {
        auto& all = stats.crossing[module].first;
        all = hash_util::fnv1a64(std::format("{:x} {:x}", all, digest));
      }
      std::erase_if(linked, [&](auto& group) {
        const bool meets = std::ranges::any_of(group, [&](const auto& module) { return touched.contains(module); });
        if (meets) {
          touched.merge(group);
        }
        return meets;
      });
      linked.push_back(std::move(touched));
    }
  }
  for (size_t i = 0; i < linked.size(); ++i) {
    for (const auto& module : linked[i]) {
      stats.crossing[module].second = i + 1;
    }
  }
  if (stats.commits && !cells_only) {
    cache.save(cells, installed, published_timing, stats);
  }
  if (journal && (!options.accepts || options.accepts(incumbent.worst))) {
    // A color that stayed closed keeps the slack that its last search left, so that small losses do not add up over the runs.
    for (auto& [name, slack] : entry.regions) {
      if (const auto before = previous.regions.find(name); scoped && !open.contains(name) && before != previous.regions.end()) {
        slack = std::max(slack, before->second);
      }
    }
    cache.save_regions(entry.regions);
  }
  stats.exhausted |= work.exhausted || cells_cut;
  stats.work = work.consumed;
  stats.after = incumbent.worst;
  stats.tns_after = incumbent.total;
  stats.area_after = incumbent.area;
  const auto audit = [](const Score& s) {
    const auto ps = [](float value) { return std::isfinite(value) ? std::format("{}", value) : std::string("null"); };
    float hold = inf;
    size_t timed = 0;
    for (const auto& [name, e] : s.endpoints) {
      timed += std::isfinite(e.setup);
      if (std::isfinite(e.hold)) {
        hold = std::min(hold, e.hold);
      }
    }
    return std::format(R"({{"wns_ps":{},"tns_ps":{},"hold_wns_ps":{},"cell_area":{},"wire_cap_ff":{},"timed_endpoints":{},"endpoints":{},)"
                       R"("virtual_trees":{},"virtual_buffers":{},"virtual_area":{},"electrical_excess":{},)"
                       R"("loop_cuts":{},"unresolved":{},"unsupported":{},"unclocked":{},"electrical_violations":{},"fanout_over":{}}})",
                       ps(s.worst), ps(s.total), ps(hold), s.area, s.wire_cap_ff, timed, s.endpoints.size(), s.trees, s.buffer_count, s.buffer_area,
                       s.electrical, s.cuts, s.unresolved, s.unsupported, s.unclocked, s.violations, s.over);
  };
  const auto& cross = stats.boundary;
  const auto boundary = std::format(
      R"({{"edges":{},"ineligible":{},"limited":{},"repeated":{},"nested":{},"packed":{},"ports":{},"search_wire_delta_ff":{},"wiring":{},"cut":{},"unbound":{},"untimed":{},"plans":{},"invalid":{},"timed":{}}})",
      cross.edges, cross.ineligible, cross.limited, cross.repeated, cross.nested, cross.packed, cross.ports, cross.search_wire_delta_ff, cross.wiring,
      cross.cut, cross.unbound, cross.untimed, cross.plans, cross.invalid, cross.timed);
  stats.report_json = std::format(
      R"({{"schema_version":1,"baseline":{},"cover_calls":{},"seed":{},"selected":{},"windows":{},"trials":{},"calls":{},"work":{},"tie_work":{},"exhausted":{},)"
      R"("boundary":{},"cross_windows":{},"crossed":{},"read_only_sources":{},"commits":{},"splits":{},"upstream":{},"paired":{},"tied":{},"rejected":{},"invalid":{},"anchors":{},"journaled":{},)"
      R"("call_limit":{},"budget_reason":"{}",)"
      R"("matched":{},"fallback":{},"reordered":{},"replayed":{},"skipped":{},"reverted":{},"retries":{},"stored":{},"open_colors":{},"colors":{},"reopened":{}}})",
      audit(options.covers        ? options.covers->base
            : options.first_cover ? *options.first_cover
                                  : timer.initial),
      cover_calls, audit(timer.initial), audit(incumbent), stats.windows, stats.trials, stats.calls, stats.work, stats.tie_work, stats.exhausted, boundary,
      stats.cross_windows, stats.crossed, stats.read_only, stats.commits, stats.splits, stats.upstream, stats.paired, stats.tied, stats.rejected, stats.invalid,
      stats.anchors, stats.journaled, stats.call_limit, stats.budget_reason, stats.matched, stats.fallback, stats.reordered, stats.replayed, stats.skipped,
      stats.reverted, stats.retries, stats.stored, stats.open_colors, stats.colors, stats.reopened);
  if (!path_report.empty()) {
    stats.report_json.pop_back();
    stats.report_json += R"(,"path_schedule":)" + path_report + "}";
  }
  if (!inputs.setup_periods.empty()) {
    // The slacks above are against these clocks, not against the requested ones.
    std::string aims;
    for (const auto& [clock, period_ps] : inputs.setup_periods) {
      aims += std::format(R"({}"{}":{})", aims.empty() ? "" : ",", json_util::escape(clock), period_ps);
    }
    stats.report_json.pop_back();
    stats.report_json += std::format(R"(,"works_towards_ps":{{{}}}}})", aims);
  }
  if (cells_only) {
    unsigned compound = 0, reordered = 0;
    unsigned wide = 0;
    for (const auto& edit : installed) {
      wide += edit.request.variables > 3;
      compound += edit.plan.steps.size() == 2;
      reordered += edit.cone.size() == 1 && edit.plan.steps.size() == 1 && edit.cone.front().gate == edit.plan.steps.front().gate;
    }
    stats.report_json.pop_back();
    stats.report_json += std::format(
        R"(,"two_cell":{},"wide":{},"pin_swaps":{},"delay_before_ps":{},"delay_after_ps":{},"rounds":{},"stop":"{}","paths":{},"plans":{},"candidates":{},"merged_stages":{},"interrupted":{}}})",
        compound, wide, reordered, timer.initial.max_arrival, incumbent.max_arrival, stats.cell_rounds, stats.cell_stop, stats.paths, stats.path_plans,
        stats.path_candidates, stats.path_thinned, stats.path_interrupted);
  }
  if (options.clock_balance) {
    stats.report_json.pop_back();
    stats.report_json += std::format(R"(,"clock_balance_trials":{},"clock_balance_commits":{}}})", stats.balance_trials, stats.balance_commits);
  }
  if (options.clock_report) {
    stats.report_json.pop_back();
    // Physical optimization can remove a conflicting master after BSYN.
    // Preserve the reason even if the final clock audit no longer sees it.
    if (const auto& conflict = controls.model_conflict(); !conflict.empty()) {
      stats.report_json += std::format(R"(,"model_conflict":"{}")", json_util::escape(conflict));
    }
    stats.report_json += R"(,"clock_controls":)" + controls.json() + "}";
  }
  return stats;
}

namespace {
// The modules with the logic of the last run, except those that this run has edited since. None: there is no record.
std::optional<Finished::Modules> unchanged(const Finished& record, const Options& options) {
  auto same = options.replay == Replay::adaptive ? record.unchanged(options.mapped) : std::nullopt;
  if (same) {
    std::erase_if(*same, [&](const auto& module) { return options.edited.contains(module.first); });
  }
  return same;
}

Finished record_of(std::string_view top, const fast::Report_inputs& inputs, const Options& options) {
  const synth::Backsynth_seeds no_seeds;
  const Cache cache(options, top, no_seeds, inputs);
  return {cache.netlists(), cache.key(inputs), options.mapper_directory};
}
}  // namespace

Finished::Names restore_finished(Library& library, std::string_view top, const fast::Report_inputs& inputs, const Options& options) {
  const auto record = record_of(top, inputs, options);
  const auto same = unchanged(record, options);
  return same ? record.restore(library, *same) : Finished::Names{};
}

Finished::Carried carry_finished(Library& library, std::string_view top, const fast::Report_inputs& inputs, const tmap::Match_library& cells, Options& options,
                                 std::span<const std::vector<liberty::Dff_cell>> registers) {
  return options.replay == Replay::adaptive ? record_of(top, inputs, options).carry(library, options.mapped, cells, registers, inputs.threads) : Finished::Carried{};
}

Stats optimize_cells(Library& library, std::string_view top, const fast::Report_inputs& inputs, const tmap::Match_library& cells, const Options& requested) {
  const synth::Backsynth_seeds no_seeds;
  const auto record = record_of(top, inputs, requested);
  auto options = requested;
  options.mode = Mode::cells;
  std::optional<Stats> result;
  const auto last = unchanged(record, options);
  auto same = last.value_or(Finished::Modules{});
  std::erase_if(options.finished.modules, [&](const auto& name) { return !same.contains(name); });
  if (!options.finished.empty()) {
    result = optimize(library, top, inputs, cells, no_seeds, options);
    result->replayed = static_cast<unsigned>(options.finished.modules.size());
  }
  const auto copy_of = [&](Library& from) {
    auto copy = std::make_unique<Library>();
    if (!copy_with_callees(*copy, from, top)) {
      throw std::runtime_error("cannot copy the netlist of the cell rounds");
    }
    return copy;
  };
  if (!result && !same.empty()) {
    Stats measured;
    const auto prepared = [&](Library& from) {
      auto copy = copy_of(from);
      if (options.prepare_timing) {
        options.prepare_timing(*copy);
      }
      return copy;
    };
    const auto before = prepared(library);
    Timer timer(*root(*before, top), inputs, cells, options, measured);
    std::unique_ptr<Library> trial;
    // An edit can add loads to a net that the finished netlists fill up to its limit, or a reader that needs a buffer at the
    // driver. The modules on such a net keep the netlist of this run.
    const auto broken_before = timer.broken_drivers();
    for (bool fits = false; !fits;) {
      options.finished = {};
      if (same.empty()) {
        break;
      }
      trial = copy_of(library);
      options.finished.modules = record.restore(*trial, same);
      const auto timed = prepared(*trial);
      timer.measure(*root(*timed, top));
      const auto& bound = timer.timing.bound();
      const auto left = same.size();
      const auto keep = [&](const hhds::Node_class& node) {
        if (!node.is_invalid()) {
          same.erase(std::string(node.get_graph()->get_name()));
        }
      };
      const auto broken = timer.new_fanout_violations(broken_before);
      for (const auto net : broken) {
        // The output of a memory belongs to no cell.
        const auto driver = bound.netlist->driver_of(net);
        const auto source = timer.fanout.sources.find(driver);
        keep(source == timer.fanout.sources.end() ? bound.cell_node[bound.netlist->cell_of(driver)] : source->second.pin.get_master_node());
        for (const auto sink : bound.netlist->sinks_of(net)) {
          keep(bound.cell_node[bound.netlist->cell_of(sink)]);
        }
      }
      fits = broken.empty();
      if (!fits && same.size() == left) {
        same.clear();  // the net goes through a module without a cell on it
      }
    }
    if (!options.finished.empty()) {
      auto done = optimize(*trial, top, inputs, cells, no_seeds, options);
      done.replayed = static_cast<unsigned>(options.finished.modules.size());
      // The restored cells were sized around the design of the last run. Where that does not pay, every color is open.
      const auto& start = timer.initial;
      auto terms = options;
      set_trade(terms, timer.timing.engine().constraints(), start, timer.timing.aimed());
      if (done.after >= start.worst || trade_pays(start.worst, start.total, start.area, done.after, done.tns_after, done.area_after, terms)) {
        for (const auto gid : library.all_gids()) {
          library.delete_graphio(library.find_io(gid));
        }
        if (!copy_with_callees(library, *trial, top)) {
          throw std::runtime_error("cannot publish the netlist of the cell rounds");
        }
        result = std::move(done);
      }
    }
  }
  if (!result) {
    options.finished = {};
    result = optimize(library, top, inputs, cells, no_seeds, options);
  }
  result->recorded = last.has_value();
  if ((!options.accepts || options.accepts(result->after)) && (result->commits || result->replayed < options.mapped.size())) {
    auto mapped = options.mapped;
    std::erase_if(mapped, [&](const auto& module) { return result->crossing.contains(module.first); });
    record.save(library, top, mapped);
  }
  return *std::move(result);
}
}  // namespace livehd::bsyn
