// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "pcrs.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "attrs.hpp"
#include "core/hash_util.hpp"
#include "node_util.hpp"
#include "pass/liberty/liberty_dff.hpp"
#include "pass/liberty/timing_model.hpp"
#include "pass/route/route_tech.hpp"
#include "rapidjson/document.h"

namespace livehd::pcrs {
namespace {
namespace gu = graph_util;
using Node = hhds::Node_class;
using Pin = hhds::Pin_class;
using Key = std::pair<uint64_t, uint64_t>;

constexpr std::string_view kPrefix = "__pcrs_rst";

Key key_of(const Pin& pin) { return {pin.get_master_node().get_debug_nid(), pin.get_port_id()}; }
Key key_of(const Node& node) { return {node.get_debug_nid(), 0}; }

// The cells the pass reads and mints. Everything is resolved by master (Liberty cell) name.
struct Lib {
  const physical::Technology& tech;
  const routing::Row_pin_access access;
  std::map<std::string, const liberty::Comb_cell*> buffers, inverters;
  // Identity buffers and inverters of the Liberty that the pass does not take as transit (a physical barrier, or no placeable
  // LEF cell with those pins): a netlist that uses one keeps it as an opaque sink, and the report says why.
  struct Excluded {
    std::string input, output, reason;
  };
  std::map<std::string, Excluded> excluded;
  std::map<std::string, const liberty::Dff_cell*> flops, async_flops;
  std::map<std::string, const liberty::Icg_cell*> icgs;
  const liberty::Comb_cell* buffer = nullptr;    // smallest identity buffer
  const liberty::Comb_cell* inverter = nullptr;  // smallest inverter
  const liberty::Dff_cell* flop = nullptr;       // smallest plain posedge flop
  // The cells with the pins of each of those three, by rising output capacitance limit: [0] is the cell above, the
  // rest are what a heavier load gets. One entry when the Liberty states no limit.
  std::vector<const liberty::Comb_cell*> buffer_sizes, inverter_sizes;
  std::vector<std::pair<const liberty::Dff_cell*, double>> flop_sizes;  // with the Q pin's limit in fF (0: unstated)
  // The Q pin's drive estimate of every flop size: resistance (ohm) and max_transition (ps, 0: unstated).
  std::map<std::string, std::pair<double, double>, std::less<>> flop_drive;

  bool placeable(const std::string& name, std::initializer_list<const std::string*> pins) const {
    const auto macro = tech.macros.find(name);
    if (macro == tech.macros.end() || !macro->second.klass.starts_with("CORE")) {
      return false;
    }
    std::vector<std::string_view> names;
    for (const auto* pin : pins) {
      names.emplace_back(*pin);
    }
    return access.allows(macro->second, names);
  }

  Lib(const physical::Technology& t, const liberty::Cell_library& cells, const Stage_ties* ties, std::string_view route_layers)
      : tech(t), access(t, route_layers) {
    const auto smaller
        = [](const liberty::Comb_cell* a, const liberty::Comb_cell* b) { return !b || a->area < b->area || (a->area == b->area && a->name < b->name); };
    for (const auto& cell : cells.combinational) {
      if (cell.inputs.size() != 1) {
        continue;
      }
      if (cell.physical_barrier || !placeable(cell.name, {&cell.inputs.front(), &cell.output})) {
        const auto truth = liberty::cell_truth(cell);
        if (truth == uint64_t{0xaaaaaaaaaaaaaaaa} || truth == uint64_t{0x5555555555555555}) {
          excluded[cell.name] = {cell.inputs.front(), cell.output, cell.physical_barrier ? "a physical barrier cell" : "no placeable LEF cell with its pins"};
        }
        continue;
      }
      const auto truth = liberty::cell_truth(cell);
      if (truth == uint64_t{0xaaaaaaaaaaaaaaaa}) {
        buffers[cell.name] = &cell;
        buffer = smaller(&cell, buffer) ? &cell : buffer;
      } else if (truth == uint64_t{0x5555555555555555}) {
        inverters[cell.name] = &cell;
        inverter = smaller(&cell, inverter) ? &cell : inverter;
      }
    }
    const auto consider_stage = [&](const liberty::Dff_cell& cell) {
      if (cell.latch || !placeable(cell.name, {&cell.d_pin, &cell.clk_pin, &cell.q_pin})) {
        return;
      }
      flops[cell.name] = &cell;
      const auto rank = [](const auto& c) { return std::tie(c.area, c.n_out, c.q_inverted, c.name); };
      if (!flop || rank(cell) < rank(*flop)) {
        flop = &cell;
      }
    };
    for (const auto& cell : cells.dffs) {
      consider_stage(cell);
    }
    const bool need_async_stage = !flop && ties;
    for (const auto& cell : cells.async_dffs) {
      if (cell.latch) {
        continue;
      }
      async_flops[cell.name] = &cell;
      const auto can_disable = [&](bool value) {
        const auto& pin = cell.reset_pin(value);
        return pin.empty() || (need_async_stage && (*ties)[cell.reset_low(value)].io && placeable(cell.name, {&pin}));
      };
      if (need_async_stage && can_disable(false) && can_disable(true)) {
        consider_stage(cell);
      }
    }
    for (const auto& icg : cells.icgs) {
      icgs[icg.name] = &icg;
    }
    const auto family = [](const auto& all, const liberty::Comb_cell* base) {
      std::vector<const liberty::Comb_cell*> sizes;
      if (!base) {
        return sizes;
      }
      sizes.push_back(base);
      if (!base->max_capacitance_ff) {
        return sizes;
      }
      std::vector<const liberty::Comb_cell*> stronger;
      for (const auto& [name, cell] : all) {
        if (cell != base && cell->inputs == base->inputs && cell->output == base->output && cell->max_capacitance_ff
            && *cell->max_capacitance_ff > *base->max_capacitance_ff) {
          stronger.push_back(cell);
        }
      }
      std::ranges::sort(stronger, [](const auto* a, const auto* b) {
        return std::tuple(*a->max_capacitance_ff, a->area, a->name) < std::tuple(*b->max_capacitance_ff, b->area, b->name);
      });
      for (const auto* cell : stronger) {
        if (*cell->max_capacitance_ff > *sizes.back()->max_capacitance_ff) {
          sizes.push_back(cell);
        }
      }
      return sizes;
    };
    buffer_sizes = family(buffers, buffer);
    inverter_sizes = family(inverters, inverter);
    if (flop) {
      const auto limit = [&](const liberty::Dff_cell& cell) {
        for (const auto& drive : cells.drives) {
          if (drive.name == cell.name && drive.output == cell.q_pin) {
            return drive.max_capacitance_ff.value_or(0);
          }
        }
        return 0.0;
      };
      flop_sizes.emplace_back(flop, limit(*flop));
      std::vector<std::pair<const liberty::Dff_cell*, double>> stronger;
      for (const auto& [name, cell] : flops) {
        if (cell != flop && cell->d_pin == flop->d_pin && cell->clk_pin == flop->clk_pin && cell->q_pin == flop->q_pin && cell->q_inverted == flop->q_inverted
            && cell->n_out == flop->n_out && flop_sizes.front().second > 0 && limit(*cell) > flop_sizes.front().second) {
          stronger.emplace_back(cell, limit(*cell));
        }
      }
      std::ranges::sort(stronger, [](const auto& a, const auto& b) {
        return std::tuple(a.second, a.first->area, a.first->name) < std::tuple(b.second, b.first->area, b.first->name);
      });
      for (const auto& entry : stronger) {
        if (entry.second > flop_sizes.back().second) {
          flop_sizes.push_back(entry);
        }
      }
      for (const auto& [cell, cap] : flop_sizes) {
        for (const auto& drive : cells.drives) {
          if (drive.name == cell->name && drive.output == cell->q_pin) {
            flop_drive[cell->name] = {drive.resistance_ohm, drive.max_transition_ps.value_or(0)};
            break;
          }
        }
      }
    }
  }
};

std::string master_name(const Node& node) {
  const auto io = node.get_subnode_io();
  return io ? std::string(io->get_name()) : std::string{};
}

bool is_core_cell(const Lib& lib, const Node& node) {
  const auto io = node.get_subnode_io();
  if (!io) {
    return false;
  }
  const auto macro = lib.tech.macros.find(std::string(io->get_name()));
  return macro != lib.tech.macros.end() && macro->second.klass.starts_with("CORE");
}

bool minted(const Node& node) {
  const auto name = std::string(node.get_name());
  return instance_leaf(name).starts_with(kPrefix);
}

// A cell that only moves a reset through: identity buffer, inverter, or a flop of this pass.
struct Transit {
  std::string input, output;
  bool inverting = false;
  bool wire = false;  // an adapter node with no cell: its one driver pin is port 0
};
// The signed-port adapter the flattener leaves on a one-bit signal (`sext(a, 1)`): no cell, no delay, and for the one-bit
// pins of the mapped cells behind it the same signal. A reset that crosses a hierarchy port carries one, and it used to
// stop the scan: everything behind it stayed one opaque sink.
bool unit_sext(const Node& node) {
  if (gu::type_op_of(node) != Ntype_op::Sext) {
    return false;
  }
  const auto pos = gu::get_driver_of_sink_name(node, "b");
  const auto src = gu::get_driver_of_sink_name(node, "a");
  return !pos.is_invalid() && pos.is_const() && gu::const_of(pos).is_just_i64() && gu::const_of(pos).to_just_i64() == 1 && !src.is_invalid()
         && gu::bits_of(src) == 1 && gu::bits_of(node.get_driver_pin(hhds::Port_id(0))) == 1;
}
Pin transit_sink(const Node& node, const Transit& t) { return t.wire ? gu::setup_sink_by_name(node, "a") : node.get_sink_pin(t.input); }
Pin transit_driver(const Node& node, const Transit& t) { return t.wire ? node.get_driver_pin(hhds::Port_id(0)) : node.get_driver_pin(t.output); }
std::optional<Transit> transit_of(const Lib& lib, const Node& node) {
  const auto name = master_name(node);
  if (name.empty()) {
    if (unit_sext(node)) {
      return Transit{"a", {}, false, true};
    }
    return std::nullopt;
  }
  if (const auto it = lib.buffers.find(name); it != lib.buffers.end()) {
    return Transit{it->second->inputs.front(), it->second->output, false};
  }
  if (const auto it = lib.inverters.find(name); it != lib.inverters.end()) {
    return Transit{it->second->inputs.front(), it->second->output, true};
  }
  if (const auto it = lib.flops.find(name); it != lib.flops.end() && minted(node)) {
    return Transit{it->second->d_pin, it->second->q_pin, it->second->q_inverted};
  }
  return std::nullopt;
}

Pin driver_of(const Node& node, const std::string& pin) {
  const auto sink = node.get_sink_pin(pin);
  if (sink.is_invalid()) {
    return {};
  }
  const auto drivers = sink.get_driver_pins();
  return drivers.size() == 1 ? drivers.front() : Pin{};
}

struct Leaf {
  Pin sink;
  bool negative = false;
};
struct Opaque_leaf {
  std::string name, reason;
  unsigned loads = 0;  // sink pins behind it, through buffers and inverters
};
struct Network {
  Pin head;
  std::vector<Opaque_leaf> opaque;
  std::vector<Leaf> leaves;
  std::vector<Node> dead;
  // Graph outputs found behind a transit cell: they go back on the head, behind one inverter when the chain inverted them.
  std::vector<Leaf> ports;
};

class Scanner {
public:
  Scanner(const Lib& lib) : lib_(lib) {}

