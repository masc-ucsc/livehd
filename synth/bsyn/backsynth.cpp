// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "backsynth.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <format>
#include <set>

#include "backcache.hpp"
#include "backcross.hpp"
#include "backedit.hpp"
#include "diag.hpp"
#include "graph_library_singleton.hpp"
#include "node_util.hpp"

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
  Batch lanes;
  Batch sharing;
  std::vector<Split> splits;
};

class Scheduler {
  Timer& timer;
  const synth::Backsynth_seeds& seeds;
  const std::vector<tmap::Paired_cell>& pairs;
  usyn::Budget& work;
  const fast::Bound_graph& b;
  const fast::Netlist& nl;
  fast::Engine& engine;
  const tmap::Match_library& cells;
  Requests out;
  std::map<std::pair<hhds::Gid, hhds::Nid>, std::vector<uint32_t>> occurrences;
  std::set<std::pair<std::string, std::string>> visited;

  uint32_t gate(uint32_t c) const { return timer.gate[nl.type_of(c)]; }
  bool eligible(uint32_t c) const {
    if (c == none || gate(c) == none || !b.target_editable(c) || b.cell_node[c].is_invalid() || b.cell_node[c].get_name().empty()
        || cells.gate(gate(c)).pins > tmap::kMaxGatePins) {
      return false;
    }
    const auto p = nl.pin(c, cells.cells().type(gate(c)).output);
    return p != none && nl.is_driver(p) && !engine.clock_network(p);
  }
  uint32_t output(uint32_t c) const { return nl.pin(c, cells.cells().type(gate(c)).output); }
  const std::vector<uint32_t>& same(uint32_t c) const {
    const auto key = b.cell_node[c].get_definition_index();
    return occurrences.at({key.gid, key.value});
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
  std::optional<Edit> window(std::span<const uint32_t> path, unsigned transition, unsigned group, bool pair = false, Cut* boundary = nullptr) {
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
    const auto target = std::min(0.f, engine.wns() + 1.f);
    r.deadline -= target;
    // Physical sources on the boundary are identified through their sink
    // connections. A port can have a driver in another definition.
    for (unsigned k = 0; k < (link || r.variables > tmap::kMaxLeaves ? r.variables : cut->values.size() - (pair ? 2 : 1)); ++k) {
      Value value{cut->values[k], -inf, 0, 0};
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
    r.speculate = slack < 0 && late - second > 1 && r.variables >= 3;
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
          candidate = std::move(*updated);
        }
        return;
      }
    }
  }

  void sharing(std::span<const uint32_t> path, unsigned t, unsigned group, unsigned disjoint_leaves = 0) {
    Cut boundary;
    auto edit = window(path, t, group, false, &boundary);
    if (!edit || (disjoint_leaves && edit->request.variables != disjoint_leaves)) {
      return;
    }
    ++timer.stats.windows;
    auto budget = work.slice(60000);
    auto& r = edit->request;
    auto choices = solve(r, cells, budget, engine.slack(output(path.back())) < 0 ? 6 : 2);
    work.absorb(budget);
    for (const auto& choice : choices) {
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
  void drive(uint32_t c, unsigned t, unsigned group, Batch& choices) {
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
      choices.push_back(std::move(*edit));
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
      if (!eligible(c) || cells.gate(gate(c)).pins != 1 || (type != none && gate(c) != type)
          || (!seeds.regions.empty() && !seeds.regions.contains(std::string(b.cell_node[c].get_graph()->get_name())))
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
      out.sharing.push_back(std::move(*edit));
    }
  }

  void joint(uint32_t root, unsigned t, unsigned group) {
    if (pairs.empty()) {
      return;
    }
    std::set<uint32_t> seen;
    const auto& type = cells.cells().type(gate(root));
    for (const auto& name : type.inputs) {
      auto p = nl.pin(root, name);
      if (p == none || nl.net_of(p) == none) {
        continue;
      }
      for (auto sink : nl.sinks_of(nl.net_of(p))) {
        auto c = nl.cell_of(sink);
        if (c == root || !eligible(c) || b.cell_context[c] != b.cell_context[root] || !seen.insert(c).second) {
          continue;
        }
        if (seen.size() > 16) {
          return;
        }
        auto edit = window(std::array{c, root}, t, group, true);
        if (!edit) {
          continue;
        }
        for (const auto& pair : pairs) {
          const auto& r = edit->request;
          auto bindings = bind_pair(pair, {r.truth, edit->companion}, r.variables, work);
          if (bindings.empty()) {
            continue;
          }
          for (const auto& binding : bindings) {
            if (!pair.lanes[binding.first].fits(nl.sinks_of(nl.net_of(output(root))).size())
                || !pair.lanes[1 - binding.first].fits(nl.sinks_of(nl.net_of(output(c))).size())) {
              continue;
            }
            edit->pair = pair;
            edit->binding = binding;
            edit->priority = engine.slack(output(root));
            out.sharing.push_back(*edit);
            break;
          }
        }
      }
    }
  }

  // Try both assignments to the original and clone. The one extra
  // upstream cell is considered only after the complete root trials.
  void splits(uint32_t root, uint32_t parent, unsigned t, unsigned group) {
    if (timer.options.mode == Mode::sharing || engine.slack(output(root)) >= 0) {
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
    if (timer.options.mode == Mode::upstream && parent != none && eligible(parent)) {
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
  Scheduler(Timer& tm, const synth::Backsynth_seeds& snapshots, const std::vector<tmap::Paired_cell>& masters, usyn::Budget& budget)
      : timer(tm), seeds(snapshots), pairs(masters), work(budget), b(tm.timing.bound()), nl(*b.netlist), engine(tm.timing.engine()), cells(tm.cells) {
    for (uint32_t c = 0; c < nl.cells(); ++c) {
      if (b.cell_node[c].is_invalid()) {
        continue;
      }
      const auto key = b.cell_node[c].get_definition_index();
      occurrences[{key.gid, key.value}].push_back(c);
    }
  }

  Requests run(double area) {
    auto endpoints = engine.endpoint_pins();
    std::stable_sort(endpoints.begin(), endpoints.end(), [&](auto a, auto d) { return engine.endpoint_setup_slack(a) < engine.endpoint_setup_slack(d); });
    lanes(endpoints);
    std::set<std::pair<uint32_t, uint32_t>> crossed;
    unsigned paths = 0;
    for (auto ep : endpoints) {
      if (!std::isfinite(engine.endpoint_setup_slack(ep))) {
        continue;
      }
      if (paths++ >= 12) {
        break;
      }
      uint32_t group = 0;
      static_cast<void>(engine.slack(ep, group));
      const auto trace = engine.worst_path(ep);
      std::vector<uint32_t> path;
      // Keep counting distinct boundary edges after the search credits
      // run out. These traces must not enqueue more requests.
      bool searching = work.available() && timer.stats.windows < 512;
      if (searching && paths == 1 && engine.endpoint_setup_slack(ep) < 0) {
        for (const auto& point : trace) {
          if (!nl.is_driver(point.pin)) {
            continue;
          }
          auto c = nl.cell_of(point.pin);
          if (!eligible(c) || (!seeds.regions.empty() && !seeds.regions.contains(std::string(b.cell_node[c].get_graph()->get_name())))) {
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
      for (const auto& point : trace) {
        if (!nl.is_driver(point.pin)) {
          continue;
        }
        auto c = nl.cell_of(point.pin);
        if (previous != none && b.cell_context[previous] != b.cell_context[c] && crossed.emplace(previous, c).second) {
          auto& counters = timer.stats.boundary;
          ++counters.edges;
          if (!eligible(previous) || !eligible(c)) {
            ++counters.ineligible;
          } else if (!searching || timer.stats.windows >= 512 || !work.spend()) {
            ++counters.limited;
          } else {
            const std::array edge{previous, c};
            sharing(edge, point.transition, group);
          }
        }
        previous = c;
        if (!searching) {
          continue;
        }
        if (!eligible(c)) {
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
        if (!seeds.regions.empty() && !seeds.regions.contains(module)) {
          continue;
        }
        if (!work.spend(1 + nl.sinks_of(nl.net_of(point.pin)).size()) || timer.stats.windows >= 512) {
          searching = false;
          continue;
        }
        splits(c, path.size() > 1 ? path[path.size() - 2] : none, point.transition, group);
        joint(c, point.transition, group);
        grouped(c, point.transition, group);
        for (size_t k = 1; k <= std::min<size_t>(path.size(), 5); ++k) {
          sharing(std::span(path).last(k), point.transition, group);
        }
      }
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
    out.sharing = std::move(first);
    std::stable_sort(out.splits.begin(), out.splits.end(), [](const auto& a, const auto& d) { return a.root.priority < d.root.priority; });
    // Journal only affected nets, at a fixed design-wide spacing. Rank
    // a bounded pool. A reused definition requires a full hierarchy trial.
    auto& stats = timer.stats;
    const auto limit = std::min<size_t>(out.splits.size(), 16);
    for (size_t i = 0; i < limit && stats.calls + 12 <= timer.options.calls; ++i) {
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
bool better(const Score& a, const Score& b) { return std::tuple{a.worst, a.total, -a.area} > std::tuple{b.worst, b.total, -b.area}; }
}  // namespace

Stats optimize(Library& library, std::string_view top, const fast::Report_inputs& inputs, const tmap::Match_library& cells, const synth::Backsynth_seeds& seeds,
               const Options& options) {
  Stats stats;
  if (options.calls < 2) {
    throw std::invalid_argument("backward synthesis needs at least two timing calls");
  }
  usyn::Budget work{options.work};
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
  // A replan that changes virtual buffer area needs a second timing
  // evaluation for global spacing. Explicit area controls use one call.
  const unsigned rebind_calls = inputs.virtual_data_limits && !options.placement ? 2 : 1;
  auto incumbent = timer.initial;
  stats.before = incumbent.worst;
  stats.tns_before = incumbent.total;
  stats.area_before = incumbent.area;
  std::vector<tmap::Paired_cell> pairs;
  if ((options.rounds || options.replay != Replay::off) && options.calls > 2) {
    auto timing = liberty::timing::parse(inputs.liberty_text);
    pairs = tmap::paired_cells(inputs.liberty_text, &timing, true);
    if (options.available) {
      std::erase_if(pairs, [&](const auto& p) { return !options.available(p); });
    }
  }
  Cache cache(options, top, seeds, inputs.liberty_text);
  unsigned revision = 0;
  if (options.replay != Replay::off) {
    const auto records = cache.load(cells, pairs);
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
      for (const auto& edit : records) {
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
        auto scratch = std::make_unique<Library>();
        if (!copy_with_callees(*scratch, *current, top)) {
          throw std::runtime_error("cannot copy backward replay");
        }
        if (!install(*scratch, edit, cells, edit.transaction, at->second.get(), source)) {
          skip_boundary();
          continue;
        }
        installed.push_back(edit);
        live.insert(edit.transaction);
        revision = edit.transaction + 1;
        kept = std::move(scratch);
        current = kept.get();
      }
      stats.skipped = static_cast<unsigned>(records.size() - installed.size());
      if (!kept) {
        return false;
      }
      // Reserve a fresh rebind (or seed restoration) and publication.
      if (stats.calls + 3 * rebind_calls > options.calls) {
        stats.exhausted = true;
        return false;
      }
      const auto replay = timer.measure(*root(*kept, top));
      const bool stretch = !options.strict && replay.area > timer.initial.area + 1e-6;
      if (stretch && stats.calls + 3 * rebind_calls > options.calls) {
        stats.exhausted = true;
        return false;
      }
      // Seed and incumbent are identical on replay. Their stretched control
      // is exactly the same experiment, including the geometry.
      const auto& control = stretch ? timer.measure(*root(seed, top), replay.area) : timer.initial;
      if (!accept(timer.initial, timer.initial, replay, control, control, options)) {
        return false;
      }
      incumbent = timer.measure(*root(*kept, top));
      return incumbent == replay;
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
      stats.replayed = static_cast<unsigned>(installed.size());
    } else if (kept || stats.retries) {
      stats.reverted = true;
      installed.clear();
      kept.reset();
      current = &seed;
      revision = 0;
      if (stats.calls < options.calls) {
        incumbent = timer.measure(*root(seed, top));
      } else {
        incumbent = timer.initial;
        stats.exhausted = true;
      }
    }
  }
  const bool search = options.replay == Replay::off || options.replay == Replay::resume;
  for (unsigned round = 0; search && round < options.rounds && std::isfinite(incumbent.worst); ++round) {
    if (stats.calls + 3 * rebind_calls > options.calls || !work.available()) {
      stats.exhausted = true;
      break;
    }
    auto round_work = work.slice(usyn::unlimited_work, options.rounds - round);
    auto batch = Scheduler(timer, seeds, pairs, round_work).run(incumbent.area);
    work.absorb(round_work);
    // Check the first successful journal against a newly bound hierarchy
    // before relying on its ordering in this revision.
    if (auto check = std::ranges::find_if(batch.splits, [](const auto& split) { return split.rank.has_value(); }); check != batch.splits.end()) {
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
    Score best = incumbent;
    std::unique_ptr<Library> winner;
    Batch chosen;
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
      // A trial cannot win after losing the lexicographic comparison.
      // Still return its score for coupled upstream replication.
      if (!better(result, best)) {
        ++stats.rejected;
        return result;
      }
      const bool grew = result.area > incumbent.area + 1e-6 || result.area > timer.initial.area + 1e-6;
      // A failed necessary condition cannot be rescued by a spacing
      // control. Keep its timing for the coupled upstream request.
      if ((result.area > incumbent.area + 1e-6 && result.worst <= incumbent.worst + 0.0001f)
          || (result.area > timer.initial.area + 1e-6 && result.worst <= timer.initial.worst + 0.0001f) || result.total + 0.0001f < incumbent.total
          || result.over > incumbent.over || result.excess > incumbent.excess || result.cuts > incumbent.cuts || result.unresolved > incumbent.unresolved
          || result.unclocked > incumbent.unclocked || result.unsupported > incumbent.unsupported || (options.max_area > 0 && result.area > options.max_area)) {
        ++stats.rejected;
        return result;
      }
      // Ranking and guards need the engine's actual loads, but only an
      // installable result needs a named snapshot for the rebind check.
      timer.record_loads(result);
      std::optional<Score> seed_control, now_control;
      if (grew && !options.strict) {
        // The seed is the incumbent until the first commit. One full
        // measurement covers both references at this area and geometry.
        if (stats.calls + 2 * rebind_calls + (current == &seed ? 1 : 2) > options.calls) {
          stats.exhausted = true;
          return {};
        }
        seed_control = timer.measure(*root(seed, top), result.area, Timer::Loads::defer);
        if (current != &seed) {
          now_control = timer.measure(*root(*current, top), result.area, Timer::Loads::defer);
        }
      }
      const auto& original = seed_control ? *seed_control : timer.initial;
      const auto& previous = now_control ? *now_control : current == &seed ? original : incumbent;
      if (!accept(timer.initial, incumbent, result, original, previous, options)) {
        ++stats.rejected;
      } else {
        best = result;
        winner = std::move(scratch);
        chosen = {edit};
        chosen.insert(chosen.end(), others.begin(), others.end());
      }
      return result;
    };
    std::optional<Score> split_score;
    const Split* split = nullptr;
    size_t k = 0, j = 0;
    // Interleave late-function requests and reader splits. The upstream
    // allowance never displaces a root from the 24-root shortlist.
    for (unsigned n = 0; n < 24 && !stats.exhausted; ++n) {
      if (n == 0 && batch.lanes.size() > 1) {
        trial(batch.lanes.front(), std::span(batch.lanes).subspan(1));
      } else if (k < batch.sharing.size() && (n % 2 == 0 || j >= batch.splits.size())) {
        trial(batch.sharing[k++]);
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
      break;
    }
    auto check = timer.measure(*root(*winner, top));
    if (check != best) {
      throw std::runtime_error("backward trial changed on full rebind");
    }
    kept = std::move(winner);
    current = kept.get();
    if (chosen.front().cross) {
      const auto& x = *chosen.front().cross;
      stats.boundary.search_wire_delta_ff += check.wire_cap_ff - incumbent.wire_cap_ff;
      diag::info("pass.tmap", "backward-boundary", "time")
          .msg("{} {} to {} {} ports {} WNS {:+.4f} ps wire {:+.4f} fF", x.source, chosen.front().cone.front().name, chosen.front().module,
               chosen.front().cone.back().name, x.ports, check.worst - incumbent.worst, check.wire_cap_ff - incumbent.wire_cap_ff)
          .emit();
    }
    incumbent = std::move(check);
    for (auto& edit : chosen) {
      edit.transaction = revision++;
      ++stats.commits;
      stats.splits += !edit.move.empty();
      stats.upstream += edit.upstream;
      stats.paired += edit.pair.has_value();
      installed.push_back(std::move(edit));
    }
  }
  if (kept) {
    // Replay edits on the original, pre-SRAM representation. Macro
    // generation consumes memory bodies, so verify a separate copy before
    // publishing the netlist that the ordinary downstream stages expect.
    Library published, verify;
    if (!copy_with_callees(published, library, top)) {
      throw std::runtime_error("cannot copy backward publication");
    }
    for (unsigned index = 0; index < installed.size(); ++index) {
      if (!install(published, installed[index], cells, installed[index].transaction)) {
        throw std::runtime_error("backward publication has stale bindings");
      }
    }
    prepare(verify, published);
    const auto check = timer.measure(*root(verify, top));
    if (check != incumbent) {
      throw std::runtime_error(std::format(
          "published backward mapping differs from timed candidate: WNS {}/{} TNS {}/{} area {}/{} endpoints {}/{} equal {} loads {}/{} equal {} electrical {}/{} coverage {}/{}",
          check.worst, incumbent.worst, check.total, incumbent.total, check.area, incumbent.area, check.endpoints.size(), incumbent.endpoints.size(),
          check.endpoints == incumbent.endpoints, check.loads.size(), incumbent.loads.size(), check.loads == incumbent.loads, check.electrical,
          incumbent.electrical, check.unsupported, incumbent.unsupported));
    }
    for (const auto gid : library.all_gids()) {
      library.delete_graphio(library.find_io(gid));
    }
    if (!copy_with_callees(library, published, top)) {
      throw std::runtime_error("cannot publish backward mapping");
    }
  }
  for (const auto& edit : installed) {
    if (edit.cross) {
      ++stats.crossed;
      stats.boundary.ports += edit.cross->ports;
      stats.read_only += !edit.cross->writes_source;
    }
  }
  if (stats.commits) {
    cache.save(cells, installed, stats);
  }
  stats.exhausted |= work.exhausted;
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
      R"({{"schema_version":1,"seed":{},"selected":{},"windows":{},"trials":{},"calls":{},"work":{},"exhausted":{},)"
      R"("boundary":{},"cross_windows":{},"crossed":{},"read_only_sources":{},"commits":{},"splits":{},"upstream":{},"paired":{},"rejected":{},"invalid":{},"anchors":{},"journaled":{},)"
      R"("matched":{},"fallback":{},"replayed":{},"skipped":{},"reverted":{},"retries":{},"stored":{}}})",
      audit(timer.initial), audit(incumbent), stats.windows, stats.trials, stats.calls, stats.work, stats.exhausted, boundary, stats.cross_windows,
      stats.crossed, stats.read_only, stats.commits, stats.splits, stats.upstream, stats.paired, stats.rejected, stats.invalid, stats.anchors, stats.journaled,
      stats.matched, stats.fallback, stats.replayed, stats.skipped, stats.reverted, stats.retries, stats.stored);
  return stats;
}
}  // namespace livehd::bsyn
