// This file is distributed under the BSD 3-Clause License. See LICENSE for
// details.
#include "design_fanout.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <deque>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attr_carry.hpp"
#include "bus_bits.hpp"
#include "cell.hpp"
#include "cell_netlist.hpp"
#include "hhds/attrs/name.hpp"
#include "io_decls.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"
#include "pass/timing/tree_plan.hpp"
#include "pass/timing/virtual_tree.hpp"
#include "synth_policy.hpp"
#include "tree_stages.hpp"
#include "tree_widths.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
namespace gu = livehd::graph_util;

constexpr uint32_t kNone = fast::no_index;
// The delay model of the trees inside a region (pass/synth/fanout_trees.cpp): a
// cell's delay is a line over its load, a load counts kSlew times for the
// slower edge it leaves its readers, and a buffer must gain kMinGain of its own
// unloaded delay.
constexpr float kSlew = 1.5F;
constexpr float kMinGain = 0.5F;
// A planned tree is built as planned when its net is within this fraction of
// the longest clock period of failing or of the worst passing path. Outside
// that band use the fewest cells under the cap.
constexpr float kRelaxed = 0.2F;

// The wire between a driver and a buffer put in front of all its loads: a net
// of one sink, priced at the share of one sink in the present net. The loads
// keep their own wire behind the buffer.
float branch_wire(const fast::Netlist &nl, const fast::Engine &engine,
                  uint32_t net, size_t corner) {
  const auto &caps = engine.wire().net_cap_ff;
  const auto at = net * engine.corners() + corner;
  const auto sinks = nl.sinks_of(net).size();
  return at < caps.size() && sinks ? caps[at] / static_cast<float>(sinks) : 0.f;
}