  // A sink can be deleted-through when every load of the cell is a movable cell pin, another such cell, or a
  // graph output that can go back on the head: the block's interface keeps the undelayed reset, so it must see the
  // head's polarity. `negative` is the polarity at the cell's input (one driver per cell: one polarity per cell).
  bool transit_ok(const Node& node, bool negative) {
    const auto key = key_of(node);
    if (const auto it = ok_.find(key); it != ok_.end()) {
      return it->second;
    }
    ok_[key] = false;  // a loop is never transit
    const auto t = transit_of(lib_, node);
    bool ok = t.has_value();
    if (ok) {
      const auto out = transit_driver(node, *t);
      const bool inverted = negative != t->inverting;
      for (const auto& edge : out.out_edges()) {
        const auto sink = edge.sink;
        const auto next = sink.get_master_node();
        const auto nt = transit_of(lib_, next);
        const bool through = nt && sink.get_port_id() == transit_sink(next, *nt).get_port_id() && transit_ok(next, inverted);
        const bool leaf = is_core_cell(lib_, next) && sink.get_driver_pins().size() == 1;
        const bool port = next.is_output_node() && (!inverted || lib_.inverter) && sink.get_driver_pins().size() == 1;
        if (!through && !leaf && !port) {
          ok = false;
          if (nt && sink.get_port_id() == transit_sink(next, *nt).get_port_id()) {
            const auto inner = refused_.find(key_of(next));
            refused_[key] = "behind " + master_name(next) + ": " + (inner == refused_.end() ? std::string("refused") : inner->second);
          } else if (next.is_output_node()) {
            refused_[key] = "a graph output sees the inverted reset and the library has no inverter";
          } else if (!is_core_cell(lib_, next)) {
            refused_[key] = "load "
                            + (master_name(next).empty()
                                   ? "'" + std::string(next.get_name()) + "' (" + std::string(Ntype::get_name(gu::type_op_of(next))) + ", no cell master)"
                                   : master_name(next))
                            + " is not a core cell";
          } else if (sink.get_driver_pins().size() != 1) {
            refused_[key] = "a load pin has several drivers";
          } else if (next.is_output_node()) {
            refused_[key] = "a graph output sees the inverted reset";
          } else {
            refused_[key] = "load not supported";
          }
          break;
        }
      }
    }
    ok_[key] = ok;
    return ok;
  }

  void walk(const Pin& driver, bool negative, Network& net, bool below = false) {
    for (const auto& edge : driver.out_edges()) {
      const auto sink = edge.sink;
      const auto node = sink.get_master_node();
      const auto t = transit_of(lib_, node);
      if (t && sink.get_port_id() == transit_sink(node, *t).get_port_id() && transit_ok(node, negative)) {
        net.dead.push_back(node);
        walk(transit_driver(node, *t), negative != t->inverting, net, true);
      } else if (is_core_cell(lib_, node) && sink.get_driver_pins().size() == 1) {
        net.leaves.push_back({sink, negative});
        if (!t) {
          if (const auto skip = lib_.excluded.find(master_name(node)); skip != lib_.excluded.end()) {
            net.opaque.push_back(
                {std::string(node.get_name()), "master " + skip->first + " is " + skip->second.reason, loads_behind(node.get_driver_pin(skip->second.output))});
          }
        }
        if (t && sink.get_port_id() == transit_sink(node, *t).get_port_id()) {
          // A buffer or inverter that stays a plain sink: whatever it drives is not regrouped, and the fanout behind it
          // is not bounded by the tree. Say what stopped the walk.
          const auto why = refused_.find(key_of(node));
          net.opaque.push_back(
              {std::string(node.get_name()), why == refused_.end() ? std::string("refused") : why->second, loads_behind(transit_driver(node, *t))});
        }
      } else if (below && node.is_output_node()) {
        net.ports.push_back({sink, negative});
      }
    }
  }

  // The driver at the top of a chain of buffers/inverters/pass flops.
  Pin head_of(Pin driver) {
    for (int guard = 0; guard < 4096 && !driver.is_invalid(); ++guard) {
      const auto node = driver.get_master_node();
      const auto t = transit_of(lib_, node);
      if (!t || transit_driver(node, *t).get_port_id() != driver.get_port_id()) {
        break;
      }
      const auto sink_pin = transit_sink(node, *t);
      const auto drivers = sink_pin.get_driver_pins();
      const auto up = drivers.size() == 1 ? drivers.front() : Pin{};
      if (up.is_invalid() || up.is_const()) {
        break;
      }
      driver = up;
    }
    return driver;
  }

