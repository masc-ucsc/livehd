// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_fanout.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "cell.hpp"
#include "cell_netlist.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {
namespace {
namespace fast = timing::fast;
namespace gu   = livehd::graph_util;

constexpr uint32_t kNone = fast::no_index;
// The delay model of the trees inside a region (pass/synth/fanout_trees.cpp): a cell's delay is a line over its load,
// a load counts kSlew times for the slower edge it leaves its readers, and a buffer must gain kMinGain of its own
// unloaded delay.
constexpr float kSlew    = 1.5F;
constexpr float kMinGain = 0.5F;

using Key = std::pair<hhds::Gid, uint64_t>;  // a definition pin

Key key_of(const hhds::Pin_class& pin) {
  const auto index = pin.get_definition_index();
  return {index.gid, static_cast<uint64_t>(index.value)};
}

// The loads behind one entry of a region, in the order the binding lists them.
struct Entry {
  hhds::Pin_class              root;
  std::vector<hhds::Pin_class> sinks;
};

// A use of a driver pin in its own region, and the loads of the design it stands for: one for a cell next to the
// driver, the loads outside the region it carries for a port or wiring use.
struct Use {
  hhds::Pin_class sink;
  uint32_t weight = 1;
};
struct Driver_tree {
  hhds::Pin_class root;
  std::vector<Use> uses;
  uint64_t total = 0;
};

// The tree buffer (or, `inverting`, the tree inverter): the smallest one that drives a full stage of loads at near the
// best delay (the rule of synth::Cell_library::select_fanout_buffer), else the smallest one of an untimed library.
std::optional<uint32_t> tree_cell(const Match_library& cells, uint32_t max_fanout, bool inverting) {
  const auto&                             types   = cells.cells();
  const float                             load    = cells.reference_load_ff() * 0.25F * static_cast<float>(max_fanout);
  float                                   fastest = std::numeric_limits<float>::infinity();
  std::vector<std::pair<uint32_t, float>> timed;
  std::optional<uint32_t>                 smallest, choice;
  for (uint32_t id = 0; id < cells.size(); ++id) {
    if (inverting ? !types.is_inverter(id) : !types.is_identity(id)) {
      continue;
    }
    if (!smallest || types.type(id).area < types.type(*smallest).area) {
      smallest = id;
    }
    const auto& gate = cells.gate(id);
    if (!cells.timed() || gate.arcs[0].delay.empty()) {
      continue;
    }
    if (const float delay = gate.loaded_delay(0, cells.reference_slew_ps(), load); std::isfinite(delay) && delay >= 0) {
      timed.emplace_back(id, delay);
      fastest = std::min(fastest, delay);
    }
  }
  for (const auto& [id, delay] : timed) {
    if (delay <= 1.2F * fastest && (!choice || types.type(id).area < types.type(*choice).area)) {
      choice = id;
    }
  }
  return choice ? choice : smallest;
}
}  // namespace