// Even a single port can cost more to drive directly than through a buffer.
// Price the source into each buffer input and propagate its transition into the
// buffer. Include launch arcs for exposed register Qs.
uint32_t load_shield(const fast::Netlist &nl, const fast::Engine &engine,
                     const Match_library &cells, uint32_t driver,
                     uint32_t buffer, float least_gain) {
  const auto &types = nl.types();
  const auto c = nl.cell_of(driver);
  const auto net = nl.net_of(driver);
  const float load = engine.net_load_ff(net, 0);
  if (types.corners() != 1 || !cells.timed() ||
      load <= cells.reference_load_ff()) {
    return kNone;
  }
  const auto delay = [&](float cap, const Gate *stage) {
    float worst = 0;
    for (const auto &arc :
         types.arcs_into(nl.type_of(c), nl.local_of(driver))) {
      if (arc.kind != fast::Arc_kind::combinational &&
          arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      const auto pin = nl.pin(c, arc.from);
      const auto slew =
          std::max(engine.slew(pin, 0, 0), engine.slew(pin, 0, 1));
      const fast::Query q{
          std::isfinite(slew) ? slew : cells.reference_slew_ps(), cap};
      for (unsigned t = 0; t < 2; ++t) {
        const auto d = types.table(arc, 0, 0, t), s = types.table(arc, 0, 1, t);
        if (d == kNone || s == kNone) {
          continue;
        }
        worst = std::max(
            worst, types.lookup(d, q) +
                       (stage ? stage->loaded_delay(0, types.lookup(s, q), load)
                              : 0.f));
      }
    }
    return worst;
  };
  auto best = kNone;
  const auto direct = delay(load, nullptr);
  float fastest = direct;
  const float wire = branch_wire(nl, engine, net, 0);
  for (auto id : cells.sizes(buffer)) {
    const auto &stage = cells.gate(id);
    if (stage.cap[0] + wire >= load || stage.arcs[0].delay.empty() ||
        (stage.max_fanout && nl.sinks_of(net).size() > *stage.max_fanout)) {
      continue;
    }
    const auto buffered = delay(stage.cap[0] + wire, &stage);
    if (buffered < fastest && direct - buffered > least_gain) {
      best = id;
      fastest = buffered;
    }
  }
  return best;
}

struct Split_shield {
  uint32_t cell = kNone;
  std::vector<uint32_t> direct; // the loads that stay on the driver, empty when
                                // the buffer takes them all
  float gain = 0;               // ps the worst load of the net gains
};

// As load_shield, but a load with enough slack to pay for the buffer can move
// alone. The urgent loads then stay on the driver, lose the moved load and wait
// for no buffer. `direct` tells whether a load can be left on the driver.
template <typename Direct>
Split_shield split_shield(const fast::Netlist &nl, const fast::Engine &engine,
                          const Match_library &cells, uint32_t driver,
                          uint32_t buffer, float least_gain,
                          const Direct &direct) {
  const auto &types = nl.types();
  const auto cell = nl.cell_of(driver);
  const auto net = nl.net_of(driver);
  const auto all = nl.sinks_of(net);
  Split_shield best{load_shield(nl, engine, cells, driver, buffer, least_gain),
                    {}};
  if (types.corners() != 1 || !cells.timed()) {
    return best;
  }
  std::vector<uint32_t> loads(all.begin(), all.end());
  std::ranges::stable_sort(loads, {},
                           [&](uint32_t pin) { return engine.slack(pin); });
  const float total = engine.net_load_ff(net, 0);
  const float wire = branch_wire(nl, engine, net, 0);
  // The largest delay and transition at the driver under a load.
  const auto drive = [&](float cap) {
    std::pair<float, float> worst{0, 0};
    for (const auto &arc :
         types.arcs_into(nl.type_of(cell), nl.local_of(driver))) {
      if (arc.kind != fast::Arc_kind::combinational &&
          arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      const auto pin = nl.pin(cell, arc.from);
      const auto slew =
          std::max(engine.slew(pin, 0, 0), engine.slew(pin, 0, 1));
      const fast::Query q{
          std::isfinite(slew) ? slew : cells.reference_slew_ps(), cap};
      for (unsigned t = 0; t < 2; ++t) {
        const auto d = types.table(arc, 0, 0, t), s = types.table(arc, 0, 1, t);
        if (d != kNone && s != kNone) {
          worst = {std::max(worst.first, types.lookup(d, q)),
                   std::max(worst.second, types.lookup(s, q))};
        }
      }
    }
    return worst;
  };
  const float before = drive(total).first;
  const float urgent = engine.slack(loads.front());
  // What the worst load of the net gains from the isolation of all of them.
  float gain = 0;
  if (best.cell != kNone) {
    const auto &stage = cells.gate(best.cell);
    const auto [delay, slew] = drive(stage.cap[0] + wire);
    gain = std::max(0.f, before - delay - stage.loaded_delay(0, slew, total));
  }
  float kept = 0;
  for (size_t count = 1; count < loads.size(); ++count) {
    const auto pin = loads[count - 1];
    if (!direct(pin)) {
      break; // nothing can move without it
    }
    const auto type = nl.type_of(nl.cell_of(pin));
    kept += std::max(types.pin_cap(type, nl.local_of(pin), 0, 0),
                     types.pin_cap(type, nl.local_of(pin), 0, 1)) +
            wire;
    const float moved = total - kept;
    for (auto id : cells.sizes(buffer)) {
      const auto &stage = cells.gate(id);
      if (stage.cap[0] + wire >= moved || stage.arcs[0].delay.empty() ||
          (stage.max_fanout && loads.size() - count > *stage.max_fanout)) {
        continue;
      }
      const auto [delay, slew] = drive(kept + stage.cap[0] + wire);
      const float later = delay + stage.loaded_delay(0, slew, moved) - before;
      // The worst load of the net afterwards, on either side of the buffer.
      const float after =
          std::min(urgent + before - delay, engine.slack(loads[count]) - later);
      if (after - urgent > gain + least_gain) {
        gain = after - urgent;
        best.cell = id;
        best.direct.assign(loads.begin(),
                           loads.begin() + static_cast<std::ptrdiff_t>(count));
      }
    }
  }
  best.gain = gain;
  return best;
}

// The smallest buffer that brings a driver over a transition or capacitance
// limit back within it, and stays within the limits itself. When none does, the
// one that leaves the least excess. kNone when no buffer helps.
uint32_t limit_shield(const fast::Netlist &nl, const fast::Engine &engine,
                      const Match_library &cells, uint32_t driver,
                      uint32_t buffer) {
  constexpr float inf = std::numeric_limits<float>::infinity();
  const auto &types = nl.types();
  const auto cell = nl.cell_of(driver);
  const auto net = nl.net_of(driver);
  // The largest ratio of a value to its limit at an output of `type` that
  // drives `load`, and its slower transition.
  const auto drive = [&](uint32_t type, uint32_t out, size_t corner, float load,
                         const auto &input_slew, float receiver_limit) {
    float slew = 0;
    for (const auto &arc : types.arcs_into(type, out)) {
      if (arc.kind != fast::Arc_kind::combinational &&
          arc.kind != fast::Arc_kind::launch) {
        continue;
      }
      const auto from = input_slew(arc.from);
      for (unsigned t = 0; t < 2; ++t) {
        if (const auto table = types.table(arc, corner, 1, t); table != kNone) {
          slew = std::max(slew,
                          types.lookup(table, {std::isfinite(from)
                                                   ? from
                                                   : cells.reference_slew_ps(),
                                               load}));
        }
      }
    }
    const auto over = [](float value, float limit) {
      return limit > 0 && limit != inf ? value / limit : 0.f;
    };
    const auto limit =
        std::min(types.max_transition(type, out, corner), receiver_limit);
    return std::pair{
        std::max(over(slew, limit),
                 over(load, types.max_capacitance(type, out, corner))),
        slew};
  };
  const auto worst = [&](uint32_t gate) {
    const auto stage =
        gate == kNone ? kNone : types.find(cells.gate(gate).name);
    if (gate != kNone && stage == kNone) {
      return inf;
    }
    float ratio = 0;
    for (size_t corner = 0; corner < types.corners(); ++corner) {
      const float load = engine.net_load_ff(net, corner);
      float receivers = inf;
      for (const auto sink : nl.sinks_of(net)) {
        if (const auto limit = types.max_transition(
                nl.type_of(nl.cell_of(sink)), nl.local_of(sink), corner);
            limit > 0) {
          receivers = std::min(receivers, limit);
        }
      }
      const auto at_driver = [&](uint32_t from) {
        return std::max(engine.slew(nl.pin(cell, from), corner, 0),
                        engine.slew(nl.pin(cell, from), corner, 1));
      };
      if (gate == kNone) {
        ratio = std::max(ratio, drive(nl.type_of(cell), nl.local_of(driver),
                                      corner, load, at_driver, receivers)
                                    .first);
        continue;
      }
      const auto [front, slew] =
          drive(nl.type_of(cell), nl.local_of(driver), corner,
                cells.gate(gate).cap[0] + branch_wire(nl, engine, net, corner),
                at_driver, inf);
      const auto out = types.type(stage).pin_count;
      ratio = std::max(ratio, front);
      for (uint32_t local = 0; local < out; ++local) {
        if (!types.arcs_into(stage, local).empty()) {
          ratio = std::max(ratio, drive(
                                      stage, local, corner, load,
                                      [&](uint32_t) { return slew; }, receivers)
                                      .first);
        }
      }
    }
    return ratio;
  };
  std::vector<uint32_t> sizes;
  for (const auto id : cells.sizes(buffer)) {
    if (!cells.gate(id).max_fanout ||
        nl.sinks_of(net).size() <= *cells.gate(id).max_fanout) {
      sizes.push_back(id);
    }
  }
  std::ranges::stable_sort(sizes, {},
                           [&](uint32_t id) { return cells.gate(id).area; });
  auto best = kNone;
  auto least = worst(kNone);
  for (const auto id : sizes) {
    if (const auto ratio = worst(id); ratio < least) {
      best = id;
      least = ratio;
      if (ratio <= 1) {
        break;
      }
    }
  }
  return best;
}

using Key = std::pair<hhds::Gid, uint64_t>; // a definition pin

Key key_of(const hhds::Pin_class &pin) {
  const auto index = pin.get_definition_index();
  return {index.gid, static_cast<uint64_t>(index.value)};
}

// A shared bank can have more loads behind one clock port than a parent buffer
// is allowed to drive. A tree inside the bank would also change the occurrences
// on the ideal clock. Give only the calls that need a different clock
// distribution their own definition, sharing identical variants.
bool separate_clock_inputs(
    hhds::GraphLibrary &library, const fast::Bound_graph &bound,
    const std::vector<uint8_t> &roles, const std::vector<bool> &primary,
    const Design_fanout_options &options,
    const std::deque<std::vector<hhds::Hier_attr_step>> &paths,
    const std::vector<uint32_t> &parent, std::set<Key> &ideal_keys,
    bool rebound) {
  if (paths.size() <= 1 ||
      (options.clock_max == 0) == (options.icg_fanout == 0)) {
    return false; // No shared boundary between ideal and realized clocks.
  }
  const auto &nl = *bound.netlist;
  const auto walk = [&](uint32_t net, auto visit) {
    for (const auto sink : nl.sinks_of(net)) {
      const auto cell = nl.cell_of(sink);
      auto ctx = bound.cell_context[cell];
      if (!ctx || bound.cell_node[cell].is_invalid()) {
        continue;
      }
      auto pin =
          gu::find_sink_pin(bound.cell_node[cell], nl.pin_type(sink).name);
      while (ctx != kNone && ctx && !pin.is_invalid()) {
        const auto from = pin.get_driver_pin();
        if (from.is_invalid() || from.is_const() || !visit(key_of(from), ctx) ||
            !gu::is_graph_input_pin(from)) {
          break;
        }
        const auto &site = paths[ctx].back();
        const auto inst = library.get_graph(site.site_gid)
                              ->get_node(hhds::Class_index{site.site_value});
        pin = gu::find_sink_pin(inst, gu::pin_name_of(from));
        ctx = parent[ctx];
      }
    }
  };
  // A definition pin that carries an ideal clock in any occurrence must stay
  // direct. Its caller can usually buffer the other occurrences, without
  // changing the shared definition.
  const bool ideal_primary = !options.clock_max;
  std::set<std::pair<Key, uint32_t>> climbed;
  for (uint32_t net = 0; net < nl.nets(); ++net) {
    if ((roles[net] & attrs::signal_clock) && primary[net] == ideal_primary) {
      walk(net, [&](Key key, uint32_t ctx) {
        ideal_keys.insert(key);
        return climbed.emplace(key, ctx).second;
      });
    }
  }
  if (rebound || ideal_keys.empty()) {
    return false;
  }
  // Count the loads through every wrapper, including wrappers with no cells of
  // their own. Process children first. A shared wrapper needs a copy only when
  // its child bindings differ.
  using Variant = std::pair<std::set<uint64_t>, std::map<hhds::Nid, hhds::Gid>>;
  std::map<std::pair<size_t, uint32_t>, Variant, std::greater<>> pending;
  const auto cap = ideal_primary ? options.icg_fanout : options.clock_max;
  for (uint32_t net = 0; net < nl.nets(); ++net) {
    if (!(roles[net] & attrs::signal_clock) || primary[net] == ideal_primary ||
        nl.sinks_of(net).size() <= cap) {
      continue;
    }
    std::map<std::pair<Key, uint32_t>, size_t> loads;
    walk(net, [&](Key key, uint32_t ctx) {
      if (ideal_keys.contains(key) &&
          ++loads[{key, ctx}] == static_cast<size_t>(cap) + 1) {
        pending[{paths[ctx].size(), ctx}].first.insert(key.second);
      }
      return true;
    });
  }
  if (pending.empty()) {
    return false;
  }
  std::map<hhds::Gid, std::map<Variant, hhds::Gid>> variants;
  while (!pending.empty()) {
    auto next = pending.extract(pending.begin());
    const auto ctx = next.key().second;
    auto &variant = next.mapped();
    auto graph = library.get_graph(bound.root);
    if (ctx) {
      const auto &site = paths[ctx].back();
      graph = library.get_graph(site.site_gid)
                  ->get_node(hhds::Class_index{site.site_value})
                  .get_subnode_graph();
      auto &copies = variants[graph->get_gid()];
      const auto [it, fresh] = copies.try_emplace(variant);
      if (fresh) {
        unsigned suffix = copies.size();
        auto name = std::format("{}__clock_{}", graph->get_name(), suffix);
        while (library.find_io(name)) {
          name = std::format("{}__clock_{}", graph->get_name(), ++suffix);
        }
        const auto io = library.create_io(name);
        gu::copy_io_decls(*graph->get_io(), *io);
        auto copy = io->create_graph();
        if (!library.replace_body_from(name, *graph)) {
          throw std::runtime_error(std::format(
              "cannot specialize clock inputs of {}", graph->get_name()));
        }
        graph = std::move(copy);
        it->second = graph->get_gid();
      }
      const auto up = parent[ctx];
      pending[{paths[up].size(), up}].second[site.site_value] = it->second;
      if (!fresh) {
        continue;
      }
    }
    for (const auto &[id, child] : variant.second) {
      graph->get_node(hhds::Class_index{id})
          .set_subnode(library.find_io(child));
    }
  }
  return true;
}

// The loads behind one entry of a region, in the order the binding lists them.
struct Entry {
  hhds::Pin_class root;
  std::vector<hhds::Pin_class> sinks;
  bool packed = false;
  bool flat = false; // same graph as the source, separate receiving color
  uint32_t cap = kNone;
  bool clock = false;    // a clock net: buffers only, no inverter pairs
  uint32_t cell = kNone; // the planned tree buffer of its most urgent net
  bool allow_pair = true;
  uint32_t pair = kNone; // planned inverter master for both levels
  float slack = std::numeric_limits<float>::infinity();
};

// A use of a driver pin in its own region, and the loads of the design it
// stands for: one for a cell next to the driver, the loads outside the region
// it carries for a port or wiring use.
struct Use {
  hhds::Pin_class sink;
  uint32_t weight = 1;
  uint32_t copy = 0; // of a split wiring node: the copy the use goes to (0: the
                     // node itself)
};
// A wiring node whose output is split over copies of it, each reading the same
// inputs and driving one group of its uses: `starts` are the first use of each
// group in the order of the output's edges.
struct Split {
  hhds::Node_class node;
  hhds::Pin_class out;
  std::vector<size_t> starts;
  std::vector<std::map<hhds::Port_id, hhds::Pin_class>>
      inputs; // of each copy, made once the binding is gone
};
// A bus pin read by more instances than the cap on some of its bits: each such
// bit is taken out (Get_mask), and each group of the pin's uses reads the bus
// with those bits from a buffer of its own (Set_mask). `starts` are the first
// use of each group in the order of the pin's edges.
struct Bit_split {
  hhds::Pin_class pin;
  std::map<int, uint32_t> caps;
  std::map<int, uint32_t>
      cells; // the buffer the timer planned for a bit, kNone for the usual one
  std::set<int> clocks;
  std::map<int, std::vector<size_t>>
      starts;    // each bit can have a different set of readers
  int width = 0; // of the bus, as the walk read it (a module port's pin carries
                 // no width of its own)
};
// Uses in edge order cut into groups of about even loads, each within `cap`
// where one use alone allows it.
std::vector<size_t> group_starts(const std::vector<uint64_t> &loads,
                                 uint64_t cap) {
  uint64_t sum = 0;
  for (const auto k : loads) {
    sum += k;
  }
  const auto groups = (sum + cap - 1) / cap;
  const auto aim = (sum + groups - 1) / groups;
  std::vector<size_t> starts{0};
  uint64_t load = 0;
  for (size_t u = 0; u < loads.size(); ++u) {
    if (load > 0 && load + loads[u] > aim) {
      starts.push_back(u);
      load = 0;
    }
    load += loads[u];
  }
  return starts;
}
// The wiring the binding follows bit by bit: a copy of it reads the same bits.
bool is_wiring(Ntype_op op) {
  return op == Ntype_op::Get_mask || op == Ntype_op::Set_mask ||
         op == Ntype_op::Concat || op == Ntype_op::And || op == Ntype_op::Or ||
         op == Ntype_op::SHL || op == Ntype_op::SRA || op == Ntype_op::Sext;
}
// A clock pin of a memory. The ports of a memory whose clocks read one net
// share one clock pin of its macro (cgen): one load, and the pins move together
// or the macro becomes a multiclock one.
bool memory_clock(const hhds::Pin_class &sink) {
  static const auto clock_off =
      Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin");
  return sink.get_port_id() % Ntype::Memory_port_stride == clock_off &&
         gu::type_op_of(sink.get_master_node()) == Ntype_op::Memory;
}
Key node_key(const hhds::Node_class &node) {
  const auto index = node.get_definition_index();
  return {index.gid, static_cast<uint64_t>(index.value)};
}
// The memory of `sink` when it is a clock pin of one whose clock pins all read
// one net.
std::optional<hhds::Node_class> one_clock_memory(const hhds::Pin_class &sink) {
  if (!memory_clock(sink)) {
    return std::nullopt;
  }
  const auto node = sink.get_master_node();
  const auto from = key_of(sink.get_driver_pin());
  for (const auto &pin : node.inp_sorted_pins()) {
    const auto driver = pin.get_driver_pin(); // a constant one reads the shared
                                              // clock too (cgen)
    if (memory_clock(pin) && !driver.is_invalid() && !driver.is_const() &&
        key_of(driver) != from) {
      return std::nullopt;
    }
  }
  return node;
}
struct Driver_tree {
  hhds::Pin_class root;
  std::vector<Use> uses;
  uint32_t cap = 0;
  uint64_t plan_loads = 0; // load of the occurrence that selected the cell,
                           // before merging per-use weights
  uint64_t budget = 0;   // the most loads the root may keep: the cap, less what
                         // the levels above it keep beside it
  uint32_t cell = kNone; // the planned tree buffer
  bool packed = false;
  bool clock = false;
  // A tree that the timer planned: the uses that stay on the root, how many it
  // has with the branches (0: as many as fit) and the levels.
  std::set<Key> direct = {};
  uint64_t planned = 0;
  uint32_t levels = 0;
  [[nodiscard]] uint64_t room() const {
    return planned ? std::min(planned, budget) : budget;
  }

  // All instances get the same branches. Even equal totals can put the heavy
  // loads on different ports. Charge each definition sink (and each copy of a
  // split wire) its largest load in any occurrence.
  void merge(const Driver_tree &other) {
    budget = std::min(budget, other.budget);
    clock |= other.clock;
    if (other.cap < cap ||
        (other.cap == cap && other.plan_loads > plan_loads)) {
      cap = other.cap;
      plan_loads = other.plan_loads;
      cell = other.cell;
      packed = other.packed;
      direct = other.direct;
      planned = other.planned;
      levels = other.levels;
    }
    const auto id = [](const Use &use) {
      return std::pair{key_of(use.sink), use.copy};
    };
    // The normal walk visits definition edges in the same order. Split wiring
    // can add uses in a later walk.
    std::map<std::pair<Key, uint32_t>, size_t> index;
    for (size_t i = 0; i < other.uses.size(); ++i) {
      const auto &use = other.uses[i];
      size_t pos = i;
      if (i >= uses.size() || id(uses[i]) != id(use)) {
        if (index.empty()) {
          for (size_t j = 0; j < uses.size(); ++j) {
            index.emplace(id(uses[j]), j);
          }
        }
        const auto [at, fresh] = index.try_emplace(id(use), uses.size());
        if (fresh) {
          uses.push_back(use);
          continue;
        }
        pos = at->second;
      }
      uses[pos].weight = std::max(uses[pos].weight, use.weight);
    }
  }
};

// The tree buffer (or, `inverting`, the tree inverter): the smallest one that
// drives a full stage of loads at near the best delay (the rule of
// synth::Cell_library::select_fanout_buffer), else the smallest one of an
// untimed library.
std::optional<uint32_t> tree_cell(const Match_library &cells,
                                  uint32_t max_fanout, bool inverting,
                                  bool clock = false) {
  const auto &types = cells.cells();
  const float load =
      cells.reference_load_ff() * 0.25F * static_cast<float>(max_fanout);
  float fastest = std::numeric_limits<float>::infinity();
  std::vector<std::pair<uint32_t, float>> timed;
  std::optional<uint32_t> smallest, choice;
  for (uint32_t id = 0; id < cells.size(); ++id) {
    if (inverting ? !types.is_inverter(id) : !types.tree_buffer(id, clock)) {
      continue;
    }
    if (!smallest || types.type(id).area < types.type(*smallest).area) {
      smallest = id;
    }
    const auto &gate = cells.gate(id);
    if (!cells.timed() || gate.arcs[0].delay.empty()) {
      continue;
    }
    if (const float delay =
            gate.loaded_delay(0, cells.reference_slew_ps(), load);
        std::isfinite(delay) && delay >= 0) {
      timed.emplace_back(id, delay);
      fastest = std::min(fastest, delay);
    }
  }
  for (const auto &[id, delay] : timed) {
    if (delay <= 1.2F * fastest &&
        (!choice || types.type(id).area < types.type(*choice).area)) {
      choice = id;
    }
  }
  return choice ? choice : smallest;
}
} // namespace

Color_fanout color_fanout(const fast::Bound_graph &bound,
                          const fast::Fanout_binding &binding, uint32_t net) {
  const auto &nl = *bound.netlist;
  const auto driver = nl.driver_of(net);
  const auto region = [&](uint32_t cell) {
    return Color_fanout::Region{bound.cell_context[cell],
                                bound.cell_color[cell]};
  };
  Color_fanout edge;
  edge.source = region(nl.cell_of(driver));
  for (auto sink : nl.sinks_of(net)) {
    const auto cell = nl.cell_of(sink);
    // A design output is a load, never another reading partition.
    if (bound.cell_node[cell].is_invalid() &&
        !nl.types().type(nl.type_of(cell)).memory) {
      ++edge.local;
    } else {
      edge.add(region(cell));
    }
  }
  if (const auto clocks = binding.memory_clocks.find(driver);
      clocks != binding.memory_clocks.end()) {
    for (const auto &pin : clocks->second) {
      edge.add({pin.context, pin.color});
    }
  }
  return edge;
}

std::vector<Color_fanout::Level> Color_fanout::plan(uint32_t cap) const {
  std::vector<Level> tree;
  if (cap < 2) {
    return tree;
  }
  const auto append = [&](Region region, size_t loads) {
    while (loads > cap) {
      const size_t drivers = 1 + (loads - 1) / cap;
      tree.push_back({region, drivers, loads});
      loads = drivers;
    }
    tree.push_back({region, 1, loads});
  };
  if (remote > 1) {
    append(owner(), remote);
  }
  append(source, root_loads());
  return tree;
}

bool Color_fanout::valid(uint32_t cap, const std::vector<Level> &tree) const {
  bool crossing = remote > 1;
  size_t remaining = crossing ? remote : local + remote;
  for (const auto &level : tree) {
    const auto expected = crossing && !broadcast ? destination : source;
    if (level.owner != expected || level.loads != remaining || !level.drivers ||
        level.drivers > remaining ||
        1 + (remaining - 1) / level.drivers > cap) {
      return false;
    }
    remaining = level.drivers;
    if (crossing && remaining == 1) {
      crossing = false;
      remaining += local;
      if (&level == &tree.back()) {
        return false;
      }
    }
  }
  return !crossing && !tree.empty() && remaining == 1;
}

std::vector<uint32_t> fanout_limits(const fast::Bound_graph &bound,
                                    uint32_t design_max) {
  const auto &netlist = *bound.netlist;
  std::vector<uint32_t> limits(netlist.nets(), design_max);
  std::map<const hhds::Graph *, uint32_t> by_region;
  for (uint32_t net = 0; net < netlist.nets(); ++net) {
    const auto driver = netlist.driver_of(net);
    if (driver == kNone) {
      continue;
    }
    const auto &node = bound.cell_node[netlist.cell_of(driver)];
    if (node.is_invalid()) {
      continue;
    }
    auto *graph = node.get_graph();
    auto [it, fresh] = by_region.try_emplace(graph, design_max);
    if (fresh) {
      if (auto a = graph->get_input_node().attr(attrs::synth_policy); a.has()) {
        const auto pin =
            synth_attr::get(synth_attr::read(a.get()), "fanout.max");
        if (!pin.empty()) {
          it->second =
              std::min(design_max, static_cast<uint32_t>(std::stoul(pin)));
        }
      }
    }
    limits[net] = it->second;
  }
  return limits;
}

bool has_dff_ports(const hhds::GraphIO &io, const liberty::Dff_cell &cell) {
  const auto input = [&](const std::string &name, hhds::Port_id port) {
    return io.has_input(name) && io.get_input_port_id(name) == port;
  };
  return io.get_input_pin_decls().size() ==
             2U + !cell.reset0_pin.empty() + !cell.reset1_pin.empty() &&
         io.get_output_pin_decls().size() == 1 && input(cell.d_pin, 1) &&
         input(cell.clk_pin, 2) && io.has_output(cell.q_pin) &&
         io.get_output_port_id(cell.q_pin) == 3 &&
         (cell.reset0_pin.empty() || input(cell.reset0_pin, 4)) &&
         (cell.reset1_pin.empty() || input(cell.reset1_pin, 5));
}

bool fixed_driver(
    const fast::Bound_graph &bound, const fast::Fanout_binding &binding,
    const std::vector<uint32_t> &gate_of, uint32_t driver,
    std::span<const std::vector<liberty::Dff_cell>> register_ladders) {
  const auto &nl = *bound.netlist;
  const auto cell = nl.cell_of(driver);
  const auto type = nl.type_of(cell);
  const auto &master = nl.types().type(type);
  if (!binding.sources.contains(driver)) {
    if (!master.sequential && gate_of[type] != kNone) {
      return false;
    }
    if (master.sequential && !register_ladders.empty() &&
        bound.target_editable(cell)) {
      const auto io = bound.cell_node[cell].get_subnode_io();
      for (const auto &ladder : register_ladders) {
        const auto current =
            std::ranges::find(ladder, master.name, &liberty::Dff_cell::name);
        if (!io || current == ladder.end() || !has_dff_ports(*io, *current)) {
          continue;
        }
        // A register already sized to the top rung keeps its direct loads
        // at publication. A single-strength register still needs isolation.
        for (const auto &other : ladder) {
          const auto id = nl.types().find(other.name);
          if (id != kNone && id != type && nl.types().type(id).sequential) {
            const auto decl = io->get_library()->find_io(other.name);
            if (!decl || has_dff_ports(*decl, other)) {
              return false;
            }
          }
        }
      }
    }
  }
  return true;
}

bool needs_tree_isolation(
    const fast::Bound_graph &bound, const fast::Fanout_binding &binding,
    const Match_library &cells, const std::vector<uint32_t> &gate_of,
    uint32_t driver, uint32_t load_net,
    std::span<const std::vector<liberty::Dff_cell>> register_ladders) {
  const auto &nl = *bound.netlist;
  // An unsizable driver cannot grow with its branches. Tree cells
  // can grow during electrical repair, including before the final entry
  // pass sees a shared receiver port for the first time.
  return fixed_driver(bound, binding, gate_of, driver, register_ladders) &&
         std::ranges::any_of(nl.sinks_of(load_net), [&](auto sink) {
           const auto gate = gate_of[nl.type_of(nl.cell_of(sink))];
           return gate != kNone && (cells.cells().is_identity(gate) ||
                                    cells.cells().is_inverter(gate));
         });
}

std::vector<uint32_t> gates_of(const fast::Cell_types &types,
                               const Match_library &cells) {
  std::vector<uint32_t> gates(types.types(), kNone);
  for (uint32_t gate = 0; gate < cells.size(); ++gate) {
    if (const auto type = types.find(cells.gate(gate).name); type != kNone) {
      gates[type] = gate;
    }
  }
  return gates;
}

// A preserved reset may land on either side of a polarity change during
// read-back. Unify only one-input identity and inverter stages, never the logic
// that consumes the control.
std::vector<uint8_t> fanout_roles(const fast::Bound_graph &bound,
                                  const fast::Fanout_binding &binding,
                                  const Match_library &cells,
                                  const std::vector<uint32_t> &gate_of,
                                  std::vector<bool> *primary_clock) {
  const auto &netlist = *bound.netlist;
  std::vector<uint8_t> roles(netlist.nets());
  std::vector<uint32_t> parent(netlist.nets());
  std::iota(parent.begin(), parent.end(), 0u);
  const auto root = [&](uint32_t n) {
    while (parent[n] != n) {
      parent[n] = parent[parent[n]];
      n = parent[n];
    }
    return n;
  };
  // Of each buffer or inverter cell: its input pin and its output net.
  std::vector<std::pair<uint32_t, uint32_t>> stage(netlist.cells(),
                                                   {kNone, kNone});
  for (uint32_t c = 0; c < netlist.cells(); ++c) {
    const auto gate = gate_of[netlist.type_of(c)];
    if (gate == kNone || (!cells.cells().is_identity(gate) &&
                          !cells.cells().is_inverter(gate))) {
      continue;
    }
    const auto &type = cells.cells().type(gate);
    const auto in = netlist.pin(c, type.inputs.front()),
               out = netlist.pin(c, type.output);
    if (in != kNone && out != kNone && netlist.net_of(in) != kNone &&
        netlist.net_of(out) != kNone) {
      parent[root(netlist.net_of(out))] = root(netlist.net_of(in));
      stage[c] = {in, netlist.net_of(out)};
    }
  }
  // A clock role from the binding seeds the downstream walk below instead of
  // the union: through the union it would reach a data net that feeds an
  // inverter in front of clock pins.
  std::vector<uint32_t> clock_seeds;
  for (const auto &[driver, role] : binding.roles) {
    if (const auto n = netlist.net_of(driver); n != kNone) {
      roles[root(n)] |= role & ~attrs::signal_clock;
      if (role & attrs::signal_clock) {
        clock_seeds.push_back(n);
      }
    }
  }
  for (uint32_t n = 0; n < roles.size(); ++n) {
    roles[n] = roles[root(n)];
  }
  // The structure marks clocks too: an ICG output, and a net with a clock pin
  // among its loads. An ICG that drives only buffers, and the inner stages of
  // its tree, have no clock pin of their own, so the role flows down buffers
  // and inverters. Up a stage only a net that feeds nothing else is a clock: a
  // data net that also feeds an inverter in front of latch enables keeps its
  // data cap.
  std::vector<uint8_t> clock(netlist.nets());
  std::vector<uint32_t> work;
  const auto mark = [&](uint32_t n) {
    if (!clock[n]) {
      clock[n] = 1;
      work.push_back(n);
    }
  };
  const auto clock_load = [&](uint32_t pin) {
    const auto &[in, out] = stage[netlist.cell_of(pin)];
    return netlist.pin_type(pin).clock || (in == pin && clock[out]);
  };
  for (uint32_t n = 0; n < roles.size(); ++n) {
    const auto driver = netlist.driver_of(n);
    if ((driver != kNone && netlist.types()
                                .type(netlist.type_of(netlist.cell_of(driver)))
                                .clock_gate) ||
        std::ranges::any_of(netlist.sinks_of(n), [&](auto pin) {
          return netlist.pin_type(pin).clock;
        })) {
      mark(n);
    }
  }
  std::ranges::for_each(clock_seeds, mark);
  while (!work.empty()) {
    const auto n = work.back();
    work.pop_back();
    roles[n] |= attrs::signal_clock;
    for (const auto pin : netlist.sinks_of(n)) {
      if (const auto &[in, out] = stage[netlist.cell_of(pin)]; in == pin) {
        mark(out);
      }
    }
    if (const auto driver = netlist.driver_of(n); driver != kNone) {
      const auto &[in, out] = stage[netlist.cell_of(driver)];
      if (out == n && !clock[netlist.net_of(in)] &&
          std::ranges::all_of(netlist.sinks_of(netlist.net_of(in)),
                              clock_load)) {
        mark(netlist.net_of(in));
      }
    }
  }
  if (primary_clock) {
    // The clock budget follows the primary through its entire buffer chain.
    // The union stops at a clock gate, whose output has the separate ICG
    // policy.
    primary_clock->assign(roles.size(), false);
    for (const auto &[driver, source] : binding.sources) {
      if (const auto n = netlist.net_of(driver);
          source.primary && n != kNone && clock[n]) {
        (*primary_clock)[root(n)] = true;
      }
    }
    for (uint32_t n = 0; n < roles.size(); ++n) {
      (*primary_clock)[n] = (*primary_clock)[root(n)];
    }
  }
  return roles;
}

// A primary input has no driving color. A multi-load WARE input still needs
// its one modeled entry, even below the cap. Leave mixed nets to the usual
// whole-design planner so an unrelated load cannot acquire an extra stage.
static bool ware_input(const fast::Bound_graph &bound, uint32_t net) {
  const auto &nl = *bound.netlist;
  const auto sinks = nl.sinks_of(net);
  return sinks.size() > 1 && std::ranges::all_of(sinks, [&](auto pin) {
           const auto &cell = bound.cell_node[nl.cell_of(pin)];
           return cell.is_valid() && cell.attr(attrs::ware_slot).has();
         });
}

fast::Report_inputs::Data_limits
virtual_data_limits(const fast::Bound_graph &bound,
                    const fast::Fanout_binding &binding,
                    const Match_library &cells, uint32_t data_max,
                    uint32_t reset_max, bool crossings) {
  const auto &types = bound.netlist->types();
  const auto gates = gates_of(types, cells);
  fast::Report_inputs::Data_limits result;
  const auto &nl = *bound.netlist;
  result.fanout_by_type.resize(types.types());
  for (size_t t = 0; t < gates.size(); ++t) {
    if (gates[t] != kNone && cells.cells().is_inverter(gates[t])) {
      result.inverters.push_back(t);
    }
    if (gates[t] != kNone && cells.gate(gates[t]).max_fanout) {
      result.fanout_by_type[t] =
          std::max(1U, static_cast<uint32_t>(*cells.gate(gates[t]).max_fanout));
    }
  }
  result.caps = fanout_limits(bound, data_max);
  result.boundary.resize(nl.nets());
  // Realization edits the definition. Record which output pins will be shielded
  // and which receiver pins will move behind an entry, then charge each
  // instance of those edits.
  using Terminal = std::pair<Key, uint32_t>;
  absl::flat_hash_set<Terminal> shields, entries;
  const auto terminal = [&](uint32_t pin) -> Terminal {
    return {node_key(bound.cell_node[nl.cell_of(pin)]), nl.local_of(pin)};
  };
  const auto roles = fanout_roles(bound, binding, cells, gates);
  result.reset.resize(nl.nets());
  for (uint32_t net = 0; net < nl.nets(); ++net) {
    auto &cap = result.caps[net];
    if (roles[net] & attrs::signal_clock) {
      cap = 0;
      continue;
    }
    result.reset[net] = roles[net] & attrs::signal_reset;
    if (reset_max && result.reset[net]) {
      cap = reset_max;
    }
    const auto driver = nl.driver_of(net);
    if (!crossings || cap < 2 || driver == kNone ||
        nl.sinks_of(net).size() < 2) {
      continue;
    }
    const auto source = binding.sources.find(driver);
    const auto gate = gates[nl.type_of(nl.cell_of(driver))];
    const auto edge = color_fanout(bound, binding, net);
    const bool primary =
        source != binding.sources.end() && source->second.primary;
    const bool ingress = primary && ware_input(bound, net);
    if (!ingress &&
        !edge.needs_buffer(primary,
                           gate != kNone && cells.cells().is_identity(gate))) {
      continue;
    }
    result.boundary[net] = 1;
    if (!edge.broadcast && !ingress && !edge.local && edge.remote > cap &&
        !(roles[net] & attrs::signal_reset)) {
      if (result.pair_entry.empty()) {
        result.pair_entry.resize(nl.nets());
      }
      // A decoded mux bank repeats two product terms (or their dual)
      // across the lanes. Recognize the function independently of pin
      // order, output polarity and drive strength. This is a load hint
      // only, never a proof of mutually exclusive selects.
      const auto product_pair = [&](uint32_t pin) {
        const auto id = gates[nl.type_of(nl.cell_of(pin))];
        if (id == kNone || cells.gate(id).pins != 4) {
          return false;
        }
        const auto truth = static_cast<uint16_t>(cells.gate(id).truth);
        constexpr uint16_t x[] = {0xaaaa, 0xcccc, 0xf0f0, 0xff00};
        for (unsigned i = 1; i <= 3; ++i) {
          const auto a = x[0], b = x[i], c = x[1 + i % 3],
                     d = x[1 + (i + 1) % 3];
          for (auto fn : {(a & b) | (c & d), (a | b) & (c | d)}) {
            if (truth == fn || truth == (fn ^ 0xffff)) {
              return true;
            }
          }
        }
        return false;
      };
      using Entry_kind = fast::Wire_model::Virtual_tree::Entry;
      result.pair_entry[net] =
          std::ranges::all_of(nl.sinks_of(net), product_pair)
              ? Entry_kind::mux_bank
              : Entry_kind::paired;
    }
    if (edge.broadcast) {
      if (bound.cell_context[nl.cell_of(driver)] &&
          bound.cell_node[nl.cell_of(driver)].is_valid()) {
        shields.insert(terminal(driver));
      }
    } else {
      for (auto pin : nl.sinks_of(net)) {
        const auto c = nl.cell_of(pin);
        if (bound.cell_node[c].is_valid() && binding.entry_of.contains(pin) &&
            (ingress || bound.cell_context[c] == edge.destination.context)) {
          entries.insert(terminal(pin));
        }
      }
    }
    if (ingress) {
      continue;
    }
    // A broadcast is shielded at the driver. A single receiver isolates
    // only its remote pins. A wide local side still needs the full tree.
    if (!edge.broadcast && edge.local && edge.local < cap) {
      result.local.resize(nl.pins());
      for (const auto pin : nl.sinks_of(net)) {
        const auto c = nl.cell_of(pin);
        result.local[pin] = (bound.cell_node[c].is_invalid() &&
                             !types.type(nl.type_of(c)).memory) ||
                            bound.cell_context[c] != edge.destination.context ||
                            bound.cell_color[c] != edge.destination.color;
      }
    }
  }
  if (shields.empty() && entries.empty()) {
    return result;
  }
  absl::flat_hash_set<uint32_t> seen;
  for (uint32_t net = 0; net < nl.nets(); ++net) {
    const auto driver = nl.driver_of(net);
    if (result.caps[net] < 2 || driver == kNone || nl.sinks_of(net).empty()) {
      continue;
    }
    const auto c = nl.cell_of(driver);
    const bool shared = !shields.empty() && bound.cell_context[c] &&
                        bound.cell_node[c].is_valid() &&
                        shields.contains(terminal(driver));
    seen.clear();
    for (auto pin : nl.sinks_of(net)) {
      const auto bit = binding.entry_of.find(pin);
      if (bit != binding.entry_of.end() &&
          bound.cell_node[nl.cell_of(pin)].is_valid() &&
          entries.contains(terminal(pin))) {
        seen.insert(bit->second);
      }
    }
    if (!shared && seen.empty()) {
      continue;
    }
    // A broadcast at the top level also drives any inherited receiver stages.
    // Count an entry once per input bit, however many cell pins in that
    // occurrence read it.
    const bool shield = shared || (result.boundary[net] &&
                                   color_fanout(bound, binding, net).broadcast);
    result.boundary[net] = shield ? 1 + static_cast<uint32_t>(seen.size()) : 1;
    if (shield && !result.local.empty()) {
      for (auto pin : nl.sinks_of(net)) {
        result.local[pin] = false;
      }
    }
  }
  return result;
}

Design_fanout_stats bound_design_fanout(hhds::GraphLibrary &library,
                                        std::string_view top,
                                        const fast::Report_inputs &inputs,
                                        const Match_library &cells,
                                        uint32_t data_max,
                                        Design_fanout_options options) {
  Design_fanout_stats stats;
  uint32_t max_fanout = std::max(
      {data_max, options.reset_max, options.icg_fanout, options.clock_max});
  if (max_fanout < 2) {
    return stats;
  }
  const auto buffer = tree_cell(cells, max_fanout, false);
  if (!buffer) {
    return stats;
  }
  const auto clock_buffer =
      tree_cell(cells, max_fanout, false, true).value_or(*buffer);
  // A mapper cell's delay as a line over its load.
  const float typical_ff = cells.reference_load_ff() * 0.25F;
  struct Line {
    float unloaded = 0, slope = 0;
  };
  const auto line_of = [&](uint32_t gate) -> std::optional<Line> {
    const auto &g = cells.gate(gate);
    if (!cells.timed() || g.pins == 0 || g.arcs[0].delay.empty()) {
      return std::nullopt;
    }
    const float load = typical_ff * static_cast<float>(max_fanout);
    const float unloaded = g.loaded_delay(0, cells.reference_slew_ps(), 0),
                loaded = g.loaded_delay(0, cells.reference_slew_ps(), load);
    if (!std::isfinite(unloaded) || !std::isfinite(loaded) ||
        !(loaded > unloaded)) {
      return std::nullopt;
    }
    return Line{unloaded, (loaded - unloaded) / load};
  };
  const auto buffer_line = line_of(*buffer);
  // Buffers and inverters are one family of tree cells. Two levels of a tree
  // are a pair of inverter levels when the library's inverter drives a full
  // stage of loads faster than its buffer does (a buffer is two stages inside);
  // a level left over, and an entry of one level, is a buffer. Every load is
  // behind an even number of inverters.
  const auto inverter = tree_cell(cells, max_fanout, true);
  bool pairs = false;
  if (inverter && buffer_line) {
    if (const auto line = line_of(*inverter)) {
      const float stage = typical_ff * static_cast<float>(max_fanout);
      pairs = line->unloaded + kSlew * line->slope * stage <
              buffer_line->unloaded + kSlew * buffer_line->slope * stage;
    }
  }
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("design fanout: no module {}", top));
  }
  // Entries by definition pin: the occurrences of a region share them, and the
  // order is the same in every run.
  std::map<Key, Entry> entries;
  std::map<Key, Driver_tree>
      drivers; // nets still over the cap after the entries, by driver pin
  std::map<Key, Split> splits; // wiring nodes over the cap, by output pin
  std::map<Key, Bit_split>
      bit_splits; // bus pins with bits over the cap, by pin
  struct Sign_split {
    hhds::Pin_class word;
    int sign;
    uint32_t cap;
    std::vector<uint64_t> loads;
    bool clock = false;
  };
  std::map<Key, Sign_split> sign_splits;
  // Memories whose clock pins read one net, by node, with the driver pin of
  // that net: they stay on one.
  std::map<Key, std::pair<hhds::Node_class, Key>> memories;
  struct Shield {
    hhds::Pin_class root;
    uint32_t cell;
    float slack;
    std::set<Key> direct = {}; // urgent loads that stay on the driver, empty
                               // when every load moves behind the buffer
    float gain = 0;            // ps
  };
  std::map<Key, Shield> shields; // drivers whose planned tree starts with one
                                 // isolating buffer
  // Planned trees with all their stages in place, by the pin and the bit that
  // they start from. `sites` and `sinks` are the pins of the parts and of their
  // uses.
  struct Staged {
    struct Site {
      hhds::Pin_class pin;
      int bit = 0;
      int width = 0;
    };
    uint32_t cell;
    float slack;
    std::vector<Site> sites;
    std::vector<std::vector<hhds::Pin_class>> sinks;
    std::vector<Tree_part> parts;
  };
  std::map<std::pair<Key, int>, Staged> staged;
  // Optional isolation. Judged together once every net is seen.
  std::map<Key, Shield> optional_shields;
  std::map<Key, float> slack_of; // of the sink pins of the nets the pass looks
                                 // at, the worst occurrence's
  // A buffer or inverter already distributes one phase. Prefer it over adding
  // another level in front when dealing out the root's direct slots.
  std::set<Key> distribution;
  std::map<std::string, std::map<int, uint32_t>>
      outputs; // port -> bit -> the buffer it gets
  for (bool rebound = false;; rebound = true) {
    fast::Fanout_binding binding;
    std::optional<fast::Synth_timing> session;
    std::optional<fast::Cell_types> logic_types;
    fast::Bound_graph structural;
    if (options.timing) {
      session.emplace(*io->get_graph(), inputs, &binding);
      if (options.realize) {
        session
            ->improve_trees(); // the sizes have changed since they were planned
      }
    } else {
      // No constraints, wire model, slack ranking or STA in a mapping-only run.
      const auto lib = liberty::timing::parse(inputs.liberty_text);
      const std::array<const liberty::timing::Library *, 1> libraries{&lib};
      const std::array<std::string, 1> names{"mapping"};
      logic_types.emplace(fast::Cell_types::build(libraries, names));
      structural =
          fast::bind_hier(*io->get_graph(), *logic_types, nullptr, &binding);
    }
    if (session && options.realize) {
      auto &engine = session->engine();
      stats.estimated_wns_ps = engine.wns();
      stats.estimated_tns_ps = engine.tns();
      stats.estimated_tree_area = engine.virtual_buffer_area();
      stats.estimated_buffers = engine.virtual_buffer_count();
    }
    const auto &bound = session ? session->bound() : structural;
    const auto &netlist = *bound.netlist;
    std::set<Key> listed; // sinks already in an entry (a second occurrence of
                          // their region)
    // Of the net being walked, when its planned tree is realized: the plan's
    // buffer.
    uint32_t plan_cell = kNone;
    bool packed = false;
    std::set<Key> stay; // the loads that it leaves on the driver, as far as no
                        // port is in between
    uint64_t planned_root = 0;
    uint32_t planned_levels = 0;
    // `max_fanout` is the branching of that plan. What a use carries through a
    // port or wiring is split only past the cap itself: a split there is a
    // level the plan does not have.
    uint32_t net_cap = 0;
    const auto urgency = [&](const hhds::Pin_class &pin, float value) {
      auto [at, fresh] = slack_of.try_emplace(key_of(pin), value);
      at->second = std::min(at->second, value);
    };
    const auto &types = netlist.types();
    const auto gate_of = gates_of(types, cells);
    const float buffer_ff = cells.gate(*buffer).cap[0];
    const auto pin_ff = [&](uint32_t sink) {
      const auto gate = gate_of[netlist.type_of(netlist.cell_of(sink))];
      if (gate == kNone) {
        return typical_ff; // a register, a macro
      }
      const auto &pins = cells.cells().type(gate).inputs;
      const auto at =
          std::find(pins.begin(), pins.end(), netlist.pin_type(sink).name);
      return at == pins.end()
                 ? typical_ff
                 : cells.gate(gate).cap[static_cast<size_t>(at - pins.begin())];
    };
    // Of one net: the entry of each load outside the driver's region, per
    // occurrence of that region.
    struct Behind {
      Key key;
      uint32_t context;
      hhds::Pin_class from, pin;
      float ff;
      bool entry; // false: the load stays a load of the net itself (see
                  // ideal_clock_keys)
    };
    std::vector<Behind> found;
    std::vector<std::pair<Key, uint32_t>> behind;
    std::map<std::pair<Key, uint32_t>, std::pair<size_t, float>>
        shares; // of one net: loads and capacitance per entry
    // The context of each instance path, for the walk up from an instance to
    // its parent.
    std::map<std::vector<std::pair<uint64_t, uint64_t>>, uint32_t> context_of;
    // The binding has a context for every occurrence that holds a cell. A
    // region of only wires (a net passing through it) gets one here when the
    // walk enters it. A deque: growing it keeps the paths the walk refers to.
    std::deque<std::vector<hhds::Hier_attr_step>> paths(
        bound.context_paths.begin(), bound.context_paths.end());
    const auto path_key = [&](uint32_t ctx, size_t length) {
      std::vector<std::pair<uint64_t, uint64_t>> key;
      const auto &path = paths[ctx];
      for (size_t i = 0; i < length; ++i) {
        key.emplace_back(static_cast<uint64_t>(path[i].site_gid),
                         static_cast<uint64_t>(path[i].site_value));
      }
      return key;
    };
    for (uint32_t ctx = 0; ctx < paths.size(); ++ctx) {
      context_of.emplace(path_key(ctx, paths[ctx].size()), ctx);
    }
    for (uint32_t ctx = 0; ctx < paths.size(); ++ctx) { // and their parents
      if (const auto depth = paths[ctx].size();
          depth > 0 && context_of
                           .try_emplace(path_key(ctx, depth - 1),
                                        static_cast<uint32_t>(paths.size()))
                           .second) {
        paths.emplace_back(paths[ctx].begin(), paths[ctx].end() - 1);
      }
    }
    const auto one_bit_input = [](const hhds::Graph &graph,
                                  std::string_view name) {
      for (const auto &d : graph.get_io()->get_input_pin_decls()) {
        if (d.name == name) {
          return d.bits <= 1; // one bit, or not sized
        }
      }
      return false;
    };
    const auto one_bit_output = [](const hhds::Graph &graph,
                                   std::string_view name) {
      for (const auto &d : graph.get_io()->get_output_pin_decls()) {
        if (d.name == name) {
          return d.bits <= 1; // one bit, or not sized
        }
      }
      return false;
    };
    // The nearest enclosing context of each context (kNone for the top).
    std::vector<uint32_t> parent_of(paths.size(), kNone);
    for (uint32_t ctx = 0; ctx < paths.size(); ++ctx) {
      for (auto length = paths[ctx].size(); length-- > 0;) {
        if (const auto at = context_of.find(path_key(ctx, length));
            at != context_of.end() && at->second != ctx) {
          parent_of[ctx] = at->second;
          break;
        }
      }
    }
    std::vector<bool> primary_clock;
    const auto roles =
        fanout_roles(bound, binding, cells, gate_of, &primary_clock);
    std::set<Key> ideal_clock_keys;
    if (separate_clock_inputs(library, bound, roles, primary_clock, options,
                              paths, parent_of, ideal_clock_keys, rebound)) {
      // Drop the old binding and time the specialized definitions before
      // planning any edits.
      continue;
    }
    // Of the net being settled: the loads it has inside a context after its
    // entries (one per entry, the loads of its own driver pin's region one
    // each), counted once per net over the contexts that hold each entry.
    std::set<std::pair<Key, uint32_t>> counted;
    std::map<uint32_t, uint32_t> inside; // by context
    bool inside_ready = false;
    const auto loads_inside = [&](uint32_t ctx) {
      if (!inside_ready) {
        inside.clear();
        counted.clear();
        for (const auto &load : found) {
          if (counted.emplace(load.key, load.context).second) {
            for (auto c = load.context; c != kNone; c = parent_of[c]) {
              ++inside[c];
            }
          }
        }
        inside_ready = true;
      }
      const auto at = inside.find(ctx);
      return at == inside.end() ? 0U : at->second;
    };
    // The context of an instance node of the graph of context `ctx`.
    const auto child_context =
        [&](uint32_t ctx,
            const hhds::Node_class &inst) -> std::optional<uint32_t> {
      auto key = path_key(ctx, paths[ctx].size());
      const auto site = inst.get_definition_index();
      key.emplace_back(static_cast<uint64_t>(site.gid),
                       static_cast<uint64_t>(site.value));
      const auto [at, fresh] = context_of.try_emplace(
          std::move(key), static_cast<uint32_t>(paths.size()));
      if (fresh) {
        auto path = paths[ctx];
        path.push_back({site.gid, site.value});
        paths.push_back(std::move(path));
      }
      return std::optional<uint32_t>{at->second};
    };
    const auto has_body = [&](const hhds::Node_class &node) {
      const auto child = node.get_subnode_graph();
      if (!child || !node.get_subnode_io() ||
          fast::has_memory_view(*child, types)) {
        return false;
      }
      if (child->body().nodes().begin() != child->body().nodes().end()) {
        return true;
      }
      // No node inside, yet an input wired straight to an output.
      return std::ranges::any_of(
          node.get_subnode_io()->get_input_pin_decls(), [&](const auto &d) {
            const auto in = child->get_input_pin(d.name);
            return !in.is_invalid() &&
                   in.out_edges().begin() != in.out_edges().end();
          });
    };
    // Wiring is immutable until the plans below are applied. Decode each
    // definition once, including across instances and the dry and actual
    // walks. Rebuilding all concat lanes for every bit is quadratic in the
    // bus width. Keep load counts and visited sets local to their walks.
    absl::flat_hash_map<Key, std::vector<gu::Concat_lane>> concat;
    absl::flat_hash_map<Key, std::optional<std::pair<int, int>>> ranges;
    const auto lanes_of = [&](const hhds::Node_class &node)
        -> const std::vector<gu::Concat_lane> & {
      auto [it, fresh] = concat.try_emplace(node_key(node));
      if (fresh) {
        it->second = gu::concat_lanes(node);
      }
      return it->second;
    };
    const auto range_of = [&](const hhds::Node_class &node) {
      auto [it, fresh] = ranges.try_emplace(node_key(node));
      if (fresh) {
        it->second = gu::bit_range(node);
      }
      return it->second;
    };
    // Each net is walked twice: dry, to count the loads the walk follows
    // exactly (`seen_loads`, past the cells next to the driver) and the uses it
    // cannot follow (`seen_opaque`); then for real, each of those uses standing
    // for an even share (`opaque_share`) of the net's loads the dry walk did
    // not see.
    bool dry = false;
    uint64_t seen_loads = 0;
    uint64_t seen_opaque = 0;
    uint64_t opaque_share = 1;
    bool left_over = false; // a use alone carries more loads than the cap: the
                            // wiring past it must split them
    std::function<uint64_t(const hhds::Pin_class &, uint32_t, uint64_t, int,
                           bool)>
        settle;
    // The bit of the net on a pin of several bits, followed forward to where it
    // is alone on a one-bit pin again (a tree can go there: settle) or reaches
    // a load: through concat lanes, bit ranges, and module ports down and up.
    // Returns the loads the walk keeps on the bit; `visited` stops a cycle of
    // wiring.
    std::set<std::tuple<Key, int, uint32_t>> visited;
    std::function<uint64_t(const hhds::Pin_class &, int, uint32_t, int, bool)>
        follow_pin;
    std::function<uint64_t(const hhds::Pin_class &, int, uint32_t, int, bool)>
        follow_sink;
    const auto width_of = [](const hhds::Pin_class &pin) -> int {
      if (const auto bits = gu::bits_of(pin); bits > 0) {
        return bits;
      }
      const auto node = pin.get_master_node();
      if (node.is_input_node()) {
        return static_cast<int>(
            pin.get_graph()->get_io()->get_bits(gu::pin_name_of(pin)));
      }
      if (gu::type_op_of(node) == Ntype_op::Sub && node.get_subnode_io()) {
        for (const auto &d : node.get_subnode_io()->get_output_pin_decls()) {
          if (static_cast<hhds::Port_id>(d.port_id) == pin.get_port_id()) {
            return static_cast<int>(d.bits);
          }
        }
      }
      return 0;
    };
    follow_pin = [&](const hhds::Pin_class &pin, int bit, uint32_t ctx,
                     int depth, bool is_clock) -> uint64_t {
      if (width_of(pin) == 1 && bit == 0) {
        return std::max<uint64_t>(
            1, settle(pin, ctx, net_cap, depth + 1, is_clock));
      }
      if (!visited.emplace(key_of(pin), bit, ctx).second) {
        return 0;
      }
      std::vector<uint64_t> per_use;
      uint64_t loads = 0;
      for (const auto &edge : pin.out_edges()) {
        per_use.push_back(
            follow_sink(edge.sink, bit, ctx, depth + 1, is_clock));
        loads += per_use.back();
      }
      if (loads <= net_cap || per_use.size() < 2 || bit < 0 ||
          bit >= width_of(pin)) {
        return loads;
      }
      // Past the cap on a bus: the bit goes out on its own and back in, one
      // buffer per group of the uses.
      auto &split = bit_splits[key_of(pin)];
      if (is_clock) {
        split.clocks.insert(bit);
      }
      split.pin = pin;
      split.width = std::max(split.width, width_of(pin));
      auto [it, fresh] = split.starts.try_emplace(bit);
      if (fresh || net_cap < split.caps.at(bit)) {
        split.caps[bit] = net_cap;
        split.cells[bit] = plan_cell;
        it->second = group_starts(per_use, net_cap);
      }
      // Tall trees first distribute to groups of leaf buffers.
      auto branches = it->second.size();
      while (branches > net_cap) {
        branches = 1 + (branches - 1) / net_cap;
      }
      return branches;
    };
    // Where wiring takes a bit from a pin that reads it: the pins that have it
    // next, through module ports down and up, lanes, ranges and shifts. No
    // value for a load (a cell, a memory, an output of the design, wiring that
    // is not followed), and no place when the bit ends there.
    struct Place {
      hhds::Pin_class pin;
      int bit;
      uint32_t ctx;
    };
    const auto places_of =
        [&](const hhds::Pin_class &sink, int bit,
            uint32_t ctx) -> std::optional<std::vector<Place>> {
      using Places = std::vector<Place>;
      const auto node = sink.get_master_node();
      const auto op = gu::type_op_of(node);
      if (node.is_output_node()) {
        const auto &path = paths[ctx];
        if (ctx == 0 || path.empty()) {
          return std::nullopt; // an output of the design
        }
        const auto parent = context_of.find(path_key(ctx, path.size() - 1));
        const auto graph = library.get_graph(path.back().site_gid);
        const auto inst =
            parent == context_of.end() || !graph
                ? hhds::Node_class{}
                : graph->get_node(hhds::Class_index{path.back().site_value});
        if (inst.is_invalid()) {
          return std::nullopt;
        }
        const auto io_of = inst.get_subnode_io();
        const auto name = gu::pin_name_of(sink);
        const auto up =
            io_of && io_of->has_output(name)
                ? inst.try_get_driver_pin(io_of->get_output_port_id(name))
                : hhds::Pin_class{};
        return up.is_invalid()
                   ? Places{}
                   : Places{{up, bit,
                             parent->second}}; // an instance need not use every
                                               // output of its module
      }
      if (op == Ntype_op::Sub && !node.is_loop_subnode() && has_body(node)) {
        for (const auto &d : node.get_subnode_io()->get_input_pin_decls()) {
          if (static_cast<hhds::Port_id>(d.port_id) != sink.get_port_id()) {
            continue;
          }
          const auto child = child_context(ctx, node);
          const auto inner = node.get_subnode_graph()->get_input_pin(d.name);
          if (child && !inner.is_invalid()) {
            return Places{{inner, bit, *child}};
          }
        }
        return std::nullopt;
      }
      int first = -1, last = 0; // the lanes of the output that have the bit
      if (op == Ntype_op::Concat) {
        const auto &lanes = lanes_of(node);
        const auto lane = static_cast<size_t>(sink.get_port_id() / 2);
        if (sink.get_port_id() % 2 == 0 && lane < lanes.size() &&
            bit < lanes[lane].width) {
          first = lanes[lane].offset +
                  bit; // not a width operand, nor a bit past the lane
        }
      } else if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
        const auto range = range_of(node);
        if (!range) {
          return std::nullopt;
        }
        const bool in_range = bit >= range->first && bit < range->second;
        if (sink.get_port_id() == Ntype::get_sink_pid(op, "a")) {
          first = op == Ntype_op::Get_mask
                      ? (in_range ? bit - range->first : -1)
                      : (in_range ? -1 : bit);
        } else if (op == Ntype_op::Set_mask &&
                   sink.get_port_id() == Ntype::get_sink_pid(op, "value")) {
          first = bit + range->first;
        }
      } else if (op == Ntype_op::SHL || op == Ntype_op::SRA ||
                 op == Ntype_op::Sext) {
        // Invert the bit mapping in timing::fast::Binder::resolve. In
        // particular one sign bit can reach several distinct readers of the
        // extended word.
        const auto amount = gu::get_driver_of_sink_name(node, "b");
        const auto shift =
            amount.is_const() && gu::const_of(amount).is_just_i64()
                ? gu::const_of(amount).to_just_i64()
                : -1;
        if (shift < 0 || shift > std::numeric_limits<int>::max() - bit) {
          return std::nullopt;
        }
        for (const auto &edge : node.out_edges()) {
          const int width = width_of(edge.driver);
          const int lane = op == Ntype_op::Sext
                               ? (bit > shift ? -1 : bit)
                               : bit + (op == Ntype_op::SHL ? 1 : -1) *
                                           static_cast<int>(shift);
          if (lane >= 0 && lane < width) {
            first = lane;
            last = op == Ntype_op::Sext && bit == shift ? width : lane + 1;
          }
          break;
        }
      } else if (op == Ntype_op::And || op == Ntype_op::Or) {
        first = bit;
        for (const auto &input : node.inp_sorted_pins()) {
          for (const auto &other : input.get_driver_pins()) {
            if (other.is_const() &&
                gu::const_of(other).bit_test(bit) == (op == Ntype_op::Or)) {
              first = -1;
            }
          }
        }
      } else {
        return std::nullopt; // a cell, a memory, wiring the walk does not
                             // follow
      }
      Places places;
      if (first >= 0) {
        for (const auto &edge : node.out_edges()) {
          for (int lane = first; lane < std::max(last, first + 1); ++lane) {
            places.push_back({edge.driver, lane, ctx});
          }
          break;
        }
      }
      return places;
    };
    follow_sink = [&](const hhds::Pin_class &sink, int bit, uint32_t ctx,
                      int depth, bool is_clock) -> uint64_t {
      const auto places = places_of(sink, bit, ctx);
      if (!places) {
        ++seen_loads;
        return 1;
      }
      if (places->size() < 2) {
        return places->empty()
                   ? 0
                   : follow_pin(places->front().pin, places->front().bit,
                                places->front().ctx, depth, is_clock);
      }
      // A single use can replicate the sign into more physical receivers than
      // the cap, even with one reader per lane.
      uint64_t loads = 0;
      std::vector<uint64_t> per_lane;
      for (const auto &place : *places) {
        per_lane.push_back(
            follow_pin(place.pin, place.bit, ctx, depth, is_clock));
        loads += per_lane.back();
      }
      if (loads <= net_cap) {
        return loads;
      }
      if (!dry) {
        const auto &word = places->front().pin;
        auto [it, fresh] = sign_splits.try_emplace(
            key_of(word), word, bit, net_cap, std::move(per_lane));
        it->second.clock |= is_clock;
        if (!fresh) {
          auto &split = it->second;
          split.cap = std::min(split.cap, net_cap);
          for (size_t i = 0; i < per_lane.size(); ++i) {
            split.loads[i] = std::max(split.loads[i], per_lane[i]);
          }
        }
      }
      return 1; // one isolating buffer on the original sign
    };
    bool broadcast = false;
    std::set<Key> flat_sinks;
    settle = [&](const hhds::Pin_class &pin, uint32_t ctx, uint64_t budget,
                 int depth, bool is_clock) -> uint64_t {
      // A scalar port can lead back through a bus and more scalar ports.
      // Stop on a repeated bit, never turn a deep hierarchy into a single load.
      if (!visited.emplace(key_of(pin), 0, ctx).second) {
        return 0;
      }
      // The receiving color's entry replaces its direct loads with one pin.
      const bool flat_entry = depth == 0 && flat_sinks.size() > 1;
      if (flat_entry) {
        --budget;
      }
      Driver_tree tree{
          pin,       {},     max_fanout, 0, std::max<uint64_t>(1, budget),
          plan_cell, packed, is_clock};
      if (depth == 0) {
        tree.direct = stay;
        tree.planned = planned_root;
        tree.levels = planned_levels;
      }
      uint64_t total = 0;
      std::vector<std::pair<size_t, hhds::Pin_class>>
          ups; // (use, the parent's driver pin) of the graph outputs
      std::vector<uint32_t> up_ctx;
      std::vector<size_t> opaque; // the uses the walk cannot follow
      std::set<Key> clocked; // the memories whose clock pin is already a use
      const auto add = [&](const hhds::Pin_class &sink, uint64_t weight,
                           uint32_t copy = 0) {
        tree.uses.push_back({sink, static_cast<uint32_t>(weight), copy});
        total += weight;
        seen_loads += weight;
      };
      for (const auto &edge : pin.out_edges()) {
        const auto sink = edge.sink;
        if (flat_entry && flat_sinks.contains(key_of(sink))) {
          continue;
        }
        const auto node = sink.get_master_node();
        const auto op = gu::type_op_of(node);
        if (node.is_output_node()) {
          if (ctx != 0) {
            const auto &path = paths[ctx];
            const auto name = gu::pin_name_of(sink);
            if (!path.empty()) {
              const auto parent =
                  context_of.find(path_key(ctx, path.size() - 1));
              const auto graph = library.get_graph(path.back().site_gid);
              if (parent != context_of.end() && graph) {
                const auto inst =
                    graph->get_node(hhds::Class_index{path.back().site_value});
                // An occurrence need not use every output of its module: an
                // output pin this instance never created has no parent net.
                hhds::Pin_class up;
                if (!inst.is_invalid()) {
                  if (const auto sub_io = inst.get_subnode_io()) {
                    if (sub_io->has_output(name)) {
                      up = inst.try_get_driver_pin(
                          sub_io->get_output_port_id(name));
                    }
                  } else {
                    up = inst.get_driver_pin(name);
                  }
                }
                if (!up.is_invalid()) {
                  // A scalar can directly drive a wider module output. Its
                  // low bit may fan out across many colors in the parent.
                  // Split that lane there, keeping the other bits intact.
                  if (!one_bit_output(*pin.get_graph(), name)) {
                    const auto before = seen_loads;
                    const auto loads =
                        follow_pin(up, 0, parent->second, depth + 1, is_clock);
                    seen_loads = before;
                    add(sink, std::max<uint64_t>(1, loads));
                    continue;
                  }
                  tree.uses.push_back({sink, 1, 0});
                  ups.emplace_back(tree.uses.size() - 1, up);
                  up_ctx.push_back(parent->second);
                  continue;
                }
              }
            }
            tree.uses.push_back({sink, 1, 0});
            opaque.push_back(tree.uses.size() - 1);
            continue;
          }
          add(sink, 1); // an output of the design
          continue;
        }
        if (op == Ntype_op::Memory) {
          if (const auto memory = one_clock_memory(sink)) {
            memories.emplace(node_key(*memory),
                             std::pair{*memory, key_of(pin)});
            if (!clocked.insert(node_key(*memory)).second) {
              add(sink, 0); // another clock pin of a memory this driver already
                            // feeds: the same pin of the macro
              continue;
            }
          }
          add(sink, 1);
          continue;
        }
        if (op == Ntype_op::Sub && !node.is_loop_subnode()) {
          if (!has_body(node)) {
            add(sink, 1);                     // a cell
            seen_loads -= depth == 0 ? 1 : 0; // next to the driver: not one of
                                              // the loads `outside` counts
            continue;
          }
          std::string_view name;
          for (const auto &d : node.get_subnode_io()->get_input_pin_decls()) {
            if (static_cast<hhds::Port_id>(d.port_id) == sink.get_port_id()) {
              name = d.name;
            }
          }
          const auto child = node.get_subnode_graph();
          const auto inner = name.empty() || !one_bit_input(*child, name)
                                 ? hhds::Pin_class{}
                                 : child->get_input_pin(name);
          const auto inner_ctx =
              inner.is_invalid() ? std::nullopt : child_context(ctx, node);
          if (!inner_ctx) {
            const auto before = seen_loads;
            const auto loads =
                std::max<uint64_t>(1, follow_sink(sink, 0, ctx, depth + 1,
                                                  is_clock)); // a bus input
            seen_loads = before;
            add(sink, loads);
            continue;
          }
          if (is_clock && ideal_clock_keys.contains(key_of(inner))) {
            add(sink,
                std::max<uint64_t>(
                    1,
                    loads_inside(
                        *inner_ctx))); // every load inside is a plain load here
            continue;
          }
          std::vector<hhds::Pin_class> loads;
          bool wired = false; // a load inside carries the bit further: wiring,
                              // a module instance, an output of the region
          std::set<Key> inner_clocked; // one clock pin of a memory stands for
                                       // all: the rest follow it at the end
          for (const auto &in : inner.out_edges()) {
            if (const auto memory = one_clock_memory(in.sink)) {
              memories.emplace(node_key(*memory),
                               std::pair{*memory, key_of(inner)});
              if (!inner_clocked.insert(node_key(*memory)).second) {
                continue;
              }
            }
            loads.push_back(in.sink);
            const auto next = in.sink.get_master_node();
            const auto kind = gu::type_op_of(next);
            wired |= next.is_output_node() || is_wiring(kind) ||
                     (kind == Ntype_op::Sub && !next.is_loop_subnode() &&
                      has_body(next));
          }
          if (wired) {
            const auto kept = std::max<uint64_t>(
                1, settle(inner, *inner_ctx, net_cap, depth + 1, is_clock));
            add(sink, kept);
            seen_loads -= kept; // the walk inside counted its own
            if (const auto at = slack_of.find(key_of(inner));
                at != slack_of.end()) {
              urgency(sink, at->second);
            }
            continue;
          }
          if (const auto at = slack_of.find(key_of(inner));
              at != slack_of.end()) {
            urgency(sink, at->second);
          }
          if (broadcast && loads.size() <= net_cap) {
            add(sink, loads.size());
            continue;
          }
          if (loads.size() >= 2) {
            auto &entry = entries[key_of(inner)];
            if (entry.sinks.size() < loads.size()) {
              entry.root = inner;
              entry.sinks = std::move(loads);
            }
            entry.cap = std::min(entry.cap, max_fanout);
            entry.clock |= is_clock;
          }
          add(sink, 1);
          seen_loads += std::max<uint32_t>(1, loads_inside(*inner_ctx)) -
                        1; // the entry holds them all
          continue;
        }
        if (is_wiring(op)) {
          // The loads behind each use of the node's output, the bit followed
          // through it.
          std::optional<hhds::Pin_class>
              out; // the one output pin, when the node has one
          bool outs_one = true;
          for (const auto &e : node.out_edges()) {
            if (!out) {
              out = e.driver;
            } else if (key_of(e.driver) != key_of(*out)) {
              outs_one = false;
            }
          }
          std::vector<uint32_t> behind_uses;
          const auto before = seen_loads;
          if (out && outs_one &&
              (op == Ntype_op::Concat || op == Ntype_op::Get_mask ||
               op == Ntype_op::Set_mask)) {
            // Where the bit lands on the output: one step of follow_sink, then
            // each use of the output on its own.
            int bit_out = -1;
            if (op == Ntype_op::Concat) {
              const auto &lanes = lanes_of(node);
              const auto lane = static_cast<size_t>(sink.get_port_id() / 2);
              bit_out = sink.get_port_id() % 2 == 0 && lane < lanes.size()
                            ? lanes[lane].offset
                            : -1;
            } else if (const auto range = range_of(node)) {
              if (sink.get_port_id() == Ntype::get_sink_pid(op, "a")) {
                bit_out = op == Ntype_op::Get_mask
                              ? (range->first == 0 ? 0 : -1)
                              : (range->first > 0 ? 0 : -1);
              } else if (op == Ntype_op::Set_mask &&
                         sink.get_port_id() ==
                             Ntype::get_sink_pid(op, "value")) {
                bit_out = range->first;
              }
            }
            if (bit_out >= 0 &&
                visited.emplace(key_of(*out), bit_out, ctx).second) {
              for (const auto &e : out->out_edges()) {
                behind_uses.push_back(static_cast<uint32_t>(
                    follow_sink(e.sink, bit_out, ctx, depth + 1, is_clock)));
              }
            }
          } else {
            behind_uses.push_back(static_cast<uint32_t>(
                follow_sink(sink, 0, ctx, depth + 1, is_clock)));
          }
          seen_loads = before; // counted again below, as the weight of this use
          uint64_t sum = 0;
          for (const auto k : behind_uses) {
            sum += k;
          }
          if (sum <= net_cap || behind_uses.size() < 2 || !out || !outs_one) {
            add(sink, std::max<uint64_t>(1, sum));
            continue;
          }
          // Past the cap: groups of uses in edge order, each within the cap
          // where one use alone allows it.
          auto [at, fresh] =
              splits.try_emplace(key_of(*out), Split{node, *out, {}, {}});
          if (fresh) {
            at->second.starts =
                group_starts({behind_uses.begin(), behind_uses.end()}, net_cap);
          }
          const auto &starts = at->second.starts;
          for (size_t g = 0; g < starts.size(); ++g) {
            const auto last =
                g + 1 < starts.size() ? starts[g + 1] : behind_uses.size();
            uint64_t load = 0;
            for (size_t u = starts[g]; u < last && u < behind_uses.size();
                 ++u) {
              load += behind_uses[u];
            }
            add(sink, load, static_cast<uint32_t>(g));
          }
          continue;
        }
        tree.uses.push_back({sink, 1, 0});
        opaque.push_back(tree.uses.size() - 1);
      }
      seen_opaque += opaque.size();
      for (const auto u : opaque) {
        tree.uses[u].weight = static_cast<uint32_t>(opaque_share);
        total += opaque_share;
      }
      for (size_t u = 0; u < ups.size(); ++u) {
        const auto later =
            ups.size() - 1 - u; // one load kept for each output still to settle
        const auto room = budget > total + later ? budget - total - later : 1;
        const auto kept = std::max<uint64_t>(
            1, settle(ups[u].second, up_ctx[u], room, depth + 1, is_clock));
        tree.uses[ups[u].first].weight = static_cast<uint32_t>(kept);
        if (const auto at = slack_of.find(key_of(ups[u].second));
            at != slack_of.end()) {
          urgency(tree.uses[ups[u].first].sink, at->second);
        }
        total += kept;
      }
      tree.plan_loads = total;
      // The urgency of a pin is that of the loads it reaches, through ports.
      for (const auto &use : tree.uses) {
        if (const auto at = slack_of.find(key_of(use.sink));
            at != slack_of.end()) {
          urgency(pin, at->second);
        }
      }
      if (total <= std::min(budget, tree.room()) ||
          (tree.uses.size() < 2 &&
           (tree.uses.empty() || tree.uses.front().weight <= net_cap))) {
        return total;
      }
      if (is_clock && depth > 0 && ideal_clock_keys.contains(key_of(pin))) {
        // An ideal clock reads this pin too: the level above deals out its
        // loads, past the cap when one use has more.
        left_over |= !dry && total > net_cap;
        return total;
      }
      const auto beside = static_cast<uint64_t>(
          std::ranges::count_if(tree.uses, [&](const Use &use) {
            return tree.direct.contains(key_of(use.sink));
          }));
      const auto slots =
          std::max<uint64_t>(1, tree.room() - std::min(tree.room(), beside));
      const auto kept =
          beside +
          std::clamp<uint64_t>((total - beside + max_fanout - 1) / max_fanout,
                               std::min<uint64_t>(2, slots), slots);
      if (dry) {
        return std::min<uint64_t>(kept, tree.uses.size());
      }
      left_over |=
          std::any_of(tree.uses.begin(), tree.uses.end(),
                      [&](const Use &use) { return use.weight > net_cap; });
      if (depth > 0) {
        tree.budget = std::min<uint64_t>(
            tree.budget,
            kept); // the level above counts the root for `kept` loads
      }
      const auto key = key_of(pin);
      auto [at, fresh] = drivers.try_emplace(key, std::move(tree));
      if (!fresh) {
        at->second.merge(tree);
      }
      return std::min<uint64_t>(kept, at->second.uses.size());
    };
    // How often the design holds each module. An edit of its body is one of
    // every copy.
    absl::flat_hash_map<hhds::Gid, uint64_t> copies;
    const auto count_copies = [&] {
      std::vector<std::shared_ptr<hhds::Graph>>
          order; // a module after those inside it
      absl::flat_hash_set<hhds::Gid> seen;
      const auto visit =
          [&](auto &&self, const std::shared_ptr<hhds::Graph> &graph) -> void {
        if (!seen.insert(graph->get_gid()).second) {
          return;
        }
        for (auto node : graph->body().nodes()) {
          if (gu::type_op_of(node) == Ntype_op::Sub && has_body(node)) {
            self(self, node.get_subnode_graph());
          }
        }
        order.push_back(graph);
      };
      visit(visit, io->get_graph());
      copies[io->get_graph()->get_gid()] = 1;
      for (const auto &graph : std::views::reverse(order)) {
        const auto count = copies[graph->get_gid()];
        for (auto node : graph->body().nodes()) {
          if (gu::type_op_of(node) == Ntype_op::Sub && has_body(node)) {
            copies[node.get_subnode_graph()->get_gid()] += count;
          }
        }
      }
    };
    absl::flat_hash_map<uint32_t, const fast::Bound_graph::Memory_pin *>
        memory_bit;
    absl::flat_hash_map<uint32_t, std::string_view> port_name;
    if (session && options.realize) {
      for (const auto &pin : bound.memory_pins) {
        memory_bit.emplace(pin.cell, &pin);
      }
      for (const auto &port : netlist.ports()) {
        port_name.emplace(port.cell, port.name);
      }
    }
    // The graph pin, the bit and the context of a load.
    using Terminal = std::tuple<Key, int, uint32_t>;
    const auto terminal_of = [&](uint32_t sink) -> std::optional<Terminal> {
      const auto cell = netlist.cell_of(sink);
      const auto bit_of =
          [](std::string_view name) -> std::pair<std::string_view, int> {
        const auto open =
            name.ends_with(']') ? name.rfind('[') : std::string_view::npos;
        int bit = 0;
        if (open == std::string_view::npos ||
            std::from_chars(name.data() + open + 1,
                            name.data() + name.size() - 1, bit)
                    .ec != std::errc{}) {
          return {name, 0};
        }
        return {name.substr(0, open), bit};
      };
      if (const auto &node = bound.cell_node[cell]; node.is_valid()) {
        std::string_view name = netlist.pin_type(sink).name;
        int bit = 0;
        if (!node.get_subnode_io()->has_input(name)) {
          std::tie(name, bit) = bit_of(name);
        }
        const auto pin = gu::find_sink_pin(node, name);
        return pin.is_invalid()
                   ? std::nullopt
                   : std::optional{
                         Terminal{key_of(pin), bit, bound.cell_context[cell]}};
      }
      if (const auto at = memory_bit.find(cell); at != memory_bit.end()) {
        const auto pin = at->second->memory.try_get_sink_pin(
            static_cast<hhds::Port_id>(at->second->port));
        return pin.is_invalid()
                   ? std::nullopt
                   : std::optional{Terminal{key_of(pin), at->second->bit,
                                            bound.cell_context[cell]}};
      }
      const auto at = port_name.find(cell);
      if (at == port_name.end()) {
        return std::nullopt;
      }
      auto [name, bit] = io->has_output(at->second) ? std::pair{at->second, 0}
                                                    : bit_of(at->second);
      return io->has_output(name)
                 ? std::optional{Terminal{
                       key_of(io->get_graph()->get_output_pin(name)), bit, 0U}}
                 : std::nullopt;
    };
    // Puts the stages of a planned tree in the modules that its wires go
    // through (place_stages), on their own or as a bit of a bus. Not for a net
    // that goes through a module of which other copies read other nets: a stage
    // in there would be on those too.
    const auto stage_tree = [&](uint32_t net,
                                const fast::Engine::Planned_tree &plan,
                                uint32_t root_cap, float slack) {
      const auto driver = netlist.driver_of(net),
                 home = netlist.cell_of(driver);
      const auto sinks = netlist.sinks_of(net);
      Place root{{}, 0, bound.cell_context[home]};
      if (const auto at = binding.sources.find(driver);
          at != binding.sources.end()) {
        root = {at->second.pin, at->second.width > 1 ? at->second.bit : 0,
                at->second.context};
      } else if (bound.cell_node[home].is_valid()) {
        root.pin =
            bound.cell_node[home].get_driver_pin(netlist.pin_type(driver).name);
      }
      if (root.pin.is_invalid()) {
        return false;
      }
      // A bit of a bus that goes one way: the tree starts where the bit is on
      // its own.
      visited.clear();
      while (width_of(root.pin) > 1 &&
             visited.emplace(key_of(root.pin), root.bit, root.ctx).second) {
        std::vector<Place> next;
        bool load = false;
        for (const auto &edge : root.pin.out_edges()) {
          const auto places = places_of(edge.sink, root.bit, root.ctx);
          load |= !places;
          if (places) {
            next.insert(next.end(), places->begin(), places->end());
          }
        }
        if (load || next.size() != 1) {
          break;
        }
        root = next.front();
      }
      absl::flat_hash_set<Terminal> kept;
      for (const auto sink : sinks) {
        if (session->engine().virtual_root_sink(sink)) {
          if (const auto load = terminal_of(sink)) {
            kept.insert(*load);
          }
        }
      }
      Staged tree{gate_of[plan.buffer], slack, {}, {}, {}};
      std::vector<uint32_t> contexts;
      uint64_t total = 0;
      bool plain = true;
      visited.clear();
      const auto add_part = [&](auto &&self, const Place &at) -> uint32_t {
        const auto index = static_cast<uint32_t>(tree.parts.size());
        tree.parts.emplace_back();
        tree.sinks.emplace_back();
        tree.sites.push_back({at.pin, at.bit, width_of(at.pin)});
        contexts.push_back(at.ctx);
        plain &= visited.emplace(key_of(at.pin), at.bit, at.ctx).second;
        for (const auto &edge : at.pin.out_edges()) {
          const auto places = plain ? places_of(edge.sink, at.bit, at.ctx)
                                    : std::vector<Place>{};
          Tree_part::Use use;
          if (!places) {
            use.kept = kept.contains({key_of(edge.sink), at.bit, at.ctx});
            ++total;
          } else if (places->size() == 1) {
            const auto before = total;
            use.part = self(self, places->front());
            if (total == before) { // no load behind it
              tree.parts.resize(use.part);
              tree.sinks.resize(use.part);
              tree.sites.resize(use.part);
              contexts.resize(use.part);
              continue;
            }
          } else {
            plain &= places->empty(); // a sign bit with several lanes
            continue;
          }
          tree.parts[index].uses.push_back(use);
          tree.sinks[index].push_back(edge.sink);
        }
        return index;
      };
      add_part(add_part, root);
      if (!plain || total != sinks.size()) {
        return false;
      }
      if (copies.empty()) {
        count_copies();
      }
      // All copies of a module on the way read this net, in each copy of the
      // module that has the whole net. They are one body, with the same stages.
      const auto outer = static_cast<size_t>(
          std::ranges::min_element(
              contexts, {}, [&](uint32_t at) { return paths[at].size(); }) -
          contexts.begin());
      const auto copies_of = [&](size_t part) {
        return copies.at(tree.sites[part].pin.get_graph()->get_gid());
      };
      std::map<std::pair<Key, int>, std::vector<size_t>> same;
      for (size_t part = 0; part < tree.sites.size(); ++part) {
        same[{key_of(tree.sites[part].pin), tree.sites[part].bit}].push_back(
            part);
      }
      for (const auto &[key, twins] : same) {
        if (copies_of(twins.front()) != copies_of(outer) * twins.size() ||
            std::ranges::any_of(twins, [&](size_t twin) {
              return !std::ranges::equal(tree.sinks[twin],
                                         tree.sinks[twins.front()], {}, key_of,
                                         key_of);
            })) {
          return false;
        }
        auto &first = tree.parts[twins.front()].uses;
        for (const auto twin : twins) {
          for (size_t u = 0; u < first.size(); ++u) {
            first[u].kept |= tree.parts[twin].uses[u].kept;
          }
        }
        for (const auto twin : twins) {
          for (size_t u = 0; u < first.size(); ++u) {
            tree.parts[twin].uses[u].kept = first[u].kept;
          }
        }
      }
      Tree_shape shape{.branch = std::clamp(plan.branch, 2U, net_cap),
                       .levels = plan.levels,
                       .isolated = plan.isolated ? net_cap : 0U};
      const auto fits = [&] {
        return place_stages(tree.parts, shape) <= root_cap;
      };
      if (!fits()) {
        // Every module with a kept load has stages of its own on the driver.
        // The loads next to the driver need none.
        for (auto &part : tree.parts | std::views::drop(1)) {
          for (auto &use : part.uses) {
            use.kept = false;
          }
        }
        if (!fits()) {
          if (shape.isolated) {
            return false;
          }
          shape.isolated = net_cap;
          if (!fits()) {
            return false;
          }
        }
      }
      for (const auto &[key, twins] : same) {
        for (const auto twin : twins) {
          const auto stage = [](const Tree_part::Use &use) {
            return use.stage;
          };
          if (tree.parts[twin].stages != tree.parts[twins.front()].stages ||
              !std::ranges::equal(tree.parts[twin].uses,
                                  tree.parts[twins.front()].uses, {}, stage,
                                  stage)) {
            return false;
          }
        }
      }
      if (auto [at, fresh] =
              staged.try_emplace({key_of(root.pin), root.bit}, std::move(tree));
          !fresh && slack < at->second.slack) {
        at->second = std::move(tree);
      }
      return true;
    };
    const auto limits = fanout_limits(bound, data_max);
    const auto widths =
        session && options.wire_window > 0
            ? tree_widths(*session, binding, cells, inputs.wire,
                          options.wire_window, options.wire_limits_only)
            : std::vector<Tree_width>{};
    float relaxed = std::numeric_limits<float>::infinity();
    float shield_limit = 0;
    // The sizer rechecks the realized branches with the same threshold.
    const float least_gain =
        session ? kLeastGain * session->engine().longest_path_ps() : 0;
    bool setup_met = false;
    if (session && options.realize) {
      float period = 0;
      for (const auto &clock : session->engine().constraints().clocks) {
        if (std::isfinite(clock.period_ps)) {
          period = std::max(period, clock.period_ps);
        }
      }
      relaxed = kRelaxed * period;
      // Optional isolation follows the actual worst path even when setup is
      // failing. The window is a fraction of the time that path takes: a
      // fraction of a period no path can meet selects nothing beyond the worst
      // path itself.
      shield_limit = session->engine().wns() +
                     std::min(kRelaxed, options.shield_window) *
                         (period - std::min(0.f, session->engine().wns()));
      setup_met = session->engine().wns() >= 0 &&
                  std::isfinite(session->engine().wns());
      if (!options.area_priority && std::isfinite(session->engine().wns())) {
        relaxed += std::max(0.f, session->engine().wns());
      }
    }
    // Nets with a pin over a transition or capacitance limit. A virtual tree is
    // planned around them. A netlist whose trees are already cells has no plan,
    // and only this pass can add the stage a gate without a stronger size
    // needs.
    std::vector<bool> over_limit;
    if (session && options.realize) {
      over_limit.resize(netlist.nets());
      for (const auto &e : session->engine().electrical_pins()) {
        if (const auto net = netlist.net_of(e.pin); net != kNone) {
          over_limit[net] = true;
        }
      }
    }
    std::vector<bool> settled;
    if (options.settled && !options.settled->empty()) {
      settled = bound.cells_of(*options.settled, top);
    }
    const auto in_settled = [&](uint32_t pin) -> bool {
      return !settled.empty() && settled[netlist.cell_of(pin)];
    };
    if ((options.output_buffers || options.weak_inputs) &&
        !options.virtual_all) {
      std::unordered_map<std::string_view, uint32_t> ports;
      for (const auto &port : netlist.ports()) {
        if (!port.input && !port.internal) {
          ports.emplace(port.name, port.cell);
        }
      }
      std::vector<uint32_t> strengths;
      for (const auto id : cells.sizes(*buffer)) {
        if (const auto type = types.find(cells.gate(id).name);
            type != kNone &&
            !(cells.gate(id).max_fanout && *cells.gate(id).max_fanout < 1)) {
          strengths.push_back(type);
        }
      }
      for (const auto &decl : io->get_output_pin_decls()) {
        const int bits = std::max<int>(1, static_cast<int>(decl.bits));
        for (int bit = 0; bit < bits; ++bit) {
          const auto port = ports.find(
              bits > 1 ? std::format("{}[{}]", decl.name, bit) : decl.name);
          const auto net = port == ports.end()
                               ? kNone
                               : netlist.net_of(netlist.pin(port->second, 0U));
          const auto driver = net == kNone ? kNone : netlist.driver_of(net);
          if (driver == kNone) {
            continue; // a constant
          }
          const auto *planned =
              session ? session->output_stage(port->second) : nullptr;
          const float load =
              planned   ? planned->load_ff
              : session ? session->engine().output_load_ff(port->second)
                        : inputs.io_load_ff;
          const auto chosen =
              planned ? std::optional{*planned}
                      : fast::output_stage(
                            types, netlist.type_of(netlist.cell_of(driver)),
                            netlist.local_of(driver), strengths, load);
          const auto stage = chosen ? gate_of[chosen->type] : *buffer;
          const auto source = binding.sources.find(driver);
          const bool primary =
              source != binding.sources.end() && source->second.primary;
          const auto relieved = [&] {
            return options.weak_inputs && session &&
                   session->engine().slack(driver) < 0 &&
                   session->engine().input_relief_ps(
                       netlist.cell_of(driver),
                       load - cells.gate(stage).cap[0]) > least_gain;
          };
          // Clocks wait for their tree, and a reset has its own. On a net that
          // only goes to ports the buffer takes no load off any logic. Whether
          // a weak driver needs one is for the shields of loaded drivers to
          // decide.
          if (!(primary ? relieved() : options.output_buffers) ||
              (roles[net] & (attrs::signal_clock | attrs::signal_reset)) ||
              std::ranges::all_of(netlist.sinks_of(net), [&](uint32_t sink) {
                return bound.cell_node[netlist.cell_of(sink)].is_invalid();
              })) {
            continue;
          }
          outputs[decl.name].emplace(bit, stage);
        }
      }
    }
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      const auto driver = netlist.driver_of(net);
      const auto sinks = netlist.sinks_of(net);
      const bool clock = roles[net] & attrs::signal_clock;
      if (options.virtual_all && !clock) {
        continue;
      }
      const bool reset = !clock && (roles[net] & attrs::signal_reset);
      const bool shared =
          driver != kNone &&
          (in_settled(driver) || std::ranges::any_of(sinks, in_settled));
      if (shared && in_settled(driver) &&
          std::ranges::all_of(sinks, in_settled)) {
        continue;
      }
      const auto source_it = binding.sources.find(driver);
      const bool primary =
          source_it != binding.sources.end() && source_it->second.primary;
      max_fanout =
          clock ? (primary_clock[net] ? options.clock_max : options.icg_fanout)
          : reset && options.reset_max ? options.reset_max
                                       : limits[net];
      if (max_fanout < 2 || driver == kNone ||
          (inputs.virtual_data_limits && !clock && !options.realize)) {
        continue;
      }
      const auto clock_pins = binding.memory_clocks.find(driver);
      const size_t loads =
          sinks.size() + (clock_pins == binding.memory_clocks.end()
                              ? 0
                              : clock_pins->second.size());
      fast::Engine::Planned_tree plan;
      const bool realize_data = options.realize && session && !clock && !reset;
      if (options.realize && session && !clock) {
        plan = session->engine().planned_tree(net);
      }
      stay.clear();
      const bool mandatory =
          realize_data && plan.buffer != kNone &&
          session->engine().wire().net_virtual[net].boundary != 0;
      if (const auto home = netlist.cell_of(driver);
          realize_data && plan.buffer != kNone && !mandatory &&
          bound.cell_node[home].is_valid()) {
        const auto from = key_of(bound.cell_node[home].get_driver_pin(
            netlist.pin_type(driver).name));
        for (const auto sink : sinks) {
          const auto cell = netlist.cell_of(sink);
          const auto &reader = bound.cell_node[cell];
          if (!session->engine().virtual_root_sink(sink) ||
              reader.is_invalid() ||
              bound.cell_context[cell] != bound.cell_context[home] ||
              netlist.types().type(netlist.type_of(cell)).memory) {
            continue;
          }
          const auto pin = reader.get_sink_pin(netlist.pin_type(sink).name);
          if (const auto up = pin.get_driver_pin();
              !up.is_invalid() && key_of(up) == from) {
            stay.insert(key_of(pin));
          }
        }
      }
      if (realize_data) {
        // Bound the actual branch cells as well as the driving color. The
        // timer checks SDC fanout separately from each master's Liberty limit.
        const auto limit = [&](uint32_t gate) {
          if (gate != kNone && cells.gate(gate).max_fanout) {
            max_fanout = static_cast<uint32_t>(std::clamp(
                *cells.gate(gate).max_fanout, 2., double(max_fanout)));
          }
        };
        limit(*buffer);
        if (plan.buffer != kNone) {
          limit(gate_of[plan.buffer]);
        }
        const auto sdc = session->engine().constraints().max_fanout;
        if (sdc >= 2 && sdc < max_fanout) {
          max_fanout = static_cast<uint32_t>(sdc);
        }
      }
      const bool narrow = !widths.empty() && widths[net].loads >= 2 &&
                          widths[net].loads < max_fanout;
      if (narrow) {
        max_fanout = widths[net].loads;
      }
      const bool over_cap = loads > max_fanout;
      // A long wire can ask for several branches below the cap too. One buffer
      // in front of all loads is not that tree.
      const auto planned_kept =
          mandatory ? std::ranges::count_if(
                          sinks,
                          [&](auto sink) {
                            return session->engine().virtual_root_sink(sink);
                          })
                    : std::ssize(stay);
      const bool wide =
          over_cap || (realize_data && inputs.virtual_data_limits &&
                       plan.buffer != kNone && plan.branch >= 2 &&
                       loads > plan.branch + static_cast<size_t>(planned_kept));
      const auto edge = options.color_edges && loads >= 2
                            ? color_fanout(bound, binding, net)
                            : Color_fanout{};
      // Top ports have no producing color. An existing clock distribution stage
      // also needs no second isolator in series with its buffer inputs.
      const bool buffered_clock =
          clock && !wide && !sinks.empty() &&
          std::ranges::all_of(sinks, [&](auto pin) {
            const auto gate = gate_of[netlist.type_of(netlist.cell_of(pin))];
            return gate != kNone && cells.cells().is_identity(gate);
          });
      // A realized branch may reach only one of the broadcast's receivers.
      // Reclassifying its buffer output as a new 1:1 crossing would put a
      // second tree in that receiver on the next pass. Still bound every stage.
      const auto root_gate = gate_of[netlist.type_of(netlist.cell_of(driver))];
      const bool branch =
          root_gate != kNone && cells.cells().is_identity(root_gate);
      if (realize_data && options.shield_window > 0 && !stats.data_chain &&
          root_gate != kNone &&
          (branch || cells.cells().is_inverter(root_gate))) {
        stats.data_chain = std::ranges::any_of(sinks, [&](auto pin) {
          const auto gate = gate_of[netlist.type_of(netlist.cell_of(pin))];
          return gate != kNone && (cells.cells().is_identity(gate) ||
                                   (branch && cells.cells().is_inverter(gate)));
        });
      }
      if (realize_data && plan.buffer != kNone && !plan.packed && !mandatory &&
          !narrow && !shared && loads >= 2 && gate_of[plan.buffer] != kNone &&
          cells.cells().is_identity(gate_of[plan.buffer]) &&
          inputs.virtual_order != fast::Tree_order::balanced) {
        net_cap = max_fanout;
        const auto most = root_gate == kNone ? std::nullopt
                                             : cells.gate(root_gate).max_fanout;
        float slack = std::numeric_limits<float>::infinity();
        for (const auto sink : sinks) {
          slack = std::min(slack, session->engine().slack(sink));
        }
        if (stage_tree(net, plan,
                       most ? static_cast<uint32_t>(std::clamp(
                                  *most, 1., static_cast<double>(net_cap)))
                            : net_cap,
                       slack)) {
          ++stats.as_planned;
          stats.nets += over_cap;
          stats.inputs += primary && over_cap;
          continue;
        }
        ++stats.not_as_planned;
      }
      const bool ingress =
          options.realize && !clock && primary && ware_input(bound, net);
      const bool crossing =
          !buffered_clock && edge.needs_buffer(primary, branch);
      const bool direct =
          crossing && (options.direct_data || shared) && !clock && !reset &&
          !wide &&
          (options.planned_crossings ||
           !needs_tree_isolation(bound, binding, cells, gate_of, driver, net,
                                 options.register_ladders));
      const bool boundary = ingress || (crossing && !direct);
      net_cap = max_fanout;
      // A net far from critical takes the fewest cells the cap allows.
      float net_slack = std::numeric_limits<float>::infinity();
      if (plan.buffer != kNone) {
        for (const auto sink : sinks) {
          net_slack = std::min(net_slack, session->engine().slack(sink));
        }
        // Below the cap a planned stage protects a weak output or isolates
        // a crossing. Slack alone cannot waive an electrical limit.
        if (!inputs.virtual_data_limits && net_slack > relaxed && wide) {
          plan = {};
        }
      }
      packed = plan.packed;
      plan_cell = plan.buffer == kNone ? kNone : gate_of[plan.buffer];
      // Keep the inverter out of all single-stage and driver-tree paths.
      // If the binding splits a shared entry, the ordinary buffer is safe.
      uint32_t pair = kNone;
      if (plan_cell != kNone && cells.cells().is_inverter(plan_cell)) {
        if (boundary && !edge.broadcast && !clock && !reset) {
          pair = plan_cell;
        }
        plan_cell = *buffer;
      }
      const bool weak_root = realize_data && root_gate != kNone &&
                             cells.gate(root_gate).max_fanout &&
                             loads > *cells.gate(root_gate).max_fanout;
      if (weak_root && plan_cell == kNone && !wide && !boundary) {
        plan_cell = *buffer;
      }
      // The branches that a net has within its cap are built like those of a
      // net over the cap, whatever drives it.
      if (wide && !over_cap && source_it != binding.sources.end()) {
        net_cap = plan.branch;
      }
      const auto split_bit = [&](const fast::Fanout_binding::Source &source) {
        auto &split = bit_splits[key_of(source.pin)];
        if (clock) {
          split.clocks.insert(source.bit);
        }
        split.pin = source.pin;
        split.width = source.width;
        split.caps.try_emplace(source.bit, net_cap);
        split.cells.try_emplace(source.bit, plan_cell);
        split.starts.try_emplace(source.bit, std::vector<size_t>{0});
      };
      if (loads < 2 ||
          (!wide && !boundary &&
           (options.realize || !buffer_line || !session || reset || clock))) {
        // A weak cell can exceed its Liberty load or slew limit below the
        // fanout cap, even driving a single port. Honor the timing plan on this
        // path instead of leaving the cell to drive the entire load.
        const auto &node = bound.cell_node[netlist.cell_of(driver)];
        if (realize_data && options.shield_window > 0 &&
            !options.area_priority && !branch && plan_cell == kNone &&
            node.is_valid() && source_it == binding.sources.end() &&
            !sinks.empty()) {
          net_slack = session->engine().slack(driver);
          if (net_slack <= shield_limit) {
            const auto from =
                node.get_driver_pin(netlist.pin_type(driver).name);
            // The urgent loads next to the driver can stay on it. One behind a
            // port of the region moves with that port. Moving only the relaxed
            // loads costs a buffer on nearly every net of the path. Slack past
            // the constraint does not pay for it.
            const auto on_driver = [&](uint32_t sink) {
              const auto &reader = bound.cell_node[netlist.cell_of(sink)];
              return !setup_met && reader.is_valid() &&
                     bound.cell_context[netlist.cell_of(sink)] ==
                         bound.cell_context[netlist.cell_of(driver)] &&
                     key_of(reader.get_sink_pin(netlist.pin_type(sink).name)
                                .get_driver_pin()) == key_of(from);
            };
            const auto split =
                split_shield(netlist, session->engine(), cells, driver, *buffer,
                             least_gain, on_driver);
            const auto cell = split.cell;
            std::set<Key> kept;
            for (const auto sink : split.direct) {
              kept.insert(
                  key_of(bound.cell_node[netlist.cell_of(sink)].get_sink_pin(
                      netlist.pin_type(sink).name)));
            }
            if (cell != kNone) {
              const Shield shield{from, cell, net_slack, std::move(kept),
                                  split.gain};
              if (auto [at, fresh] =
                      optional_shields.try_emplace(key_of(from), shield);
                  !fresh && net_slack < at->second.slack) {
                at->second = shield;
              }
            }
          }
        }
        // The sizer then replaces the buffer by a stronger driver when that
        // costs less.
        if (realize_data && plan_cell == kNone && over_limit[net] &&
            node.is_valid() && source_it == binding.sources.end() &&
            !sinks.empty() && !session->engine().timed_as_tree(net)) {
          plan_cell =
              limit_shield(netlist, session->engine(), cells, driver, *buffer);
        }
        const bool named =
            source_it !=
            binding.sources
                .end(); // a port, a register or a memory of the graph itself
        if (plan_cell != kNone && named && source_it->second.width > 1) {
          split_bit(source_it->second);
        } else if (plan_cell != kNone && (named || node.is_valid())) {
          const auto root =
              named ? source_it->second.pin
                    : node.get_driver_pin(netlist.pin_type(driver).name);
          const Shield shield{root, plan_cell, net_slack, stay};
          if (auto [at, fresh] = shields.try_emplace(key_of(root), shield);
              !fresh && net_slack < at->second.slack) {
            at->second = shield;
          }
        }
        continue;
      }
      if (plan_cell != kNone) {
        max_fanout = std::clamp(plan.branch, 2U, net_cap);
      }
      if (narrow && over_cap) {
        plan_cell = widths[net].cell;
      }
      if (clock) {
        plan_cell = clock_buffer;
      }
      // Only a shielded tree can widen at the root. A single receiving
      // color consumes one slot alongside the driver's local loads. Keep
      // the timed tree if those loads already require their own branches.
      const bool shielded = plan.isolated || (boundary && edge.broadcast);
      const auto driver_budget = max_fanout;
      // A balanced driver's preferred branch width is not the receiver's
      // electrical limit. Pack relaxed data crossings before the hierarchy
      // walk records a shared entry's most restrictive width.
      if (realize_data && inputs.virtual_data_limits && wide && boundary &&
          plan_cell != kNone && pair == kNone && max_fanout < net_cap &&
          (shielded || edge.local < driver_budget) &&
          std::isfinite(net_slack)) {
        const auto &engine = session->engine();
        // For an unreachable single-clock target protect the worst 10% of
        // the setup deficit. Keep absolute slack for unrelated clocks.
        const float wns = stats.estimated_wns_ps;
        const float threshold =
            wns < 0 && engine.constraints().clocks.size() == 1 ? .9f * wns
                                                               : relaxed;
        if (net_slack > threshold) {
          const auto width = engine.packed_branch_limit(net, net_cap);
          if (width > max_fanout) {
            max_fanout = width;
            packed = true;
          }
        }
      }
      const auto driver_cell = netlist.cell_of(driver);
      const auto &driver_node = bound.cell_node[driver_cell];
      hhds::Pin_class root;
      int root_bit = 0;
      bool bus = false;
      auto ctx = bound.cell_context[driver_cell];
      if (const auto at = binding.sources.find(driver);
          at != binding.sources.end()) {
        if (!wide && !boundary) {
          continue;
        }
        const auto &source = at->second;
        if (source.primary && !clock && !options.realize &&
            (options.virtual_inputs || !inputs.virtual_input_buffer.empty())) {
          continue;
        }
        stats.inputs += source.primary && over_cap;
        root = source.pin;
        root_bit = source.bit;
        bus = source.width > 1;
        ctx = source.context;
      } else {
        if (driver_node.is_invalid()) {
          continue;
        }
        root = driver_node.get_driver_pin(netlist.pin_type(driver).name);
      }
      const auto driver_key = key_of(root);
      // A broadcast belongs to the source, even when its only use in this graph
      // is an output port. The parent distributes the branches. A real buffer
      // at the root already provides the isolation.
      // The branches of a clock tree built here do too: one more stage only
      // adds insertion delay.
      if (boundary && edge.broadcast) {
        if (!bus) {
          if (!(clock && wide)) {
            shields.try_emplace(driver_key, Shield{root, plan_cell, net_slack});
          }
        } else if (!wide) {
          split_bit(source_it->second);
        }
      }
      // A realized buffer already provides the broadcast stage. If it
      // still drives too many physical pins through several modules, group
      // the loads of each receiving input bit, even for a broadcast. The
      // original driver keeps ownership of the distribution above them.
      broadcast =
          edge.broadcast && !(wide && branch && !session && !clock && !reset);
      float total_ff = 0;
      size_t ports = 0; // design ports and memory pins
      behind.clear();
      found.clear();
      flat_sinks.clear();
      inside_ready = false;
      // Splitting uses in the parent cannot reduce the loads behind ONE input
      // bit. Count these after wiring resolution, including separate extracts
      // and aliases. Only an overfull bit needs a physical split in a
      // broadcast.
      std::map<uint32_t, size_t> pin_loads;
      if (wide && broadcast) {
        for (const auto sink : sinks) {
          if (const auto i = binding.entry_of.find(sink);
              i != binding.entry_of.end()) {
            ++pin_loads[i->second];
          }
        }
      }
      std::map<uint32_t, Key> aliases;
      for (const auto sink : sinks) {
        const auto cell = netlist.cell_of(sink);
        const auto &node = bound.cell_node[cell];
        if (node.is_invalid()) {
          ++ports; // settle finds it in its graph
          continue;
        }
        const float ff = pin_ff(sink);
        total_ff += ff;
        const auto &name = netlist.pin_type(sink).name;
        // Timing expands a macro bus into individual loads. The graph has
        // only the vector port, so there is no scalar sink to detach here.
        // Isolate a shared crossing at its scalar driver, leaving the other
        // bus bits untouched. Over-limit buses still go through settle.
        if (const auto macro_io = node.get_subnode_io();
            netlist.types().type(netlist.type_of(cell)).memory && macro_io &&
            !macro_io->has_input(name)) {
          ++ports;
          if (boundary && !edge.broadcast && !bus && !wide && !branch &&
              !primary && edge.remote > 1 &&
              (bound.cell_context[cell] != ctx ||
               bound.cell_color[cell] != edge.source.color)) {
            shields.try_emplace(driver_key, Shield{root, plan_cell, net_slack});
          }
          continue;
        }
        const auto pin = node.get_sink_pin(name);
        const auto from = pin.get_driver_pin();
        if (realize_data && primary && options.shield_window > 0 &&
            !options.area_priority) {
          const auto gate = gate_of[netlist.type_of(cell)];
          if (gate != kNone &&
              (cells.cells().is_identity(gate) ||
               cells.cells().is_inverter(gate)) &&
              session->engine().slack(sink) <= shield_limit) {
            distribution.insert(key_of(pin));
          }
        }
        if (!clock && session) {
          const auto [at, fresh] =
              slack_of.try_emplace(key_of(pin), session->engine().slack(sink));
          at->second = fresh ? at->second
                             : std::min(at->second,
                                        session->engine().slack(
                                            sink)); // the worst occurrence
          if (plan_cell != kNone && !from.is_invalid() &&
              key_of(from) != driver_key) {
            urgency(from, at->second);
          }
        }
        if (from.is_invalid()) {
          continue;
        }
        const bool remote = bound.cell_context[cell] != ctx ||
                            bound.cell_color[cell] != edge.source.color;
        if (key_of(from) == driver_key) {
          if (!boundary || broadcast || (!remote && !ingress)) {
            continue; // next to the driver
          }
          flat_sinks.insert(key_of(pin));
        }
        // A load behind a definition pin of the primary clock counts on its
        // own: no entry takes it.
        const auto bit = binding.entry_of.find(sink);
        const bool overfull = wide && broadcast &&
                              bit != binding.entry_of.end() &&
                              pin_loads.at(bit->second) > net_cap;
        const bool entry = (!broadcast || overfull) &&
                           (!clock || !ideal_clock_keys.contains(key_of(from)));
        auto key = entry ? key_of(from) : key_of(pin);
        // Only aliases of the same input bit are interchangeable in every
        // occurrence. A flat color has no input port, so its loads share the
        // bit of the driver, each through an extract of its own. A tree of the
        // driver deals out a wide net.
        if (entry && options.color_edges && bit != binding.entry_of.end()) {
          key = aliases.try_emplace(bit->second, key).first->second;
        } else if (entry && options.color_edges && boundary && !wide &&
                   remote && bound.cell_context[cell] == ctx) {
          key = aliases.try_emplace(kNone, key).first->second;
          flat_sinks.insert(key_of(pin));
        }
        if (key_of(from) != driver_key) {
          behind.emplace_back(key, bound.cell_context[cell]);
        }
        found.push_back({key, bound.cell_context[cell], from, pin, ff, entry});
      }
      if (found.empty() && !wide) {
        continue;
      }
      if (!wide && !boundary) {
        // Under the cap: a buffer at each entry of two loads or more, when the
        // driver is too weak for what it carries. The region that holds the
        // loads could not tell: it does not see the driver.
        const auto gate = gate_of[netlist.type_of(netlist.cell_of(driver))];
        const auto line = gate == kNone ? std::nullopt : line_of(gate);
        if (!line) {
          continue;
        }
        shares.clear();
        for (const auto &load : found) {
          auto &share = shares[{load.key, load.context}];
          ++share.first;
          share.second += load.ff;
        }
        float kept_ff = total_ff, worst = 0;
        for (const auto &[entry, share] : shares) {
          if (share.first >= 2) {
            kept_ff += buffer_ff - share.second;
            worst =
                std::max(worst, buffer_line->unloaded +
                                    kSlew * buffer_line->slope * share.second);
          }
        }
        if (!(kSlew * line->slope * (total_ff - kept_ff) - worst >=
              kMinGain * buffer_line->unloaded)) {
          continue;
        }
        ++stats.weak;
      }
      for (const auto &load : found) {
        if (!load.entry) {
          continue;
        }
        auto &entry = entries[load.key];
        entry.flat |= flat_sinks.contains(key_of(load.pin));
        if (plan_cell != kNone &&
            (entry.cell == kNone || net_slack < entry.slack)) {
          entry.cell = plan_cell;
          entry.pair = pair;
          entry.packed = packed;
          entry.slack = net_slack;
        }
        entry.cap = std::min(entry.cap, max_fanout);
        entry.clock |= clock;
        entry.allow_pair &= pair != kNone;
        if (listed.insert(key_of(load.pin)).second) {
          if (entry.sinks.empty()) {
            entry.root = load.from;
          }
          entry.sinks.push_back(load.pin);
        }
      }
      if (!wide) {
        continue;
      }
      stats.nets += over_cap;
      stats.resets += reset;
      // What the driver keeps after the entries: walked through the hierarchy
      // from the driver pin (settle).
      std::sort(behind.begin(), behind.end());
      behind.erase(std::unique(behind.begin(), behind.end()), behind.end());
      // As many branches on the driver as the timer planned there. A load in a
      // free slot would slow down those that it left on it.
      const bool ordered = plan.buffer != kNone && !packed && !boundary &&
                           !narrow &&
                           inputs.virtual_order != fast::Tree_order::balanced;
      planned_levels = ordered ? plan.levels : 0;
      planned_root = 0;
      if (ordered) {
        const fast::Virtual_tree tree{static_cast<double>(loads - stay.size()),
                                      static_cast<double>(max_fanout),
                                      plan.levels};
        planned_root =
            stay.size() +
            std::min<uint64_t>(max_fanout, std::lround(tree.drivers(1)));
      }
      const auto walk = [&] {
        visited.clear();
        // The wider load was checked against the buffer, not the logic
        // cell. Keep the original budget on an unshielded source even when
        // its local loads share a net with a packed remote entry.
        const auto slots = shielded ? max_fanout : driver_budget;
        const auto budget =
            plan.isolated ? std::min(slots, net_cap) + stay.size()
                          : std::min<uint64_t>(net_cap, slots + stay.size());
        return bus ? follow_pin(root, root_bit, ctx, 0, clock)
                   : settle(root, ctx, budget, 0, clock);
      };
      const auto outside = ports + behind.size();
      dry = true;
      seen_loads = 0;
      seen_opaque = 0;
      opaque_share = 1;
      walk();
      const auto unseen = outside > seen_loads ? outside - seen_loads : 0;
      opaque_share =
          seen_opaque == 0
              ? 1
              : std::max<uint64_t>(1, (unseen + seen_opaque - 1) / seen_opaque);
      dry = false;
      left_over = false;
      const auto kept = walk();
      planned_root = planned_levels = 0;
      if (kept > net_cap + (plan.isolated ? stay.size() : 0) || left_over) {
        ++stats.over;
      }
      // The tree can already leave a weak root within its own Liberty limit.
      const bool over_root =
          weak_root && kept > *cells.gate(root_gate).max_fanout;
      if (((plan.isolated && plan_cell != kNone) || over_root) && !bus) {
        const Shield shield{root, plan_cell, net_slack, stay};
        if (auto [at, fresh] = shields.try_emplace(driver_key, shield);
            !fresh && net_slack < at->second.slack) {
          at->second = shield;
        }
      }
    }
    if (!optional_shields.empty()) {
      // Isolation speeds up the paths through its drivers. The design gets no
      // faster than its worst path does, so a driver with more slack than that
      // path can reach keeps its loads. The drivers on it share its slack and
      // add up.
      const float worst = static_cast<float>(session->engine().wns());
      float reach = worst;
      for (const auto &[key, shield] : optional_shields) {
        if (shield.slack <= worst + least_gain) {
          reach += shield.gain;
        }
      }
      for (const auto &[key, shield] : optional_shields) {
        if (shield.slack >= reach) {
          continue;
        }
        if (auto [at, fresh] = shields.try_emplace(key, shield);
            !fresh && shield.slack < at->second.slack) {
          at->second = shield;
        }
      }
    }
    break;
  } // the session is gone before the graphs change

  // The decl of each kind is taken on its first cell: a design without one
  // leaves no unused decl in the library.
  std::map<uint32_t, synth::Cell_decl> decls;
  const auto add_cell = [&](const hhds::Pin_class &source, bool inverting,
                            uint32_t planned = kNone,
                            std::optional<int32_t> color = std::nullopt) {
    const auto gate = planned != kNone ? planned
                      : inverting      ? *inverter
                                       : *buffer;
    auto decl_at = decls.find(gate);
    if (decl_at == decls.end()) {
      decl_at =
          decls
              .emplace(gate,
                       synth::declare_cell(library, cells.cells().type(gate)))
              .first;
    }
    const auto *decl = &decl_at->second;
    auto node = gu::create_typed_node(*source.get_graph(), Ntype_op::Sub);
    node.set_subnode(decl->io);
    if (const auto owner =
            color.value_or(gu::node_color_of(source.get_master_node()));
        owner != 0) {
      gu::set_color(node, owner);
    }
    node.attr(hhds::attrs::name)
        .set(std::format("xf{}_{}", node.get_debug_nid(), decl->name));
    source.connect_sink(node.create_sink_pin(decl->input_names.front()));
    auto output = node.create_driver_pin(decl->output_name);
    gu::set_bits(output, 1);
    gu::set_unsign(output);
    gu::add_signal_roles(output, gu::signal_roles_of(source));
    if (options.realize) {
      const auto id = node.get_definition_index();
      stats.realized_cells.emplace_back(id.gid, id.value);
    }
    ++stats.buffers;
    stats.inverters += inverting ? 1U : 0U;
    stats.tree_area += cells.cells().type(gate).area;
    return output;
  };

  // The stages of the planned trees that read a pin of one bit, or those that
  // read a bit of a bus.
  std::vector<std::tuple<Staged::Site, hhds::Pin_class, hhds::Pin_class>>
      rewired; // of a bus: the stage that has the bit for a reader
  const auto build_stages = [&](bool bus) {
    std::set<std::pair<Key, int>>
        built_sites; // the copies of a module are one body
    for (const auto &[key, tree] : staged) {
      for (size_t p = 0; p < tree.parts.size(); ++p) {
        const auto &part = tree.parts[p];
        const auto &site = tree.sites[p];
        if (part.stages.empty() || (site.width > 1) != bus ||
            !built_sites.emplace(key_of(site.pin), site.bit).second) {
          continue;
        }
        auto source = site.pin;
        if (bus) {
          source =
              gu::create_get_mask(*site.pin.get_graph(), site.pin, site.bit)
                  .create_driver_pin(0);
          gu::set_ubits(source, 1);
        }
        // A stage comes after those that it drives.
        std::vector<hhds::Pin_class> built(part.stages.size());
        for (size_t s = built.size(); s-- > 0;) {
          built[s] = add_cell(part.stages[s] == Tree_part::none
                                  ? source
                                  : built[part.stages[s]],
                              false, tree.cell);
        }
        for (size_t u = 0; u < part.uses.size(); ++u) {
          if (const auto stage = part.uses[u].stage; stage == Tree_part::none) {
            continue;
          } else if (bus) {
            rewired.emplace_back(site, built[stage], tree.sinks[p][u]);
          } else {
            tree.sinks[p][u].del_sink(site.pin);
            built[stage].connect_sink(tree.sinks[p][u]);
          }
        }
      }
    }
  };
  build_stages(false);

  // The split wiring: copies that read the same inputs, each driving one group
  // of the node's uses. The uses are read before any copy is made: a copy takes
  // uses from its node, and adds some to another split pin that it reads.
  const auto uses_of = [](const hhds::Pin_class &pin) {
    std::vector<hhds::Pin_class> uses;
    for (const auto &edge : pin.out_edges()) {
      uses.push_back(edge.sink);
    }
    return uses;
  };
  std::vector<std::vector<hhds::Pin_class>> split_uses, bit_uses;
  for (const auto &[key, split] : splits) {
    split_uses.push_back(uses_of(split.out));
  }
  for (const auto &[key, split] : bit_splits) {
    bit_uses.push_back(uses_of(split.pin));
  }
  std::map<Key, std::vector<hhds::Pin_class>>
      copied; // by input pin, the same pin of the copies of its node
  size_t which = 0;
  for (auto &[key, split] : splits) {
    const auto &uses = split_uses[which++];
    const auto node = split.node;
    const auto out = split.out;
    std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>>
        reads; // (sink pin, its driver)
    for (const auto sink : node.inp_sorted_pins()) {
      reads.emplace_back(sink, sink.get_driver_pin());
    }
    split.inputs.emplace_back();
    for (const auto &[sink, driver] : reads) {
      split.inputs.front().emplace(sink.get_port_id(), sink);
    }
    const gu::Carry_policy unnamed{.names = false};
    for (size_t g = 1; g < split.starts.size(); ++g) {
      auto copy =
          gu::create_typed_node(*node.get_graph(), gu::type_op_of(node));
      gu::carry_node_attrs(node, copy, unnamed);
      auto &pins = split.inputs.emplace_back();
      for (const auto &[sink, driver] : reads) {
        auto pin = gu::setup_sink_pid(copy, sink.get_port_id());
        gu::carry_pin_attrs(sink, pin, unnamed);
        driver.connect_sink(pin);
        pins.emplace(sink.get_port_id(), pin);
        copied[key_of(sink)].push_back(pin);
      }
      auto driver = copy.create_driver_pin(out.get_port_id());
      gu::carry_pin_attrs(out, driver, unnamed);
      const auto last =
          g + 1 < split.starts.size() ? split.starts[g + 1] : uses.size();
      for (size_t u = split.starts[g]; u < last && u < uses.size(); ++u) {
        uses[u].del_sink(out);
        driver.connect_sink(uses[u]);
      }
      ++stats.splits;
    }
  }
  const auto distribute = [&](hhds::Pin_class value, size_t groups,
                              uint32_t cell) {
    // Build the distribution levels above the leaf groups without exceeding the
    // root's own budget.
    std::vector<size_t> levels;
    for (size_t count = groups; count > 1;
         count = 1 + (count - 1) / max_fanout) {
      levels.push_back(count);
    }
    std::vector<hhds::Pin_class> parents{
        groups == 1 ? add_cell(value, false, cell) : value};
    for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
      std::vector<hhds::Pin_class> next;
      next.reserve(*level);
      for (size_t i = 0; i < *level; ++i) {
        next.push_back(
            add_cell(parents[i * parents.size() / *level], false, cell));
      }
      parents = std::move(next);
    }
    return parents;
  };
  // Buffer each overloaded lane independently. Two bits of the same bus can
  // feed disjoint groups of readers. Rebuild the bus only where a group's
  // driver changes, sharing unchanged prefixes of the Set_mask chain.
  which = 0;
  for (auto &[key, split] : bit_splits) {
    auto &graph = *split.pin.get_graph();
    // The planned uses, each with those of the copies of its node, and what
    // they read by now: the bus or a copy of it.
    std::vector<hhds::Pin_class> uses, buses;
    std::vector<size_t> first;
    for (const auto &use : bit_uses[which++]) {
      first.push_back(uses.size());
      uses.push_back(use);
      if (const auto at = copied.find(key_of(use)); at != copied.end()) {
        uses.insert(uses.end(), at->second.begin(), at->second.end());
      }
    }
    first.push_back(uses.size());
    std::ranges::transform(
        uses, std::back_inserter(buses),
        [](const auto &use) { return use.get_driver_pin(); });
    const auto read = buses;
    for (const auto &[bit, starts] : split.starts) {
      max_fanout = split.caps.at(bit);
      auto take = gu::create_get_mask(graph, split.pin, bit);
      auto value = take.create_driver_pin(0);
      gu::set_ubits(value, 1);
      const auto cell = split.cells.at(bit);
      auto parents = distribute(value, starts.size(),
                                split.clocks.contains(bit) ? clock_buffer
                                : cell != kNone            ? cell
                                                           : *buffer);
      for (size_t group = 0; group < starts.size(); ++group) {
        const auto last =
            group + 1 < starts.size() ? starts[group + 1] : first.size() - 1;
        hhds::Pin_class from, updated;
        for (size_t u = first[starts[group]]; u < first[last]; ++u) {
          if (from.is_invalid() || from != buses[u]) {
            from = buses[u];
            auto set = gu::create_set_mask(graph, from, parents[group], bit);
            updated = set.create_driver_pin(0);
            if (gu::is_unsign(split.pin)) {
              gu::set_ubits(updated, split.width);
            } else {
              gu::set_sbits(updated, split.width);
            }
          }
          buses[u] = updated;
        }
      }
      ++stats.bit_splits;
    }
    for (size_t u = 0; u < uses.size(); ++u) {
      uses[u].del_sink(read[u]);
      buses[u].connect_sink(uses[u]);
    }
  }
  // Keep the low bits intact. Feed each contiguous group of sign
  // replicas from one leaf, using the original sign for the whole tree.
  for (const auto &[key, split] : sign_splits) {
    auto &graph = *split.word.get_graph();
    std::vector<hhds::Pin_class> uses;
    for (const auto &edge : split.word.out_edges()) {
      uses.push_back(edge.sink);
    }
    max_fanout = split.cap;
    auto sign =
        gu::create_get_mask(graph, split.word, split.sign).create_driver_pin(0);
    gu::set_ubits(sign, 1);
    const auto starts = group_starts(split.loads, max_fanout);
    const auto cell = split.clock ? clock_buffer : *buffer;
    const auto leaves =
        distribute(add_cell(sign, false, cell), starts.size(), cell);
    auto word = split.word;
    for (size_t i = 0; i < starts.size(); ++i) {
      const int lo = split.sign + static_cast<int>(starts[i]);
      const int hi = split.sign + static_cast<int>(i + 1 < starts.size()
                                                       ? starts[i + 1]
                                                       : split.loads.size());
      auto fill = leaves[i];
      if (hi - lo > 1) {
        auto repeat = gu::create_typed_node(graph, Ntype_op::Sext);
        fill.connect_sink(gu::setup_sink_by_name(repeat, "a"));
        gu::create_const(graph, *Dlop::create_integer(0))
            .connect_sink(gu::setup_sink_by_name(repeat, "b"));
        fill = repeat.create_driver_pin(0);
        gu::set_sbits(fill, hi - lo);
      }
      word =
          gu::create_set_mask(graph, word, fill, lo, hi).create_driver_pin(0);
      if (gu::is_unsign(split.word)) {
        gu::set_ubits(word, gu::bits_of(split.word));
      } else {
        gu::set_sbits(word, gu::bits_of(split.word));
      }
    }
    for (auto sink : uses) {
      sink.del_sink(split.word);
      word.connect_sink(sink);
    }
    ++stats.bit_splits;
  }
  // After the splits, which count the readers of a bus as they were. A reader
  // behind a stage gets the word that it reads by now with this bit.
  build_stages(true);
  std::map<std::tuple<Key, int, Key>, hhds::Pin_class> rebuilt;
  for (const auto &[site, stage, reader] : rewired) {
    std::vector<hhds::Pin_class> readers{reader};
    if (const auto at = copied.find(key_of(reader)); at != copied.end()) {
      readers.insert(readers.end(), at->second.begin(), at->second.end());
    }
    for (const auto &sink : readers) {
      const auto from = sink.get_driver_pin();
      auto &word = rebuilt[{key_of(from), site.bit, key_of(stage)}];
      if (word.is_invalid()) {
        word = gu::create_set_mask(*site.pin.get_graph(), from, stage, site.bit)
                   .create_driver_pin(0);
        if (gu::is_unsign(site.pin)) {
          gu::set_ubits(word, site.width);
        } else {
          gu::set_sbits(word, site.width);
        }
      }
      sink.del_sink(from);
      word.connect_sink(sink);
    }
  }
  // A use of a split node goes to its copy.
  for (auto &[key, tree] : drivers) {
    for (auto &use : tree.uses) {
      if (use.copy == 0) {
        continue;
      }
      auto at = splits.end();
      for (const auto &e : use.sink.get_master_node().out_edges()) {
        at = splits.find(key_of(e.driver));
        break;
      }
      if (at != splits.end() && use.copy < at->second.inputs.size()) {
        use.sink = at->second.inputs[use.copy].at(use.sink.get_port_id());
      }
    }
  }

  // The worst slack of a sink pin's occurrences, +inf when the pass did not
  // time it.
  const auto slack = [&](const hhds::Pin_class &pin) {
    const auto at = slack_of.find(key_of(pin));
    return at == slack_of.end() ? std::numeric_limits<float>::infinity()
                                : at->second;
  };
  // An internal buffer occupies a slot before any terminal. Breadth-first
  // allocation leaves the shallowest remaining slots for the most urgent pins.
  const auto pack_tree = [&](hhds::Pin_class root, uint32_t cell, size_t count,
                             const auto &sink_at) {
    const size_t buffers =
        fast::Virtual_tree::packed_buffers(count, max_fanout);
    std::vector<hhds::Pin_class> sources{root};
    sources.reserve(buffers + 1);
    for (size_t i = 0; i < buffers; ++i) {
      sources.push_back(add_cell(sources[i / max_fanout], false, cell));
    }
    for (size_t i = 0; i < count; ++i) {
      sources[(buffers + i) / max_fanout].connect_sink(sink_at(i));
    }
  };
  // Each level deals its loads out evenly over the fewest branches that fit the
  // cap.
  const auto branches_of = [&](size_t count) {
    return std::min<size_t>(max_fanout, 1 + (count - 1) / max_fanout);
  };
  // The levels of cells a source needs below it to reach `count` loads.
  const auto levels_below = [&](size_t count) {
    uint32_t levels = 0;
    for (; count > max_fanout; count = 1 + (count - 1) / branches_of(count)) {
      ++levels;
    }
    return levels;
  };
  struct Job {
    hhds::Pin_class source;
    size_t first, last;
    bool odd; // `source` carries the complement of the net
  };
  std::vector<Job> jobs;
  for (auto &[key, entry] : entries) {
    if (entry.sinks.size() < 2) {
      continue; // a buffer in front of one load isolates nothing
    }
    if (const auto tree = drivers.find(key);
        !entry.flat && tree != drivers.end() &&
        tree->second.plan_loads > tree->second.room()) {
      continue; // the driver tree of its root deals out every use of it, these
                // loads among them
    }
    max_fanout = entry.cap;
    if (entry.clock) {
      entry.cell = clock_buffer;
    }
    ++stats.entries;
    for (const auto &sink : entry.sinks) {
      sink.del_sink(sink.get_driver_pin());
    }
    // The most critical loads first: a level hands its free slots to the first
    // of its loads (see below).
    std::stable_sort(entry.sinks.begin(), entry.sinks.end(),
                     [&](const hhds::Pin_class &a, const hhds::Pin_class &b) {
                       return slack(a) < slack(b);
                     });
    // One cell at the entry, and under it a balanced tree. A cell with a level
    // still to come below it is an inverter when the library favors pairs (the
    // level below then is one too); a cell under an inverted source always is.
    std::optional<int32_t> owner;
    if (entry.flat) {
      owner.emplace(gu::node_color_of(entry.sinks.front().get_master_node()));
    }
    if (entry.allow_pair && entry.pair != kNone && !entry.clock &&
        entry.sinks.size() > max_fanout &&
        entry.sinks.size() <= size_t(max_fanout) * max_fanout) {
      const auto root = add_cell(entry.root, true, entry.pair, owner);
      const size_t leaves = (entry.sinks.size() + max_fanout - 1) / max_fanout;
      size_t at = 0;
      for (size_t i = 1; i <= leaves; ++i) {
        const auto leaf = add_cell(root, true, entry.pair, owner);
        const size_t end = (entry.sinks.size() * i + leaves - 1) / leaves;
        for (; at < end; ++at) {
          leaf.connect_sink(entry.sinks[at]);
        }
      }
      continue;
    }
    const bool use_pairs = pairs && !entry.clock && entry.cell == kNone;
    const bool first_odd = use_pairs && levels_below(entry.sinks.size()) >= 1;
    const auto root = add_cell(entry.root, first_odd, entry.cell, owner);
    if (entry.packed && !entry.clock) {
      pack_tree(root, entry.cell, entry.sinks.size(),
                [&](size_t i) { return entry.sinks[i]; });
      continue;
    }
    jobs.push_back({root, 0, entry.sinks.size(), first_odd});
    while (!jobs.empty()) {
      const auto job = jobs.back();
      jobs.pop_back();
      const size_t count = job.last - job.first;
      if (count <= max_fanout && !job.odd) {
        for (size_t i = job.first; i < job.last; ++i) {
          job.source.connect_sink(entry.sinks[i]);
        }
        continue;
      }
      const size_t branches = count <= max_fanout ? 1 : branches_of(count);
      size_t at = job.first;
      if (!job.odd && count > max_fanout) {
        // The slots the branches leave free take the most critical loads, a
        // level up: the rest only fit better.
        for (const auto end = at + (max_fanout - branches); at < end; ++at) {
          job.source.connect_sink(entry.sinks[at]);
        }
      }
      for (size_t b = 0; b < branches; ++b) {
        const size_t share = 1 + (job.last - at - 1) / (branches - b);
        if (share == 1 && !job.odd) {
          job.source.connect_sink(entry.sinks[at]);
        } else {
          const bool inverting =
              job.odd || (use_pairs && levels_below(share) >= 1);
          jobs.push_back({add_cell(job.source, inverting, entry.cell), at,
                          at + share, job.odd != inverting});
        }
        at += share;
      }
    }
  }
  // The driver trees: buffers only (a use may be a port, whose polarity the
  // parent reads), each level packing the uses into the fewest branches that
  // fit the cap, the heaviest use first into the lightest branch.
  struct Pack {
    hhds::Pin_class source;
    std::vector<Use> uses;
    uint64_t budget =
        0; // the root: the most branches it may keep; below it the cap
  };
  std::vector<Pack> packs;
  for (auto &[key, tree] : drivers) {
    if (tree.plan_loads <= tree.room()) {
      continue;
    }
    max_fanout = tree.cap;
    if (tree.clock) {
      tree.cell = clock_buffer;
    }
    ++stats.drivers;
    for (const auto &use : tree.uses) {
      use.sink.del_sink(tree.root);
    }
    auto budget = tree.room();
    if (!tree.direct.empty()) {
      const auto beside =
          std::ranges::stable_partition(tree.uses, [&](const Use &use) {
            return !tree.direct.contains(key_of(use.sink));
          });
      for (const auto &use : beside) {
        tree.root.connect_sink(use.sink);
      }
      budget -= std::min<uint64_t>(budget - 1, beside.size());
      tree.uses.erase(beside.begin(), beside.end());
    }
    // A port carrying multiple loads consumes a weighted budget. Keep the
    // hierarchical packer for those uses and for roots sharing an upstream cap.
    if (tree.packed && budget == max_fanout &&
        std::ranges::all_of(tree.uses,
                            [](const Use &use) { return use.weight == 1; })) {
      std::stable_sort(tree.uses.begin(), tree.uses.end(),
                       [&](const Use &a, const Use &b) {
                         return slack(a.sink) < slack(b.sink);
                       });
      pack_tree(tree.root, tree.cell, tree.uses.size(),
                [&](size_t i) { return tree.uses[i].sink; });
      continue;
    }
    if (const size_t count = tree.uses.size();
        tree.levels && std::ranges::all_of(tree.uses, [](const Use &use) {
          return use.weight == 1;
        })) {
      // The cells of the plan, counted from the leaves up. Split from the root
      // down, every branch would round up its own leaves. The loads keep the
      // order of the netlist: all leaves are equally deep, and neighbors there
      // are likely neighbors on the die.
      std::vector<size_t> levels{1 + (count - 1) / max_fanout};
      while (levels.size() < tree.levels || levels.back() > budget) {
        levels.push_back(1 + (levels.back() - 1) / max_fanout);
      }
      std::vector<hhds::Pin_class> parents{tree.root};
      for (const auto cells_of_level : std::views::reverse(levels)) {
        std::vector<hhds::Pin_class> next;
        for (size_t i = 0; i < cells_of_level; ++i) {
          next.push_back(add_cell(parents[i * parents.size() / cells_of_level],
                                  false, tree.cell));
        }
        parents = std::move(next);
      }
      for (size_t i = 0; i < count; ++i) {
        parents[i * parents.size() / count].connect_sink(tree.uses[i].sink);
      }
      continue;
    }
    std::stable_sort(
        tree.uses.begin(), tree.uses.end(),
        [](const Use &a, const Use &b) { return a.weight > b.weight; });
    packs.push_back({tree.root, std::move(tree.uses), budget});
    while (!packs.empty()) {
      auto pack = std::move(packs.back());
      packs.pop_back();
      uint64_t total = 0;
      for (const auto &use : pack.uses) {
        total += use.weight;
      }
      const uint64_t room = pack.budget != 0 ? pack.budget : max_fanout;
      if (total <= room || pack.uses.size() < 2) {
        for (const auto &use : pack.uses) {
          pack.source.connect_sink(use.sink);
        }
        continue;
      }
      const size_t count = std::max<size_t>(
          std::min<uint64_t>(2, room),
          std::min<size_t>(
              {static_cast<size_t>(room), pack.uses.size(),
               static_cast<size_t>((total + max_fanout - 1) / max_fanout)}));
      // The slots the branches leave free take the most critical uses, a level
      // up.
      if (room > count) {
        std::vector<size_t> urgent;
        for (size_t u = 0; u < pack.uses.size(); ++u) {
          if (pack.uses[u].weight <= room - count &&
              std::isfinite(slack(pack.uses[u].sink))) {
            urgent.push_back(u);
          }
        }
        std::stable_sort(urgent.begin(), urgent.end(), [&](size_t a, size_t b) {
          if (!distribution.empty() && pack.source == tree.root) {
            const bool left = distribution.contains(key_of(pack.uses[a].sink));
            const bool right = distribution.contains(key_of(pack.uses[b].sink));
            if (left != right) {
              return left;
            }
          }
          return slack(pack.uses[a].sink) < slack(pack.uses[b].sink);
        });
        std::vector<bool> taken(pack.uses.size());
        uint64_t free = room - count;
        for (const auto u : urgent) {
          if (pack.uses[u].weight <= free) {
            free -= pack.uses[u].weight;
            taken[u] = true;
            pack.source.connect_sink(pack.uses[u].sink);
          }
        }
        std::vector<Use> rest;
        for (size_t u = 0; u < pack.uses.size(); ++u) {
          if (!taken[u]) {
            rest.push_back(pack.uses[u]);
          }
        }
        pack.uses = std::move(rest);
      }
      std::vector<std::vector<Use>> branches(count);
      std::vector<uint64_t> load(count, 0);
      for (const auto &use : pack.uses) { // sorted heaviest first, and a subset
                                          // of a sorted list stays sorted
        const auto b = static_cast<size_t>(
            std::min_element(load.begin(), load.end()) - load.begin());
        branches[b].push_back(use);
        load[b] += use.weight;
      }
      for (auto &branch : branches) {
        if (branch.size() == 1 && branch.front().weight <= 1) {
          pack.source.connect_sink(
              branch.front()
                  .sink); // a buffer in front of one load isolates nothing
        } else if (!branch.empty()) {
          packs.push_back(
              {add_cell(pack.source, false, tree.cell), std::move(branch), 0});
        }
      }
    }
  }
  for (const auto &[key, shield] : shields) {
    std::vector<hhds::Pin_class> sinks;
    for (const auto &edge : shield.root.out_edges()) {
      if (!shield.direct.contains(key_of(edge.sink))) {
        sinks.push_back(edge.sink);
      }
    }
    if (sinks.empty() || (sinks.size() < 2 && !options.color_edges)) {
      continue;
    }
    for (const auto &sink : sinks) {
      sink.del_sink(shield.root);
    }
    auto first = add_cell(shield.root, false, shield.cell);
    for (const auto &sink : sinks) {
      first.connect_sink(sink);
    }
  }
  // The buffers of the output ports, on whatever drives each port by now.
  for (const auto &[name, bits] : outputs) {
    auto &graph = *io->get_graph();
    auto port = graph.get_output_pin(name);
    const auto from = port.get_driver_pin();
    int width = 1;
    for (const auto &decl : io->get_output_pin_decls()) {
      if (decl.name == name) {
        width = std::max<int>(1, static_cast<int>(decl.bits));
      }
    }
    const auto value = with_bits(
        graph, from, width, bits,
        [&](int bit, const auto &take, uint32_t gate) {
          const auto &type = cells.cells().type(gate);
          const auto decl = synth::declare_cell(library, type);
          auto node = gu::create_typed_node(graph, Ntype_op::Sub);
          node.set_subnode(decl.io);
          if (const auto owner = gu::node_color_of(from.get_master_node());
              owner != 0) {
            gu::set_color(node, owner);
          }
          node.attr(hhds::attrs::name).set(std::format("xo_{}_{}", name, bit));
          take().connect_sink(node.create_sink_pin(decl.input_names.front()));
          auto output = node.create_driver_pin(decl.output_name);
          gu::set_ubits(output, 1);
          stats.tree_area += type.area;
          ++stats.outputs;
          return output;
        });
    port.del_sink(from);
    value.connect_sink(port);
  }
  // The clock pins of a memory that read one net read it from one cell again:
  // the one a tree moved a clock pin to (the pins a tree did not take still
  // read the net's driver), else the first.
  for (const auto &[key, held] : memories) {
    const auto &[memory, from] = held;
    hhds::Pin_class clock;
    for (const auto &pin : memory.inp_sorted_pins()) {
      const auto driver = pin.get_driver_pin();
      if (memory_clock(pin) && !driver.is_invalid() && !driver.is_const() &&
          (clock.is_invalid() || key_of(clock) == from)) {
        clock = driver;
      }
    }
    for (const auto &pin : memory.inp_sorted_pins()) {
      const auto driver = pin.get_driver_pin();
      if (!memory_clock(pin) || driver.is_invalid() || driver.is_const()) {
        continue;
      }
      if (key_of(driver) != key_of(clock)) {
        pin.del_sink(driver);
        clock.connect_sink(pin);
      }
    }
  }
  if (options.realize) {
    fast::clear_tree_plan(library); // the trees are cells now
  }
  return stats;
}

} // namespace livehd::tmap