  // Sink pins behind a driver, through buffers and inverters (bounded: it is a diagnostic).
  unsigned loads_behind(const Pin& driver, unsigned depth = 0) {
    unsigned count = 0;
    for (const auto& edge : driver.out_edges()) {
      const auto node = edge.sink.get_master_node();
      const auto t = transit_of(lib_, node);
      if (t && depth < 8 && edge.sink.get_port_id() == transit_sink(node, *t).get_port_id()) {
        count += loads_behind(transit_driver(node, *t), depth + 1);
      } else {
        ++count;
      }
    }
    return count;
  }

private:
  const Lib& lib_;
  std::map<Key, bool> ok_;
  std::map<Key, std::string> refused_;
};

// The unconditional clock a flop is on: through integrated clock gates and identity buffers.
Pin root_clock(const Lib& lib, Pin driver) {
  for (int guard = 0; guard < 64 && !driver.is_invalid(); ++guard) {
    const auto node = driver.get_master_node();
    const auto name = master_name(node);
    Pin up;
    if (const auto it = lib.icgs.find(name); it != lib.icgs.end()) {
      up = driver_of(node, it->second->clk_pin);
    } else if (const auto b = lib.buffers.find(name); b != lib.buffers.end()) {
      up = driver_of(node, b->second->inputs.front());
    }
    if (up.is_invalid() || up.is_const()) {
      break;
    }
    driver = up;
  }
  return driver;
}

const liberty::Dff_cell* flop_of(const Lib& lib, const Node& node) {
  const auto name = master_name(node);
  if (const auto it = lib.flops.find(name); it != lib.flops.end()) {
    return it->second;
  }
  if (const auto it = lib.async_flops.find(name); it != lib.async_flops.end()) {
    return it->second;
  }
  return nullptr;
}

// Clock domain of a leaf: the flop's own clock, or the clock of the flops its logic feeds (the D pins
// within a few cells), by majority.
std::optional<Pin> leaf_clock(const Lib& lib, const Pin& sink) {
  const auto node = sink.get_master_node();
  if (const auto* flop = flop_of(lib, node)) {
    const auto clk = driver_of(node, flop->clk_pin);
    if (clk.is_invalid() || clk.is_const()) {
      return std::nullopt;
    }
    return root_clock(lib, clk);
  }
  std::map<Key, std::pair<Pin, unsigned>> votes;
  std::set<Key> seen{key_of(node)};
  std::vector<std::pair<Node, int>> work{
      {node, 0}
  };
  for (size_t i = 0; i < work.size(); ++i) {
    const auto [cell, depth] = work[i];
    for (const auto& out : cell.out_sorted_pins()) {
      for (const auto& edge : out.out_edges()) {
        const auto next = edge.sink.get_master_node();
        if (const auto* flop = flop_of(lib, next)) {
          if (edge.sink.get_port_id() == next.get_sink_pin(flop->d_pin).get_port_id()) {
            const auto clk = driver_of(next, flop->clk_pin);
            if (!clk.is_invalid() && !clk.is_const()) {
              const auto root = root_clock(lib, clk);
              auto& vote = votes[key_of(root)];
              vote.first = root;
              ++vote.second;
            }
          }
        } else if (depth < 4 && is_core_cell(lib, next) && seen.insert(key_of(next)).second) {
          work.push_back({next, depth + 1});
        }
      }
    }
  }
  const auto best = std::max_element(votes.begin(), votes.end(),
                                     [](const auto& a, const auto& b) { return std::tie(a.second.second, b.first) < std::tie(b.second.second, a.first); });
  if (best == votes.end()) {
    return std::nullopt;
  }
  return best->second.first;
}

// A graph input by its declared name, any other driver by its cell name and port id.
std::string pin_label(const hhds::Graph& graph, const Pin& pin) {
  const auto node = pin.get_master_node();
  if (node.is_input_node()) {
    for (const auto& decl : graph.get_io()->get_input_pin_decls()) {
      if (decl.port_id == pin.get_port_id()) {
        return std::string(decl.name);
      }
    }
  }
  return std::format("{}:{}", std::string(node.get_name()), static_cast<uint64_t>(pin.get_port_id()));
}

// Bisect into groups of at most `fanout` neighbours: split sizes are multiples of fanout, so only the last
// group of a run is short.
void cluster(std::vector<std::pair<Leaf, std::pair<double, double>>>& items, size_t lo, size_t hi, unsigned fanout, std::vector<std::vector<Leaf>>& groups) {
  const size_t n = hi - lo;
  if (n <= fanout) {
    std::vector<Leaf> group;
    for (size_t i = lo; i < hi; ++i) {
      group.push_back(items[i].first);
    }
    groups.push_back(std::move(group));
    return;
  }
  double min_x = 1e300, max_x = -1e300, min_y = 1e300, max_y = -1e300;
  for (size_t i = lo; i < hi; ++i) {
    min_x = std::min(min_x, items[i].second.first);
    max_x = std::max(max_x, items[i].second.first);
    min_y = std::min(min_y, items[i].second.second);
    max_y = std::max(max_y, items[i].second.second);
  }
  const bool by_x = (max_x - min_x) >= (max_y - min_y);
  const auto cmp = [by_x](const auto& a, const auto& b) {
    return by_x ? std::tie(a.second.first, a.second.second) < std::tie(b.second.first, b.second.second)
                : std::tie(a.second.second, a.second.first) < std::tie(b.second.second, b.second.first);
  };
  std::sort(items.begin() + lo, items.begin() + hi, cmp);
  const size_t groups_n = (n + fanout - 1) / fanout;
  const size_t left = std::max<size_t>(1, groups_n / 2) * fanout;
  cluster(items, lo, lo + left, fanout, groups);
  cluster(items, lo + left, hi, fanout, groups);
}

std::vector<std::vector<Leaf>> group_leaves(std::vector<Leaf> leaves, unsigned fanout, const Position_of& position_of) {
  std::vector<std::vector<Leaf>> groups;
  std::vector<std::pair<Leaf, std::pair<double, double>>> placed;
  if (position_of) {
    bool all = true;
    for (const auto& leaf : leaves) {
      const auto at = position_of(std::string(leaf.sink.get_master_node().get_name()));
      if (!at) {
        all = false;
        break;
      }
      placed.push_back({leaf, *at});
    }
    if (all && !placed.empty()) {
      cluster(placed, 0, placed.size(), fanout, groups);
      return groups;
    }
  }
  std::stable_sort(leaves.begin(), leaves.end(), [](const Leaf& a, const Leaf& b) {
    return std::pair(std::string(a.sink.get_master_node().get_name()), static_cast<uint64_t>(a.sink.get_port_id()))
           < std::pair(std::string(b.sink.get_master_node().get_name()), static_cast<uint64_t>(b.sink.get_port_id()));
  });
  for (size_t lo = 0; lo < leaves.size(); lo += fanout) {
    groups.emplace_back(leaves.begin() + lo, leaves.begin() + std::min(leaves.size(), lo + fanout));
  }
  return groups;
}

class Builder {
public:
  Builder(hhds::Graph& graph, const Lib& lib, const Options& options, Stats& stats) : graph_(graph), lib_(lib), options_(options), stats_(stats) {
    library_ = graph.get_io()->get_library();
    if (!lib.buffer->input_capacitance_ff.empty() && lib.buffer->input_capacitance_ff.front() > 0) {
      pin_ff_ = lib.buffer->input_capacitance_ff.front();
    }
    for (auto n : graph.body().nodes()) {
      if (const auto name = std::string(n.get_name()); name.find(kPrefix) != std::string::npos) {
        names_.insert(name);
      }
    }
  }

  struct Mark {
    size_t cells, pins;
  };
  Mark mark() const { return {minted_names_.size(), minted_pins_.size()}; }
  std::vector<std::string> cells_since(const Mark& m) const { return {minted_names_.begin() + m.cells, minted_names_.end()}; }
  std::vector<std::string> pins_since(const Mark& m) const { return {minted_pins_.begin() + m.pins, minted_pins_.end()}; }

  // The head serves every domain of its network, and each domain connects up to `fanout` loads to it (its first
  // flop level, or the sinks of a flat domain): with many small domains the head itself is the unbuffered net
  // (NVDLA partition_p: 214 loads over 60 gated-clock domains). Put them behind one buffer tree, neighbours
  // together. Buffers add no latency, so every domain keeps its depth.
  // Graph outputs that must see the reset inverted (the synthesized logic had an inverter between them and the head): one
  // inverter from the head serves all of them, so the block's interface keeps the undelayed reset in its own polarity.
  void serve_inverted_ports(const Pin& head, const std::vector<Pin>& ports) {
    if (ports.empty() || !lib_.inverter) {
      return;
    }
    const auto& master = lib_.inverter_sizes.empty() ? *lib_.inverter : *lib_.inverter_sizes.front();
    auto inv = mint(identity_io(library_, master), head.get_master_node(), "p", 0, identity_of(ports));
    auto out = inv.create_driver_pin(master.output);
    gu::set_bits(out, 1);
    inv.create_sink_pin(master.inputs.front()).connect_driver(head);
    for (auto port : ports) {
      port.connect_driver(out);
    }
  }
  void cap_head(const Pin& head, const Position_of& position_of, Domain_stats& domain) {
    position_of_ = &position_of;
    std::vector<Leaf> loads;
    std::vector<Pin> pins;
    for (const auto& edge : head.out_edges()) {
      const auto sink = edge.sink;
      if (is_core_cell(lib_, sink.get_master_node()) && sink.get_driver_pins().size() == 1) {
        loads.push_back({sink, false});
        pins.push_back(sink);
      }
    }
    // The head is a design cell this pass does not size: what the smallest buffer would carry is all it is given.
    const double comfortable = comfort(lib_.buffer_sizes.front()->max_capacitance_ff);
    Box spread;
    if (loads.size() <= options_.fanout && load_of(pins, spread) <= comfortable) {
      return;
    }
    const Position_of where = [&](std::string_view instance) -> std::optional<std::pair<double, double>> {
      const auto minted_at = minted_center_.find(instance);
      if (minted_at != minted_center_.end()) {
        return minted_at->second;
      }
      // a minted cell with nothing placed beneath it sits with the load it was named after
      const auto owner = minted_owner_.find(instance);
      return position_of ? position_of(owner == minted_owner_.end() ? instance : std::string_view{owner->second}) : std::nullopt;
    };
    const auto first = mark();
    std::vector<Node> owners;
    pins.clear();
    for (const auto& group : group_leaves(std::move(loads), options_.fanout, position_of ? where : Position_of{})) {
      for (const auto& leaf : group) {
        pins.push_back(leaf.sink);
        owners.push_back(leaf.sink.get_master_node());
      }
    }
    auto top = reduce(std::move(pins), owners, domain);
    // One buffer at the root, sized for the top of the tree, when that top is still more than the head should see.
    Box box;
    if (top.size() > 4 || load_of(top, box) > comfortable) {
      top.assign(1, buffer_for(top, owners.front(), "r", 0, domain));
    }
    for (auto& pin : top) {
      pin.connect_driver(head);
    }
    for (auto& name : cells_since(first)) {
      domain.cells.push_back(std::move(name));
    }
  }