Design_fanout_stats bound_design_fanout(hhds::GraphLibrary& library, std::string_view top, const fast::Report_inputs& inputs, const Match_library& cells,
                                        uint32_t max_fanout) {
  Design_fanout_stats stats;
  if (max_fanout < 2) {
    return stats;
  }
  const auto buffer = tree_cell(cells, max_fanout, false);
  if (!buffer) {
    return stats;
  }
  // A mapper cell's delay as a line over its load.
  const float typical_ff = cells.reference_load_ff() * 0.25F;
  struct Line {
    float unloaded = 0, slope = 0;
  };
  const auto line_of = [&](uint32_t gate) -> std::optional<Line> {
    const auto& g = cells.gate(gate);
    if (!cells.timed() || g.pins == 0 || g.arcs[0].delay.empty()) {
      return std::nullopt;
    }
    const float load = typical_ff * static_cast<float>(max_fanout);
    const float unloaded = g.loaded_delay(0, cells.reference_slew_ps(), 0), loaded = g.loaded_delay(0, cells.reference_slew_ps(), load);
    if (!std::isfinite(unloaded) || !std::isfinite(loaded) || !(loaded > unloaded)) {
      return std::nullopt;
    }
    return Line{unloaded, (loaded - unloaded) / load};
  };
  const auto buffer_line = line_of(*buffer);
  // Buffers and inverters are one family of tree cells. Two levels of a tree are a pair of inverter levels when the
  // library's inverter drives a full stage of loads faster than its buffer does (a buffer is two stages inside); a
  // level left over, and an entry of one level, is a buffer. Every load is behind an even number of inverters.
  const auto inverter = tree_cell(cells, max_fanout, true);
  bool pairs = false;
  if (inverter && buffer_line) {
    if (const auto line = line_of(*inverter)) {
      const float stage = typical_ff * static_cast<float>(max_fanout);
      pairs = line->unloaded + kSlew * line->slope * stage < buffer_line->unloaded + kSlew * buffer_line->slope * stage;
    }
  }
  const auto io = library.find_io(top);
  if (!io || !io->get_graph()) {
    throw std::runtime_error(std::format("design fanout: no module {}", top));
  }
  // Entries by definition pin: the occurrences of a region share them, and the order is the same in every run.
  std::map<Key, Entry> entries;
  std::map<Key, Driver_tree> drivers;  // nets still over the cap after the entries, by driver pin
  {
    fast::Synth_timing session(*io->get_graph(), inputs);
    const auto&        bound   = session.bound();
    const auto&        netlist = *bound.netlist;
    std::set<Key>      listed;  // sinks already in an entry (a second occurrence of their region)
    // The mapper's cell behind every type of the binding, and its delay as a line over its load.
    const auto&           types = netlist.types();
    std::vector<uint32_t> gate_of(types.types(), kNone);
    for (uint32_t gate = 0; gate < cells.size(); ++gate) {
      if (const auto type = types.find(cells.gate(gate).name); type != kNone) {
        gate_of[type] = gate;
      }
    }
    const float buffer_ff   = cells.gate(*buffer).cap[0];
    const auto  pin_ff      = [&](uint32_t sink) {
      const auto gate = gate_of[netlist.type_of(netlist.cell_of(sink))];
      if (gate == kNone) {
        return typical_ff;  // a register, a macro
      }
      const auto& pins = cells.cells().type(gate).inputs;
      const auto  at   = std::find(pins.begin(), pins.end(), netlist.pin_type(sink).name);
      return at == pins.end() ? typical_ff : cells.gate(gate).cap[static_cast<size_t>(at - pins.begin())];
    };
    // Of one net: the entry of each load outside the driver's region, per occurrence of that region.
    struct Behind {
      Key             key;
      uint32_t        context;
      hhds::Pin_class from, pin;
      float           ff;
    };
    std::vector<Behind>                               found;
    std::vector<std::pair<Key, uint32_t>>             behind;
    std::map<std::pair<Key, uint32_t>, std::pair<size_t, float>> shares;  // of one net: loads and capacitance per entry
    std::set<Key> local;                                                  // of one net: the sink pins of the cells next to the driver
    for (uint32_t net = 0; net < netlist.nets(); ++net) {
      const auto driver = netlist.driver_of(net);
      const auto sinks  = netlist.sinks_of(net);
      const bool wide   = sinks.size() > max_fanout;
      if (driver == kNone || sinks.size() < 2 || (!wide && !buffer_line)) {
        continue;
      }
      const auto& driver_node = bound.cell_node[netlist.cell_of(driver)];
      if (driver_node.is_invalid()) {
        continue;  // a primary input
      }
      bool clock = false;
      for (const auto sink : sinks) {
        clock |= netlist.pin_type(sink).clock;
      }
      if (clock) {
        continue;
      }
      const auto driver_key = key_of(driver_node.get_driver_pin(netlist.pin_type(driver).name));
      size_t     direct     = 0;  // loads the driver keeps: next to it, or a port of the design
      size_t beside = 0;          // of those, the cells next to it
      float      total_ff   = 0;
      behind.clear();
      found.clear();
      local.clear();
      for (const auto sink : sinks) {
        const auto  cell = netlist.cell_of(sink);
        const auto& node = bound.cell_node[cell];
        if (node.is_invalid()) {
          ++direct;
          continue;
        }
        const float ff = pin_ff(sink);
        total_ff += ff;
        const auto pin  = node.get_sink_pin(netlist.pin_type(sink).name);
        const auto from = pin.get_driver_pin();
        if (from.is_invalid() || key_of(from) == driver_key) {
          ++direct;
          if (!from.is_invalid()) {
            ++beside;
            local.insert(key_of(pin));
          }
          continue;
        }
        const auto key = key_of(from);
        behind.emplace_back(key, bound.cell_context[cell]);
        found.push_back({key, bound.cell_context[cell], from, pin, ff});
      }
      if (behind.empty()) {
        continue;
      }
      if (!wide) {
        // Under the cap: a buffer at each entry of two loads or more, when the driver is too weak for what it carries.
        // The region that holds the loads could not tell: it does not see the driver.
        const auto gate = gate_of[netlist.type_of(netlist.cell_of(driver))];
        const auto line = gate == kNone ? std::nullopt : line_of(gate);
        if (!line) {
          continue;
        }
        shares.clear();
        for (const auto& load : found) {
          auto& share = shares[{load.key, load.context}];
          ++share.first;
          share.second += load.ff;
        }
        float kept_ff = total_ff, worst = 0;
        for (const auto& [entry, share] : shares) {
          if (share.first >= 2) {
            kept_ff += buffer_ff - share.second;
            worst    = std::max(worst, buffer_line->unloaded + kSlew * buffer_line->slope * share.second);
          }
        }
        if (!(kSlew * line->slope * (total_ff - kept_ff) - worst >= kMinGain * buffer_line->unloaded)) {
          continue;
        }
        ++stats.weak;
      }
      for (const auto& load : found) {
        if (listed.insert(key_of(load.pin)).second) {
          auto& entry = entries[load.key];
          entry.root  = load.from;
          entry.sinks.push_back(load.pin);
        }
      }
      if (!wide) {
        continue;
      }
      ++stats.nets;
      // What the driver sees afterwards: its own loads and one pin per entry (an entry of one load keeps that load).
      std::sort(behind.begin(), behind.end());
      behind.erase(std::unique(behind.begin(), behind.end()), behind.end());
      if (direct + behind.size() <= max_fanout) {
        continue;
      }
      // Still over: the net leaves the driver's region through ports or wiring that the parent then deals out to the
      // regions (one port bit per reader, a bus that repeats the net). Those uses are in the driver's region, so the
      // tree goes there: each use stands for its share of the pins left outside, spread evenly over the uses that are
      // not a cell next to the driver (which use reaches which reader is the parent's wiring, not seen here).
      const auto root = driver_node.get_driver_pin(netlist.pin_type(driver).name);
      Driver_tree tree{root, {}, 0};
      size_t wiring = 0;
      for (const auto& edge : root.out_edges()) {
        const bool cell = local.contains(key_of(edge.sink));
        wiring += cell ? 0U : 1U;
        tree.uses.push_back({edge.sink, cell ? 1U : 0U});
      }
      const size_t outside = direct - beside + behind.size();
      bool left = wiring == 0 || tree.uses.size() < 2;
      if (!left) {
        const auto share = static_cast<uint32_t>(std::max<size_t>(1, (outside + wiring - 1) / wiring));
        for (auto& use : tree.uses) {
          use.weight = use.weight == 0 ? share : use.weight;
          tree.total += use.weight;
        }
        left = share > max_fanout;  // one use alone carries more than the cap: the parent's wiring must split it
        auto [at, fresh] = drivers.try_emplace(driver_key, std::move(tree));
        if (!fresh && at->second.total < tree.total) {
          at->second = std::move(tree);  // another occurrence of the region: the one with the most loads decides
        }
      }
      if (left) {
        ++stats.over;
      }
    }
  }  // the session is gone before the graphs change

  // The decl of each kind is taken on its first cell: a design without one leaves no unused decl in the library.
  std::optional<synth::Cell_decl> decls[2];
  const auto add_cell = [&](const hhds::Pin_class& source, bool inverting) {
    auto& decl = decls[inverting ? 1 : 0];
    if (!decl) {
      decl = synth::declare_cell(library, cells.cells().type(inverting ? *inverter : *buffer));
    }
    auto node = gu::create_typed_node(*source.get_graph(), Ntype_op::Sub);
    node.set_subnode(decl->io);
    node.attr(hhds::attrs::name).set(std::format("xf{}_{}", stats.buffers, decl->name));
    source.connect_sink(node.create_sink_pin(decl->input_names.front()));
    auto output = node.create_driver_pin(decl->output_name);
    gu::set_bits(output, 1);
    gu::set_unsign(output);
    ++stats.buffers;
    stats.inverters += inverting ? 1U : 0U;
    return output;
  };
  // Each level deals its loads out evenly over the fewest branches that fit the cap.
  const auto branches_of = [&](size_t count) { return std::min<size_t>(max_fanout, 1 + (count - 1) / max_fanout); };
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
    size_t          first, last;
    bool odd;  // `source` carries the complement of the net
  };
  std::vector<Job> jobs;
  for (auto& [key, entry] : entries) {
    if (entry.sinks.size() < 2) {
      continue;  // a buffer in front of one load isolates nothing
    }
    ++stats.entries;
    for (const auto& sink : entry.sinks) {
      sink.del_sink(entry.root);
    }
    // One cell at the entry, and under it a balanced tree. A cell with a level still to come below it is an inverter
    // when the library favors pairs (the level below then is one too); a cell under an inverted source always is.
    const bool first_odd = pairs && levels_below(entry.sinks.size()) >= 1;
    jobs.push_back({add_cell(entry.root, first_odd), 0, entry.sinks.size(), first_odd});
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
      size_t       at       = job.first;
      for (size_t b = 0; b < branches; ++b) {
        const size_t share = 1 + (job.last - at - 1) / (branches - b);
        if (share == 1 && !job.odd) {
          job.source.connect_sink(entry.sinks[at]);
        } else {
          const bool inverting = job.odd || (pairs && levels_below(share) >= 1);
          jobs.push_back({add_cell(job.source, inverting), at, at + share, job.odd != inverting});
        }
        at += share;
      }
    }
  }
  // The driver trees: buffers only (a use may be a port, whose polarity the parent reads), each level packing the
  // uses into the fewest branches that fit the cap, the heaviest use first into the lightest branch.
  struct Pack {
    hhds::Pin_class source;
    std::vector<Use> uses;
  };
  std::vector<Pack> packs;
  for (auto& [key, tree] : drivers) {
    if (tree.total <= max_fanout) {
      continue;
    }
    ++stats.drivers;
    for (const auto& use : tree.uses) {
      use.sink.del_sink(tree.root);
    }
    std::stable_sort(tree.uses.begin(), tree.uses.end(), [](const Use& a, const Use& b) { return a.weight > b.weight; });
    packs.push_back({tree.root, std::move(tree.uses)});
    while (!packs.empty()) {
      auto pack = std::move(packs.back());
      packs.pop_back();
      uint64_t total = 0;
      for (const auto& use : pack.uses) {
        total += use.weight;
      }
      if (total <= max_fanout || pack.uses.size() < 2) {
        for (const auto& use : pack.uses) {
          pack.source.connect_sink(use.sink);
        }
        continue;
      }
      const size_t count = std::max<size_t>(2, std::min<size_t>({max_fanout, pack.uses.size(), static_cast<size_t>((total + max_fanout - 1) / max_fanout)}));
      std::vector<std::vector<Use>> branches(count);
      std::vector<uint64_t> load(count, 0);
      for (const auto& use : pack.uses) {  // sorted heaviest first, and a subset of a sorted list stays sorted
        const auto b = static_cast<size_t>(std::min_element(load.begin(), load.end()) - load.begin());
        branches[b].push_back(use);
        load[b] += use.weight;
      }
      for (auto& branch : branches) {
        if (branch.size() == 1) {
          pack.source.connect_sink(branch.front().sink);  // a buffer in front of one use isolates nothing
        } else if (!branch.empty()) {
          packs.push_back({add_cell(pack.source, false), std::move(branch)});
        }
      }
    }
  }
  return stats;
}

}  // namespace livehd::tmap