  // One (reset root, clock domain) tree at `depth` flop levels. Both polarities share the depth.
  void build(const Pin& head, const Pin& clock, std::vector<Leaf> leaves, unsigned depth, const Position_of& position_of, Domain_stats& domain) {
    position_of_ = &position_of;
    for (const bool negative : {false, true}) {
      std::vector<Leaf> mine;
      std::ranges::copy_if(leaves, std::back_inserter(mine), [&](const Leaf& l) { return l.negative == negative; });
      if (mine.empty()) {
        continue;
      }
      std::vector<Leaf> urgent;
      if (options_.urgent && depth > 0) {
        const auto rest = std::stable_partition(mine.begin(), mine.end(), [&](const Leaf& l) {
          return !options_.urgent(std::format("{}:{}", std::string(l.sink.get_master_node().get_name()), l.sink.get_pin_name()));
        });
        urgent.assign(rest, mine.end());
        mine.erase(rest, mine.end());
      }
      std::vector<std::vector<Leaf>> groups;
      if (!mine.empty()) {
        groups = group_leaves(std::move(mine), options_.fanout, position_of);
      }
      if (!urgent.empty()) {
        std::ranges::move(group_leaves(std::move(urgent), std::max(2u, options_.fanout / 8), position_of), std::back_inserter(groups));
      }
      build_polarity(head, clock, negative, std::move(groups), depth, domain);
    }
  }

private:
  static std::shared_ptr<hhds::GraphIO> identity_io(hhds::GraphLibrary* library, const liberty::Comb_cell& cell) {
    return liberty::create_comb_io(*library, cell.name, cell.inputs, cell.output);
  }

  std::shared_ptr<hhds::GraphIO> flop_io(const liberty::Dff_cell& cell) {
    auto& io = flop_ios_[cell.name];
    if (!io) {
      io = liberty::create_dff_io(*library_, cell);
    }
    return io;
  }

  // What a set of load pins is, whatever order they come in.
  static uint64_t identity_of(const std::vector<Pin>& pins) {
    std::vector<std::string> labels;
    labels.reserve(pins.size());
    for (const auto& pin : pins) {
      labels.push_back(std::format("{}:{}", std::string(pin.get_master_node().get_name()), static_cast<uint64_t>(pin.get_port_id())));
    }
    std::ranges::sort(labels);
    uint64_t id = hash_util::kFnv1a64_offset;
    for (const auto& label : labels) {
      id = hash_util::fnv1a64(label, id);
      id = hash_util::fnv1a64("|", id);
    }
    return id;
  }

  // A cell is named after what it drives (`identity`), not after the order it was minted in. Every placement call
  // derives the trees again and finds a cell's place, from the call before, by its name: the same loads give the
  // same name and so the same place, and a cell that drives something else is a new name with no place to inherit.
  Node mint(const std::shared_ptr<hhds::GraphIO>& io, const Node& owner, std::string_view tag, unsigned level, uint64_t identity) {
    auto cell = gu::create_typed_node(graph_, Ntype_op::Sub);
    cell.set_subnode(io);
    const auto load_name = std::string(owner.get_name());
    const auto dot = load_name.rfind('.');
    // Physical flattening drops anonymous region wrappers on unique cells.
    // Mint the published name in its lasting scope. The load hash still
    // distinguishes otherwise identical sink names from different regions.
    std::string scope;
    if (dot != std::string::npos) {
      scope = gu::logical_hier_name(std::string_view(load_name).substr(0, dot), true);
      if (!scope.empty()) {
        scope += '.';
      }
    }
    std::string name;
    do {
      name = std::format("{}{}{}{}_{:x}", scope, kPrefix, tag, level, identity++ & 0xffffffffffffULL);
    } while (!names_.insert(name).second);
    cell.set_name(name);
    minted_names_.emplace_back(name);
    minted_owner_.emplace(name, load_name);
    if (options_.minted_owners) {
      options_.minted_owners->emplace(name, load_name);
    }
    cell.attr(attrs::color).set(gu::node_color_of(owner));
    gu::Color_group::copy(owner, cell);
    gu::Placement_block::copy(owner, cell);
    if (const auto region = owner.attr(attrs::synth_region_id); region.has() && region.get()) {
      cell.attr(attrs::synth_region_id).set(region.get());
    }
    return cell;
  }

  // Where the loads of a driver are, and what they and their wire weigh.
  struct Box {
    double xl = 1e300, yl = 1e300, xh = -1e300, yh = -1e300;
    void add(const std::pair<double, double>& at) {
      xl = std::min(xl, at.first);
      xh = std::max(xh, at.first);
      yl = std::min(yl, at.second);
      yh = std::max(yh, at.second);
    }
    void add(const Box& other) {
      if (other.any()) {
        add(std::pair{other.xl, other.yl});
        add(std::pair{other.xh, other.yh});
      }
    }
    [[nodiscard]] bool any() const { return xl <= xh; }
    [[nodiscard]] double hpwl() const { return any() ? (xh - xl) + (yh - yl) : 0; }
    [[nodiscard]] std::pair<double, double> center() const { return {(xl + xh) / 2, (yl + yh) / 2}; }
  };
  // A cell minted in this call sits at the middle of what it drives; any other cell where the placement has it.
  std::optional<std::pair<double, double>> where(const Node& node) const {
    const auto name = std::string(node.get_name());
    if (const auto minted_at = minted_center_.find(name); minted_at != minted_center_.end()) {
      return minted_at->second;
    }
    return position_of_ && *position_of_ ? (*position_of_)(name) : std::nullopt;
  }
  const liberty::timing::Pin* model(const std::string& master, const std::string& pin) const {
    if (options_.models) {
      const auto& cells = options_.models->cells;
      if (const auto cell = cells.find(master); cell != cells.end()) {
        if (const auto input = cell->second.pins.find(pin); input != cell->second.pins.end()) {
          return &input->second;
        }
      }
    }
    return nullptr;
  }
  double input_ff(const std::string& name, const std::string& pin) const {
    if (const auto* p = model(name, pin)) {
      const auto cap = std::max(p->capacitance_ff[0].value_or(0), p->capacitance_ff[1].value_or(0));
      if (cap > 0) {
        return cap;
      }
    }
    for (const auto* cells : {&lib_.buffers, &lib_.inverters}) {
      if (const auto it = cells->find(name); it != cells->end() && !it->second->input_capacitance_ff.empty() && it->second->input_capacitance_ff.front() > 0) {
        return it->second->input_capacitance_ff.front();
      }
    }
    return pin_ff_;
  }
  // The wire of n loads spread over a box, driven from its middle: a Steiner length grows with sqrt(n).
  double wire_ff(const Box& box, size_t n) const {
    return options_.wire_ff_per_unit > 0 ? box.hpwl() * std::max(.5, .35 * std::sqrt(double(n))) * options_.wire_ff_per_unit : 0;
  }
  double load_of(const std::vector<Pin>& sinks, Box& box) const {
    double pins = 0;
    for (const auto& sink : sinks) {
      pins += input_ff(master_name(sink.get_master_node()), std::string(sink.get_pin_name()));
      if (const auto at = where(sink.get_master_node())) {
        box.add(*at);
      }
    }
    // The capacitance and slew checks already reserve headroom for wire.
    // Add estimated wire capacitance once there are sink positions.
    return pins + wire_ff(box, sinks.size());
  }
  // A cell carries a load comfortably up to half its capacitance limit (no limit stated: any load).
  static double comfort(const std::optional<double>& limit) { return limit && *limit > 0 ? *limit / 2 : std::numeric_limits<double>::infinity(); }
  // Budget a share of max_transition at the driver, leaving room for the wire.
  // Use the characterized transitions of the driving arc. The delay slope
  // alone can underestimate slew, especially for a flop driving a long branch.
  bool slew_ok(const std::string& master, const std::string& input, const std::string& output, double resistance_ohm, double max_transition_ps,
               double load_ff) const {
    constexpr double kShare = 0.6;
    if (!(max_transition_ps > 0)) {
      return true;
    }
    const auto budget = kShare * max_transition_ps;
    if (const auto* pin = model(master, output)) {
      bool characterized = false;
      for (const auto& arc : pin->arcs) {
        if (arc.related_pin != input || !arc.unsupported.empty()) {
          continue;
        }
        for (const auto& table : arc.slew) {
          if (table) {
            if (table->lookup({.input_slew_ps = budget, .output_load_ff = load_ff}) > budget) {
              return false;
            }
            characterized = true;
          }
        }
      }
      if (characterized) {
        return true;
      }
    }
    return !(resistance_ohm > 0) || 2.2 * resistance_ohm * load_ff * 1e-3 <= budget;
  }
  bool fits(const liberty::Comb_cell& cell, double load) const {
    return load <= comfort(cell.max_capacitance_ff)
           && slew_ok(cell.name, cell.inputs.front(), cell.output, cell.resistance_ohm, cell.max_transition_ps.value_or(0), load);
  }
  bool flop_fits(const liberty::Dff_cell& cell, double limit, double load) const {
    if (load > comfort(limit > 0 ? std::optional{limit} : std::nullopt)) {
      return false;
    }
    const auto drive = lib_.flop_drive.find(cell.name);
    return drive == lib_.flop_drive.end() || slew_ok(cell.name, cell.clk_pin, cell.q_pin, drive->second.first, drive->second.second, load);
  }
  const liberty::Comb_cell& sized(const std::vector<const liberty::Comb_cell*>& sizes, double load) const {
    for (const auto* cell : sizes) {
      if (fits(*cell, load)) {
        return *cell;
      }
    }
    return *sizes.back();
  }
  const liberty::Dff_cell& sized_flop(double load) const {
    for (const auto& [cell, limit] : lib_.flop_sizes) {
      if (flop_fits(*cell, limit, load)) {
        return *cell;
      }
    }
    return *lib_.flop_sizes.back().first;
  }
  // A leaf group the strongest driver cannot carry (capacitance or slew): split it by position until every part
  // fits the strongest buffer, which then drives that part. One part: the driver serves the group directly.
  std::vector<std::vector<Pin>> drive_split(std::vector<Pin> sinks, bool strongest_fits, unsigned guard = 0) const {
    if (strongest_fits || sinks.size() <= 1 || guard > 8 || lib_.buffer_sizes.empty()) {
      return {std::move(sinks)};
    }
    Box box;
    const auto load = load_of(sinks, box);
    if (guard > 0 && fits(*lib_.buffer_sizes.back(), load)) {
      return {std::move(sinks)};
    }
    // Bisect along the longer side of the sinks' box (unplaced sinks keep their order).
    const bool by_x = box.any() && (box.xh - box.xl) >= (box.yh - box.yl);
    std::vector<std::pair<double, size_t>> order;
    for (size_t i = 0; i < sinks.size(); ++i) {
      const auto at = where(sinks[i].get_master_node());
      order.emplace_back(at ? (by_x ? at->first : at->second) : double(i), i);
    }
    std::ranges::stable_sort(order, {}, [](const auto& e) { return e.first; });
    std::vector<Pin> lo, hi;
    for (size_t i = 0; i < order.size(); ++i) {
      (i < order.size() / 2 ? lo : hi).push_back(sinks[order[i].second]);
    }
    auto parts = drive_split(std::move(lo), false, guard + 1);
    for (auto& part : drive_split(std::move(hi), false, guard + 1)) {
      parts.push_back(std::move(part));
    }
    return parts;
  }
  void sit(const Node& cell, const Box& box) {
    if (box.any()) {
      minted_center_[std::string(cell.get_name())] = box.center();
      if (options_.minted_centers) {
        options_.minted_centers->insert_or_assign(std::string(cell.get_name()), box.center());
      }
    }
  }

  // One buffer for `loads`, sized for them: its input pin.
  Pin buffer_for(const std::vector<Pin>& loads, const Node& owner, std::string_view tag, unsigned level, Domain_stats& domain) {
    Box box;
    const auto& master = sized(lib_.buffer_sizes, load_of(loads, box));
    auto cell = mint(identity_io(library_, master), owner, tag, level, identity_of(loads));
    sit(cell, box);
    ++stats_.buffers;
    ++domain.buffers;
    auto out = cell.create_driver_pin(master.output);
    gu::set_bits(out, 1);
    for (auto load : loads) {
      load.connect_driver(out);
    }
    return cell.create_sink_pin(master.inputs.front());
  }

  // Group `loads` behind identity buffers until at most `fanout` remain, and return those (undriven).
  std::vector<Pin> reduce(std::vector<Pin> loads, std::vector<Node>& own, Domain_stats& domain) {
    unsigned level = 0;
    for (auto& load : loads) {
      gu::drop_drivers(load);
    }
    while (loads.size() > options_.fanout) {
      std::vector<Pin> next;
      std::vector<Node> next_owner;
      for (size_t lo = 0; lo < loads.size(); lo += options_.fanout) {
        const size_t hi = std::min(loads.size(), lo + options_.fanout);
        next.push_back(buffer_for({loads.begin() + lo, loads.begin() + hi}, own[lo], "b", level, domain));
        next_owner.push_back(own[lo]);
      }
      loads = std::move(next);
      own = std::move(next_owner);
      ++level;
    }
    return loads;
  }

  // Connect `loads` to `driver` through identity buffers so that no driver carries more than `fanout`.
  void fanout(const Pin& driver, std::vector<Pin> loads, const std::vector<Node>& owners, Domain_stats& domain) {
    std::vector<Node> own = owners;
    for (auto& load : reduce(std::move(loads), own, domain)) {
      load.connect_driver(driver);
    }
  }

  void build_polarity(const Pin& head, const Pin& clock, bool negative, std::vector<std::vector<Leaf>> groups, unsigned depth, Domain_stats& domain) {
    const auto f = options_.fanout;
    // Flops of an inverting-Q family flip the reset once per level: where the parity is wrong one inverter fixes it.
    const bool flips = depth % 2 == 1 && lib_.flop->q_inverted;
    const bool invert = negative != flips;
    std::vector<Node> group_owner;
    for (const auto& g : groups) {
      group_owner.push_back(g.front().sink.get_master_node());
    }
    if (depth == 0) {
      // Flat: one inverter at the root where the polarity asks for it, then buffers where the cap asks for them.
      std::vector<Pin> leaf_sinks;
      std::vector<Node> leaf_owner;
      for (size_t g = 0; g < groups.size(); ++g) {
        for (const auto& leaf : groups[g]) {
          leaf_sinks.push_back(leaf.sink);
          leaf_owner.push_back(group_owner[g]);
        }
      }
      auto top = reduce(std::move(leaf_sinks), leaf_owner, domain);
      Pin source = head;
      if (invert) {
        Box box;
        const auto& master = sized(lib_.inverter_sizes, load_of(top, box));
        auto inv = mint(identity_io(library_, master), group_owner.front(), "i", 0, identity_of(top));
        sit(inv, box);
        auto out = inv.create_driver_pin(master.output);
        gu::set_bits(out, 1);
        inv.create_sink_pin(master.inputs.front()).connect_driver(head);
        source = out;
      }
      for (auto& load : top) {
        load.connect_driver(source);
      }
      return;
    }
    // G leaf groups, one leaf flop each. The tree branches by r per level, r = G^(1/depth) (capped by the fanout):
    // a deeper tree has narrower fan-out at every hop, so every hop is shorter, not just one more stage.
    const size_t G = groups.size();
    size_t r = static_cast<size_t>(std::ceil(std::pow(double(G), 1.0 / double(depth))));
    r = std::clamp<size_t>(r, 2, f);
    std::vector<size_t> counts(depth);  // counts[k] flops at level k+1
    counts[depth - 1] = G;
    for (int k = int(depth) - 2; k >= 0; --k) {
      counts[k] = (counts[k + 1] + r - 1) / r;
    }
    std::vector<std::vector<Node>> owners(depth);
    owners[depth - 1] = group_owner;
    for (int k = int(depth) - 2; k >= 0; --k) {
      for (size_t j = 0; j < counts[k]; ++j) {
        owners[k].push_back(owners[k + 1][j * r]);
      }
    }
    // What every flop drives, bottom up: a leaf flop its group (or the one inverter in front of it), a flop above
    // the r flops below it, each in the middle of its own loads.
    std::vector<std::vector<Box>> boxes(depth);
    std::vector<std::vector<double>> loads(depth);
    std::vector<const liberty::Comb_cell*> leaf_inverter(G, nullptr);
    std::vector<std::vector<std::vector<Pin>>> leaf_parts(G);  // the buffered parts of a group (one: driven directly)
    std::vector<std::vector<uint64_t>> ids(depth);             // the sinks beneath every flop
    boxes[depth - 1].resize(G);
    loads[depth - 1].resize(G);
    ids[depth - 1].resize(G);
    for (size_t g = 0; g < G; ++g) {
      std::vector<Pin> sinks;
      for (const auto& leaf : groups[g]) {
        sinks.push_back(leaf.sink);
      }
      ids[depth - 1][g] = identity_of(sinks);
      auto& group_box = boxes[depth - 1][g];
      double group_load = load_of(sinks, group_box);
      {
        // A flop directly driving distributed reset pins may have no stronger
        // alternative. Before placement, reserve a pin-load's worth of wire
        // when deciding whether it needs separate branches. Do not charge
        // that reserve again when choosing strengths on the split branches.
        const bool unplaced = !group_box.any() && sinks.size() > 1 && options_.models && options_.wire_ff_per_unit > 0;
        const auto& [flop, limit] = lib_.flop_sizes.back();
        const bool strongest = invert ? fits(*lib_.inverter_sizes.back(), group_load) : flop_fits(*flop, limit, unplaced ? 2 * group_load : group_load);
        leaf_parts[g] = drive_split(sinks, strongest);
        if (leaf_parts[g].size() > 1) {
          // The driver now carries one buffer per part, each in the middle of its sinks.
          Box centers;
          double buffer_load = 0;
          for (const auto& part : leaf_parts[g]) {
            Box part_box;
            const auto& buf = sized(lib_.buffer_sizes, load_of(part, part_box));
            buffer_load += input_ff(buf.name, buf.inputs.front());
            if (part_box.any()) {
              centers.add(part_box.center());
            }
          }
          group_load = buffer_load + wire_ff(centers, leaf_parts[g].size());
        }
      }
      if (invert) {
        leaf_inverter[g] = &sized(lib_.inverter_sizes, group_load);
        loads[depth - 1][g] = input_ff(leaf_inverter[g]->name, leaf_inverter[g]->inputs.front());
      } else {
        loads[depth - 1][g] = group_load;
      }
    }
    for (int k = int(depth) - 2; k >= 0; --k) {
      boxes[k].resize(counts[k]);
      loads[k].resize(counts[k]);
      ids[k].assign(counts[k], hash_util::kFnv1a64_offset);
      for (size_t j = 0; j < counts[k]; ++j) {
        Box children;
        double pins = 0;
        size_t n = 0;
        for (size_t c = j * r; c < std::min(counts[k + 1], (j + 1) * r); ++c, ++n) {
          const auto& child = sized_flop(loads[k + 1][c]);
          pins += input_ff(child.name, child.d_pin);
          ids[k][j] = hash_util::fnv1a64(std::format("{:x}|", ids[k + 1][c]), ids[k][j]);
          boxes[k][j].add(boxes[k + 1][c]);
          if (boxes[k + 1][c].any()) {
            children.add(boxes[k + 1][c].center());
          }
        }
        loads[k][j] = pins + wire_ff(children, n);
      }
    }
    std::vector<Pin> previous;  // Q outputs of the level above
    for (unsigned k = 0; k < depth; ++k) {
      std::vector<Pin> dpins, qpins;
      for (size_t j = 0; j < counts[k]; ++j) {
        const auto& stage = sized_flop(loads[k][j]);
        auto cell = mint(flop_io(stage), owners[k][j], "f", k + 1, ids[k][j]);
        sit(cell, boxes[k][j]);
        const auto flop_name = minted_names_.back();
        minted_pins_.push_back(flop_name + ":" + lib_.flop->d_pin);
        minted_pins_.push_back(flop_name + ":" + lib_.flop->q_pin);
        cell.attr(attrs::pcrs_stage).set(uint32_t{k + 1} | (lib_.flop->q_inverted ? uint32_t{1} << 16 : uint32_t{0}));
        ++stats_.flops;
        ++domain.flops;
        auto q = cell.create_driver_pin(lib_.flop->q_pin);
        gu::set_bits(q, 1);
        cell.create_sink_pin(lib_.flop->clk_pin).connect_driver(clock);
        dpins.push_back(cell.create_sink_pin(lib_.flop->d_pin));
        qpins.push_back(q);
        if (stage.is_async()) {
          std::array<Pin, 2> local_ties;
          for (const bool value : {false, true}) {
            if (stage.reset_pin(value).empty()) {
              continue;
            }
            const bool inactive = stage.reset_low(value);
            auto& driver = local_ties[inactive];
            if (driver.is_invalid()) {
              const auto& tie = options_.stage_ties->at(inactive);
              auto source = mint(tie.io, cell, inactive ? "hi" : "lo", k + 1, ids[k][j]);
              driver = source.create_driver_pin(tie.output);
              gu::set_bits(driver, 1);
            }
            cell.create_sink_pin(stage.reset_pin(value)).connect_driver(driver);
          }
        }
      }
      if (k == 0) {
        fanout(head, dpins, owners[0], domain);
      } else {
        for (size_t j = 0; j < dpins.size(); ++j) {
          dpins[j].connect_driver(previous[j / r]);
        }
      }
      previous = std::move(qpins);
    }
    // The leaf flop of a group drives its loads, through one local inverter when the polarity needs it.
    for (size_t g = 0; g < groups.size(); ++g) {
      Pin driver = previous[g];
      if (invert) {
        const auto& master = *leaf_inverter[g];
        auto inv = mint(identity_io(library_, master), group_owner[g], "i", depth, ids[depth - 1][g]);
        sit(inv, boxes[depth - 1][g]);
        auto out = inv.create_driver_pin(master.output);
        gu::set_bits(out, 1);
        inv.create_sink_pin(master.inputs.front()).connect_driver(driver);
        driver = out;
      }
      if (leaf_parts[g].size() > 1) {
        for (const auto& part : leaf_parts[g]) {
          buffer_for(part, group_owner[g], "e", depth, domain).connect_driver(driver);
        }
        continue;
      }
      for (const auto& leaf : groups[g]) {
        leaf.sink.connect_driver(driver);
      }
    }
  }

  hhds::Graph& graph_;
  const Lib& lib_;
  const Options& options_;
  Stats& stats_;
  hhds::GraphLibrary* library_ = nullptr;
  std::map<std::string, std::shared_ptr<hhds::GraphIO>> flop_ios_;
  const Position_of* position_of_ = nullptr;
  double pin_ff_ = 1;  // a pin the Liberty summary has no capacitance for
  std::map<std::string, std::pair<double, double>, std::less<>> minted_center_;
  std::set<std::string> names_;
  std::vector<std::string> minted_names_, minted_pins_;
  std::map<std::string, std::string, std::less<>> minted_owner_;  // minted cell -> the load it was named after
};

}  // namespace

std::string_view instance_leaf(std::string_view instance) {
  const auto dot = instance.rfind('.');
  return dot == std::string_view::npos ? instance : instance.substr(dot + 1);
}

unsigned bypass_stages(hhds::Graph& graph) {
  std::vector<Node> stages;
  for (auto n : graph.body().nodes()) {
    if (n.attr(attrs::pcrs_stage).has()) {
      stages.push_back(n);
    }
  }
  unsigned bypassed = 0;
  for (auto& node : stages) {
    const auto io = node.get_subnode_io();
    if (!io) {
      continue;
    }
    std::string d_name;
    for (const auto& decl : io->get_input_pin_decls()) {
      if (decl.port_id == 1) {
        d_name = std::string(decl.name);
      }
    }
    const auto q = node.try_get_driver_pin(3);
    if (d_name.empty() || q.is_invalid()) {
      continue;
    }
    const auto d = driver_of(node, d_name);
    if (d.is_invalid()) {
      continue;
    }
    Pin source = d;
    if (node.attr(attrs::pcrs_stage).get() & (uint32_t{1} << 16)) {
      auto inverter = gu::create_typed_node(graph, Ntype_op::Not);
      d.connect_sink(inverter.create_sink_pin(0));
      source = inverter.create_driver_pin(0);
      gu::set_bits(source, 1);
      gu::set_unsign(source);
    }
    std::vector<Pin> loads;
    for (const auto& edge : q.out_edges()) {
      loads.push_back(edge.sink);
    }
    for (auto& load : loads) {
      gu::drop_drivers(load);
      load.connect_driver(source);
    }
    gu::drop_drivers(node);
    node.del_node();
    ++bypassed;
  }
  return bypassed;
}

std::optional<unsigned> Depth_state::get(std::string_view domain) const {
  const auto it = depth_.find(domain);
  return it == depth_.end() ? std::nullopt : std::optional<unsigned>{it->second};
}

void Depth_state::set(std::string_view domain, unsigned depth) { depth_[std::string(domain)] = std::min(depth, max_depth); }

Depth_policy Depth_state::policy(unsigned fanout) const {
  return [this, fanout](std::string_view domain, size_t sinks, std::optional<unsigned> current) {
    if (const auto wanted = get(domain)) {
      return *wanted;
    }
    return std::min(max_depth, current ? *current : (sinks <= fanout ? 0u : 1u));
  };
}

namespace {
// `instance:pin` -> the leaf of the instance name (past the hierarchy prefix).
std::string_view label_leaf(std::string_view label) {
  const auto colon = label.rfind(':');
  const auto instance = colon == std::string_view::npos ? label : label.substr(0, colon);
  return instance_leaf(instance);
}
}  // namespace

std::string retarget_for_wns(const Stats& stats, const std::vector<std::string>& worst_path, Depth_state& state, unsigned branching) {
  std::map<std::string, const Domain_stats*, std::less<>> owner;
  for (const auto& domain : stats.domains) {
    for (const auto& cell : domain.cells) {
      owner.emplace(std::string(instance_leaf(cell)), &domain);
    }
  }
  for (const auto& label : worst_path) {
    const auto it = owner.find(label_leaf(label));
    if (it == owner.end()) {
      continue;
    }
    const auto& domain = *it->second;
    const auto now = state.get(domain.name).value_or(domain.depth);
    if (now >= state.max_depth) {
      return {};  // as deep as allowed: nothing a deeper tree can still buy
    }
    // Leaf groups of `fanout` sinks, then log_branching of them: the depth at which every hop branches by <= `branching`.
    const double groups = stats.fanout ? std::ceil(double(domain.sinks) / stats.fanout) : 1.0;
    const auto narrow = branching >= 2 && groups > 1 ? static_cast<unsigned>(std::ceil(std::log(groups) / std::log(double(branching)))) : 1u;
    state.set(domain.name, std::max(now + 1, narrow));
    return domain.name;
  }
  return {};
}

std::vector<std::string> retarget_shrink(const Stats& stats, const Timing_of& timing, double margin, Depth_state& state) {
  std::vector<std::string> shrunk;
  for (const auto& domain : stats.domains) {
    const auto now = state.get(domain.name).value_or(domain.depth);
    if (now == 0 || domain.flop_pins.empty()) {
      continue;
    }
    double worst_slack = 1e300, longest_hop = 0;
    bool known = true;
    for (const auto& label : domain.flop_pins) {
      const auto t = timing(label);
      if (!t.slack) {
        known = false;
        break;
      }
      worst_slack = std::min(worst_slack, *t.slack);
      if (t.arrival) {
        longest_hop = std::max(longest_hop, *t.arrival);
      }
    }
    // Merging two hops costs about one more hop: only a domain with that much slack to spare loses a level.
    if (known && worst_slack > longest_hop + margin) {
      state.set(domain.name, now - 1);
      shrunk.push_back(domain.name);
    }
  }
  return shrunk;
}

bool is_pcrs_cell(std::string_view instance) { return instance_leaf(instance).starts_with(kPrefix); }

Stats build_reset(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, const Options& options,
                  const Depth_policy& depth_of, const Position_of& position_of) {
  Stats stats;
  stats.fanout = options.fanout;
  if (options.fanout < 2) {
    return stats;
  }
  const Lib lib{tech, cells, options.stage_ties, options.route_layers};
  if (!lib.buffer || !lib.inverter || !lib.flop) {
    return stats;  // no placeable buffer, inverter or flop: nothing this pass could mint
  }
  stats.flop_um2 = lib.tech.macros.at(lib.flop->name).width * lib.tech.macros.at(lib.flop->name).height;
  Scanner scanner{lib};

  // Heads: the top of every reset distribution (a graph input, a design flop, any non-transit driver).
  std::vector<Pin> heads;
  std::set<Key> seen;
  const auto add = [&](const Pin& driver) {
    if (driver.is_invalid() || driver.is_const()) {
      return;
    }
    if (gu::bits_of(driver) != 1) {
      ++stats.skipped;
      return;
    }
    if (const auto io = driver.get_master_node().get_subnode_io(); io && io->get_input_pin_decls().empty() && is_core_cell(lib, driver.get_master_node())) {
      return;  // a tie cell: the inactive pin of a clear+preset flop
    }
    const auto head = scanner.head_of(driver);
    if (seen.insert(key_of(head)).second) {
      heads.push_back(head);
    }
  };
  const auto role_drivers = [&](const Node& node) {
    for (auto pin : node.out_sorted_pins()) {
      const auto r = gu::signal_roles_of(pin);
      if ((r & attrs::signal_reset) && !(r & attrs::signal_clock)) {
        add(pin);
      }
    }
  };
  role_drivers(graph.get_input_node());
  for (auto n : graph.body().nodes()) {
    role_drivers(n);
    // A tree this pass built earlier is a network of its own even when the role-tagged cells it replaced are
    // gone (a synchronous reset has no async pin to find it by): the top of its chain is the root.
    if (minted(n)) {
      if (const auto t = transit_of(lib, n)) {
        add(driver_of(n, t->input));
      }
    }
    if (const auto it = lib.async_flops.find(master_name(n)); it != lib.async_flops.end()) {
      for (const auto* pin : {&it->second->reset0_pin, &it->second->reset1_pin}) {
        if (!pin->empty()) {
          const auto driver = driver_of(n, *pin);
          if (!driver.is_invalid() && !driver.is_const()) {
            add(driver);
          }
        }
      }
    }
  }

  // Read-only: the network, its domains and their sinks.
  struct Domain {
    Pin clock;
    std::vector<Leaf> leaves;
    std::optional<unsigned> current;  // flop levels of the tree in the graph now
    std::vector<std::string> cells;   // minted cells already serving it
    std::vector<std::string> pins;    // their flop D/Q pin labels
    unsigned flops = 0, buffers = 0;
    unsigned depth = 0;
    std::string name;
  };
  struct Planned {
    Network net;
    std::map<Key, Domain> domains;
    bool keep = false;
  };
  std::vector<Planned> plan;
  for (const auto& head : heads) {
    Planned p;
    p.net.head = head;
    scanner.walk(head, false, p.net);
    for (const auto& o : p.net.opaque) {
      if (o.loads > options.fanout) {
        stats.opaque.push_back({o.name, o.reason, o.loads});
      }
    }
    if (p.net.leaves.empty()) {
      continue;
    }
    std::vector<Leaf> unclocked;
    for (const auto& leaf : p.net.leaves) {
      const auto clock = leaf_clock(lib, leaf.sink);
      if (!clock) {
        unclocked.push_back(leaf);
        continue;
      }
      auto& d = p.domains[key_of(*clock)];
      d.clock = *clock;
      d.leaves.push_back(leaf);
    }
    if (p.domains.empty()) {
      ++stats.skipped;  // no flop anywhere behind it: no clock to register the reset on
      continue;
    }
    // A load that reaches no flop joins the largest domain: it is delayed like the rest.
    auto largest = p.domains.begin();
    for (auto it = p.domains.begin(); it != p.domains.end(); ++it) {
      if (it->second.leaves.size() > largest->second.leaves.size()) {
        largest = it;
      }
    }
    for (const auto& leaf : unclocked) {
      largest->second.leaves.push_back(leaf);
    }
    // The tree already in the graph: its depth per domain (its flops sit on the domain's clock).
    bool any_minted = false;
    for (const auto& dead : p.net.dead) {
      if (!minted(dead)) {
        continue;
      }
      any_minted = true;
      if (const auto it = lib.flops.find(master_name(dead)); it != lib.flops.end()) {
        const auto clk = driver_of(dead, it->second->clk_pin);
        if (const auto found = p.domains.find(clk.is_invalid() ? Key{} : key_of(root_clock(lib, clk))); found != p.domains.end()) {
          const auto stage = dead.attr(attrs::pcrs_stage).has() ? (dead.attr(attrs::pcrs_stage).get() & 0xffffu) : 1u;
          found->second.current = std::max(found->second.current.value_or(0u), stage);
          ++found->second.flops;
          found->second.cells.emplace_back(std::string(dead.get_name()));
          found->second.pins.push_back(std::string(dead.get_name()) + ":" + it->second->d_pin);
          found->second.pins.push_back(std::string(dead.get_name()) + ":" + it->second->q_pin);
        }
      }
    }
    if (any_minted) {
      auto first = p.domains.begin();
      for (auto& [clock_key, domain] : p.domains) {
        if (!domain.current) {
          domain.current = 0;  // minted buffers but no flops: a depth-0 tree
        }
      }
      for (const auto& dead : p.net.dead) {
        if (minted(dead) && !lib.flops.contains(master_name(dead))) {
          first->second.cells.emplace_back(std::string(dead.get_name()));
          ++first->second.buffers;
        }
      }
    }
    // Depth per domain now, so a network that keeps every depth is not touched.
    bool all_keep = any_minted;
    for (auto& [clock_key, domain] : p.domains) {
      domain.name = std::format("{}@{}", pin_label(graph, p.net.head), pin_label(graph, domain.clock));
      const auto sinks = domain.leaves.size();
      const auto fallback = domain.current ? *domain.current : (sinks <= options.fanout ? 0u : 1u);
      domain.depth = depth_of ? depth_of(domain.name, sinks, domain.current) : fallback;
      all_keep = all_keep && domain.current && *domain.current == domain.depth;
    }
    p.keep = all_keep && !options.regroup;
    plan.push_back(std::move(p));
  }

  std::map<Key, Node> old_stage_ties;
  // Strip every previous distribution first (their names are free again), then mint the new trees.
  for (auto& p : plan) {
    if (p.keep) {
      continue;
    }
    for (auto& domain : p.domains) {
      for (const auto& leaf : domain.second.leaves) {
        gu::drop_drivers(leaf.sink);
      }
    }
    for (const auto& dead : p.net.dead) {
      if (dead.attr(attrs::pcrs_stage).has()) {
        if (const auto it = lib.async_flops.find(master_name(dead)); it != lib.async_flops.end()) {
          for (const auto& pin : {it->second->reset0_pin, it->second->reset1_pin}) {
            if (!pin.empty()) {
              const auto driver = driver_of(dead, pin);
              if (!driver.is_invalid() && !driver.is_const() && minted(driver.get_master_node())) {
                old_stage_ties.emplace(key_of(driver.get_master_node()), driver.get_master_node());
              }
            }
          }
        }
      }
      gu::drop_drivers(dead);
    }
    for (auto& port : p.net.ports) {
      gu::drop_drivers(port.sink);
      if (!port.negative) {
        port.sink.connect_driver(p.net.head);
      }
    }
  }
  for (auto& p : plan) {
    if (p.keep) {
      continue;
    }
    for (auto& dead : p.net.dead) {
      dead.del_node();
      ++stats.removed;
    }
  }

  for (auto& [key, tie] : old_stage_ties) {
    if (tie.out_edges().empty()) {
      tie.del_node();
    }
  }
  Builder builder{graph, lib, options, stats};
  for (auto& p : plan) {
    ++stats.networks;
    const size_t first_domain = stats.domains.size();
    for (auto& [clock_key, domain] : p.domains) {
      Domain_stats ds;
      ds.name = domain.name;
      ds.depth = domain.depth;
      ds.sinks = static_cast<unsigned>(domain.leaves.size());
      stats.sinks += ds.sinks;
      if (p.keep) {
        ds.kept = true;
        ds.flops = domain.flops;
        ds.buffers = domain.buffers;
        ds.cells = std::move(domain.cells);
        ds.flop_pins = std::move(domain.pins);
      } else {
        const auto first_cell = builder.mark();
        builder.build(p.net.head, domain.clock, std::move(domain.leaves), domain.depth, position_of, ds);
        ds.cells = builder.cells_since(first_cell);
        ds.flop_pins = builder.pins_since(first_cell);
      }
      stats.domains.push_back(std::move(ds));
    }
    if (!p.keep) {
      std::vector<Pin> inverted;
      for (const auto& port : p.net.ports) {
        if (port.negative) {
          inverted.push_back(port.sink);
        }
      }
      builder.serve_inverted_ports(p.net.head, inverted);
    }
    if (!p.keep && stats.domains.size() > first_domain) {
      builder.cap_head(p.net.head, position_of, stats.domains[first_domain]);
    }
  }
  return stats;
}

Stats distribute_resets(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, const Place_call& call) {
  std::unordered_map<std::string_view, std::pair<double, double>> placed_at;
  if (call.seed) {
    placed_at.reserve(call.seed->components.size());
    for (const auto& c : call.seed->components) {
      if (c.place.status != physical::Status::UNPLACED) {
        placed_at.emplace(c.name, std::pair{double(c.place.x), double(c.place.y)});
      }
    }
  }
  const Position_of position_of = [&](std::string_view instance) -> std::optional<std::pair<double, double>> {
    const auto found = placed_at.find(instance);
    return found == placed_at.end() ? std::nullopt : std::optional{found->second};
  };
  const bool frozen = !placed_at.empty() && call.no_gp;
  const bool regroup = call.urgent || (!frozen && !placed_at.empty() && call.depth && !call.depth->clustered);
  Depth_policy depth_of = call.depth ? call.depth->policy(call.fanout) : Depth_policy{};
  if (frozen && depth_of) {
    depth_of = [wanted = std::move(depth_of)](std::string_view domain, size_t sinks, std::optional<unsigned> current) {
      return current ? *current : wanted(domain, sinks, current);
    };
  }
  auto stats = build_reset(graph, tech, cells,
                           {.fanout = call.fanout,
                            .regroup = regroup,
                            .wire_ff_per_unit = call.wire_ff_per_unit,
                            .minted_owners = call.minted_owners,
                            .minted_centers = call.minted_centers,
                            .stage_ties = call.stage_ties,
                            .route_layers = call.route_layers,
                            .urgent = call.urgent,
                            .models = call.models},
                           depth_of, placed_at.empty() ? Position_of{} : position_of);
  if (regroup && call.depth) {
    call.depth->clustered = true;
  }
  return stats;
}

void write_qor(rapidjson::Document& report, const Stats& stats, unsigned fanout, uint64_t present_flops) {
  auto& allocator = report.GetAllocator();
  // pass.pcrs: one balanced flop tree per (reset root, clock domain). `depth` is the flop levels every sink of
  // the domain sees, so post-placement simulation must hold reset for at least depth + 1 cycles.
  rapidjson::Value block(rapidjson::kObjectType);
  block.AddMember("fanout", fanout, allocator);
  block.AddMember("networks", stats.networks, allocator);
  block.AddMember("sinks", stats.sinks, allocator);
  block.AddMember("flops_added", stats.flops, allocator);
  block.AddMember("buffers_added", stats.buffers, allocator);
  block.AddMember("removed", stats.removed, allocator);
  block.AddMember("skipped", stats.skipped, allocator);
  block.AddMember("flops", present_flops, allocator);
  unsigned max_depth = 0;
  rapidjson::Value domains(rapidjson::kArrayType);
  for (const auto& d : stats.domains) {
    rapidjson::Value one(rapidjson::kObjectType);
    one.AddMember("name", rapidjson::Value(d.name.c_str(), allocator), allocator);
    one.AddMember("depth", d.depth, allocator);
    one.AddMember("sinks", d.sinks, allocator);
    one.AddMember("flops", d.flops, allocator);
    one.AddMember("buffers", d.buffers, allocator);
    domains.PushBack(one, allocator);
    max_depth = std::max(max_depth, d.depth);
  }
  block.AddMember("max_depth", max_depth, allocator);
  block.AddMember("domains", domains, allocator);
  // Buffers and inverters of the synthesized reset logic that stay one sink of a tree although many pins hang behind
  // them: no flop level reaches those loads, so they can be a long, slow reset path that pipelining cannot shorten.
  rapidjson::Value opaque(rapidjson::kArrayType);
  for (const auto& o : stats.opaque) {
    rapidjson::Value one(rapidjson::kObjectType);
    one.AddMember("cell", rapidjson::Value(o.name.c_str(), allocator), allocator);
    one.AddMember("loads_behind", o.loads, allocator);
    one.AddMember("reason", rapidjson::Value(o.reason.c_str(), allocator), allocator);
    opaque.PushBack(one, allocator);
  }
  block.AddMember("opaque_sinks", opaque, allocator);
  if (auto it = report.FindMember("pcrs"); it != report.MemberEnd()) {
    it->value = std::move(block);
  } else {
    report.AddMember("pcrs", block, allocator);
  }
}

}  // namespace livehd::pcrs
