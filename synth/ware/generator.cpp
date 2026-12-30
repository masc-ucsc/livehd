// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "generator.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <stdexcept>

#include "attr_carry.hpp"
#include "diag.hpp"
#include "hash_util.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pricing.hpp"
#include "synth/ware/identity.hpp"
#include "synth_policy.hpp"
#include "synthesis_cost.hpp"
#include "ware_module.hpp"

namespace livehd::ware {
namespace gu = graph_util;
using tmap::kVar;

Stage find_stage(std::span<const tmap::Paired_cell> cells, unsigned inputs) {
  if (inputs != 2 && inputs != 3) {
    return {};
  }
  const auto a = kVar[0], b = kVar[1], c = inputs == 3 ? kVar[2] : 0;
  const auto sum = a ^ b ^ c, carry = (a & b) | (a & c) | (b & c);
  for (const auto& cell : cells) {  // catalog is in increasing area order
    if (cell.inputs.size() != inputs) {
      continue;
    }
    for (unsigned i : {0u, 1u}) {
      const auto s = cell.lanes[i].truth, co = cell.lanes[1 - i].truth;
      if ((s == sum || s == ~sum) && (co == carry || co == ~carry)) {
        return {&cell, i, s != sum, co != carry};
      }
    }
  }
  return {};
}

std::string Plan::region_key(std::string_view definition, int color) { return std::format("region_{:016x}_{}", hash_util::fnv1a64(definition), color); }

unsigned Plan::group(std::string_view recipe) {
  if (recipe.starts_with(kFastest) || recipe == "brent" || recipe == "han_carlson" || recipe == "kogge_stone" || recipe == "sklansky"
      || recipe == "ladner_fischer") {
    return 1;
  }
  if (!recipe.starts_with(kCarry)) {
    return 0;
  }
  recipe.remove_prefix(kCarry.size());
  unsigned bits = 0;
  const auto [end, error] = std::from_chars(recipe.data(), recipe.data() + recipe.size(), bits);
  return error == std::errc{} && end == recipe.data() + recipe.size() && bits <= 64 ? bits : 0;
}

Plan::Plan(std::string_view text) {
  while (!text.empty()) {
    const auto entry = text.substr(0, text.find(','));
    text.remove_prefix(std::min(text.size(), entry.size() + 1));
    const auto cut = entry.rfind('=');
    if (cut == 0 || cut == std::string_view::npos) {
      throw std::invalid_argument("a ware plan entry is key=recipe, got '" + std::string(entry) + "'");
    }
    const auto recipe = entry.substr(cut + 1);
    // Keep the local deadline in the specialization key. Equal-width
    // operators on differently timed paths must not share a definition.
    const bool timed = recipe.starts_with("auto@") && synth::ware_delay_target(recipe.substr(5)) > 0;
    if (!timed && recipe != "cska" && recipe != "cska_variable" && recipe != "csla" && recipe != "auto" && recipe != "rca" && recipe != kRipple
        && recipe != kLogic && recipe != kSmallest && !group(recipe)) {
      throw std::invalid_argument(
          "a ware recipe is auto, smallest, fastest, ripple, carryN, cska, cska_variable, csla, brent, han_carlson, ladner_fischer, sklansky, kogge_stone or logic, got '"
          + std::string(recipe) + "'");
    }
    choice.insert_or_assign(std::string(entry.substr(0, cut)), std::string(recipe));
  }
}

std::string_view Plan::recipe(std::string_view key, std::string_view family) const {
  for (const auto name : {key, family, std::string_view("*")}) {
    if (const auto it = choice.find(name); it != choice.end()) {
      return it->second;
    }
  }
  return kSmallest;
}

std::string_view Plan::entry(std::string_view key) const {
  const auto it = choice.find(key);
  return it == choice.end() ? std::string_view{} : std::string_view(it->second);
}

std::string direct_pin(const hhds::Node_class& node) {
  const auto a = node.attr(attrs::synth_policy);
  if (!a.has()) {
    return {};
  }
  return synth_attr::get(synth_attr::read(a.get()), "ware.direct");
}

namespace {
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
constexpr auto and2 = kVar[0] & kVar[1];
constexpr auto mux2 = (~kVar[2] & kVar[0]) | (kVar[2] & kVar[1]);

// Prefer positive phases before spending a cell on the result. Inputs to
// the mux are (held data, new data, select) in this truth table only.
constexpr auto mux4 = (~kVar[5] & ((~kVar[4] & kVar[0]) | (kVar[4] & kVar[1]))) | (kVar[5] & ((~kVar[4] & kVar[2]) | (kVar[4] & kVar[3])));
struct Binding {
  const tmap::Match* match = nullptr;
  bool invert = false;
  int tie = -1;  // last logical input, before permutation
};
Binding bind_gate(const tmap::Match_library& tech, uint64_t truth, unsigned n) {
  Binding dual;
  for (bool invert : {false, true}) {
    for (const auto& match : tech.matches(invert ? ~truth : truth, n)) {
      if (!match.neg) {
        return {&match, invert};
      }
      // On a NAND-only or NOR-only basis use the dual with both inputs
      // complemented. Prefer either output phase of an ordinary match.
      if (n == 2 && match.neg == 3 && !dual.match) {
        dual = {&match, invert};
      }
    }
  }
  return dual;
}
// Consider a wider cell with a neutral last input. The truth lookup
// supplies the physical pin permutation, including the pin for the tie.
// An asymmetric two-input gate can be slower than its wider equivalent.
Binding extend(const tmap::Match_library& tech, Binding base, uint64_t wider, unsigned n, int tie) {
  auto alt = bind_gate(tech, wider, n + 1);
  if (!alt.match) {
    return base;
  }
  alt.tie = tie;
  const auto cost = [&](Binding b) {
    const auto& gate = tech.gate(b.match->gate);
    float worst = 0;
    for (unsigned i = 0; i < n; ++i) {
      worst = std::max(worst, gate.delay[b.match->leaf_pin[i]]);
    }
    return worst + (b.invert ? tech.gate(tech.inverter()).delay[0] : 0);
  };
  return !base.match || (tech.timed() && cost(alt) < cost(base)) ? alt : base;
}
}  // namespace

Generator::Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult, Plan choices,
                     const liberty::Dff_selection* cells, const synth::Tmap_options* mapping)
    : tech(std::move(library)), flop(std::move(dff)), options(mapping), products(allow_mult), plan(std::move(choices)) {
  if (cells && mapping && mapping->seed_state && mapping->seed_state->clock_gate && tech->timing()) {
    for (const auto& gate : cells->icg_ladder) {
      auto at = tech->timing()->cells.find(gate.name);
      if (at == tech->timing()->cells.end() || !at->second.pins.contains(gate.en_pin)) {
        continue;
      }
      const auto& arcs = at->second.pins.at(gate.en_pin).arcs;
      const auto checked = [&](std::string_view type) {
        return std::ranges::any_of(arcs, [&](const auto& arc) {
          return arc.related_pin == gate.clk_pin && arc.type == type && arc.unsupported.empty() && arc.constraint[0] && arc.constraint[1];
        });
      };
      if (checked("setup_rising") && checked("hold_rising")) {
        icg = gate;
        break;
      }
    }
  }
  if (cells) {
    for (unsigned v = 0; v < 2; ++v) {
      if (!cells->areset_ladder[v].empty()) {
        reset_flops[v] = cells->areset_ladder[v].front();
      }
    }
  }
  if (allow_add) {
    half = find_stage(tech->pairs(), 2);
    full = find_stage(tech->pairs(), 3);
    // A legal full adder with a grounded third input also computes
    // propagate and generate. Some libraries forbid every HA master.
    if (!half.cell) {
      half = full;
    }
    if (!full.cell && half.cell && bind_gate(*tech, kVar[0] | kVar[1], 2).match) {
      full.discrete = true;  // Two half adders and the OR of their mutually exclusive carries.
    } else if (!full.cell) {
      half = {};
      full.discrete = bind_gate(*tech, kVar[0] ^ kVar[1], 2).match && bind_gate(*tech, and2, 2).match
                      && (bind_gate(*tech, kVar[0] | (kVar[1] & kVar[2]), 3).match || bind_gate(*tech, kVar[0] | kVar[1], 2).match);
    }
  }
}

namespace {
std::optional<Register_file> decode(const Node& memory, const Node& source) {
  std::map<int, Pin> pins;
  for (auto pin : memory.inp_sorted_pins()) {
    pins.emplace(pin.get_port_id(), pin.get_driver_pin());
  }
  const auto literal = [&](int pid) -> int64_t {
    auto it = pins.find(pid);
    if (it == pins.end() || !it->second.is_const() || !gu::const_of(it->second).is_just_i64()) {
      return -1;
    }
    return gu::const_of(it->second).to_just_i64();
  };
  const auto port = [&](int pid, int width) {
    auto it = pins.find(pid);
    return it != pins.end() && gu::is_graph_input_pin(it->second) && gu::bits_of(it->second) == width;
  };
  const auto bits = literal(1), rows = literal(9), lanes = literal(8);
  if (bits <= 0 || rows < 2 || rows > std::numeric_limits<int>::max() / bits || lanes <= 0 || bits % lanes || literal(6) != 1
      || literal(7) == Ntype::Memory_type_array || pins.contains(12) || pins.contains(13) || !port(2, 1) || !pins.contains(5) || !pins.at(5).is_const()) {
    return {};
  }
  Register_file spec;
  spec.rows = rows;
  spec.bits = bits;
  spec.lanes = lanes;
  spec.address = std::bit_width(unsigned(rows - 1));
  // enclose keeps reset outside the specialized Memory for RTL lowering.
  const auto reset = gu::get_driver_of_sink_name(source, "reset");
  spec.reset = !reset.is_invalid();
  if (spec.reset && gu::bits_of(reset) != 1) {
    return {};
  }
  const auto async = source.attr(attrs::memory_async_reset);
  spec.async = spec.reset && async.has() && async.get() != 0;
  if (pins.contains(11)) {
    // A resetless initial image is a power-on contract. A plain DFF
    // cannot implement it. Never absorb a runtime initial bus.
    if (!spec.reset || !pins.at(11).is_const()) {
      return {};
    }
    const auto& init = gu::const_of(pins.at(11));
    for (int i = 0; i < rows * bits; ++i) {
      if (init.unknown_bit_test(i)) {
        return {};
      }
      spec.initial.push_back(init.bit_test(i));
    }
  }
  constexpr int stride = Ntype::Memory_port_stride;
  for (int base = 0; base <= pins.rbegin()->first; base += stride) {
    const auto kind = literal(base + 10);
    if (!port(base, spec.address) || !pins.contains(base + 4)) {
      return {};
    }
    if (pins.contains(base + 2) && pins.at(base + 2) != pins.at(2)) {
      return {};
    }
    if (kind == Ntype::Memory_rdport_write) {
      // Missing per-port clocks inherit port zero. Pruning can mask
      // known-zero bits inside the wrapper. Its IO still carries the
      // original bus unless a single enable was replicated on a mask.
      const auto io = memory.get_graph()->get_io();
      const auto name = std::format("wr_enable_{}", spec.enable.size());
      const auto din = std::format("wr_din_{}", spec.enable.size());
      if (!spec.sync.empty() || !pins.contains(base + 3) || !io->has_input(din) || !io->has_input(name)) {
        return {};
      }
      const auto width = io->get_bits(din);
      const auto n = io->get_bits(name);
      if (!width || width > bits || !n || n > lanes) {
        return {};
      }
      std::vector<int> enables(lanes, -2);
      const auto en = pins.at(base + 4);
      if (en.is_const()) {
        for (int i = 0; i < lanes; ++i) {
          if (gu::const_of(en).unknown_bit_test(i)) {
            return {};
          }
          enables[i] = gu::const_of(en).bit_test(i) ? -1 : -2;
        }
      } else if (n == 1 && gu::bits_of(en) > 1 && gu::type_op_of(en.get_master_node()) == Ntype_op::Concat) {
        auto node = en.get_master_node();
        const int count = gu::bits_of(en);
        if (count > lanes) {
          return {};
        }
        for (int i = 0; i < count; ++i) {
          auto sink = node.try_get_sink_pin(2 * (count - 1 - i));
          if (sink.is_invalid()) {
            return {};
          }
          auto d = sink.get_driver_pin();
          if (gu::is_graph_input_pin(d) && gu::bits_of(d) == 1) {
            enables[i] = 0;
          } else if (!d.is_const() || !gu::const_of(d).is_known_zero()) {
            return {};
          }
        }
      } else {
        if (gu::bits_of(en) != int(n)) {
          return {};
        }
        for (unsigned i = 0; i < n; ++i) {
          enables[i] = i;
        }
      }
      for (int lane = 0; lane < lanes; ++lane) {
        if (enables[lane] != -2 && (lane + 1) * (bits / lanes) > width) {
          return {};
        }
      }
      spec.enable.push_back(std::move(enables));
    } else if (kind == Ntype::Memory_rdport_async || kind == Ntype::Memory_rdport_sync) {
      if (!port(base + 4, 1) && literal(base + 4) != 1) {
        return {};
      }
      spec.sync.push_back(kind == Ntype::Memory_rdport_sync);
      spec.read_enable.push_back(port(base + 4, 1));
    } else {
      return {};
    }
  }
  spec.writes = spec.enable.size();
  spec.reads = spec.sync.size();
  if (!spec.writes || !spec.reads) {
    return {};
  }
  for (int r = 0; r < spec.reads; ++r) {
    for (int w = 0; w < spec.writes; ++w) {
      auto k = r * spec.writes + w;
      const auto& fwd = gu::const_of(pins.at(5));
      if (fwd.unknown_bit_test(k)) {
        return {};
      }
      spec.forward.push_back(fwd.bit_test(k));
      if (spec.forward.back() && pins.contains(15) && gu::const_of(pins.at(15)).bit_test(k)) {
        return {};
      }
    }
  }
  int outputs = 0;
  for (auto pin : memory.out_sorted_pins()) {
    if (pin.get_port_id() < unsigned(spec.writes) || pin.get_port_id() >= unsigned(spec.reads + spec.writes) || gu::bits_of(pin) != bits) {
      return {};
    }
    ++outputs;
  }
  if (outputs != spec.reads) {
    return {};
  }
  return spec;
}

// A source policy on an operation keeps it with the generic mapping (an adder kind, a color...), unless the policy
// itself asks for a generated circuit. ::[synth.ware.direct=false] always keeps it.
bool unpinned_or_generated(const Node& n) {
  const auto pin = direct_pin(n);
  if (!pin.empty()) {
    return pin != "false";
  }
  const auto hints = n.attr(attrs::synth_policy);
  if (!hints.has()) {
    return true;
  }
  auto policy = synth_attr::read(hints.get());
  return policy.size() == 1 && policy.contains("delay");
}

bool only_delay_options(const hhds::Graph& graph) {
  for (const auto& [color, option] : synth::graph_region_options(graph)) {
    if (option.ware || option.flow || option.pre || option.load || option.adder || option.block_size || option.multiplier || option.reverse_barrel
        || option.fanout_max) {
      return false;
    }
  }
  return true;
}

// Literals are part of a sum's specialization, not external region ports.
bool supported(const Node& n, bool products, const tmap::Match_library& tech) {
  const auto op = gu::type_op_of(n);
  if ((op != Ntype_op::Sum && (op != Ntype_op::Mult || !products || !bind_gate(tech, and2, 2).match)) || !unpinned_or_generated(n)) {
    return false;
  }
  const auto edges = n.inp_pins_snapshot();
  if (edges.size() < 2 || (op == Ntype_op::Mult && edges.size() != 2)) {
    return false;
  }
  const auto out = n.get_driver_pin(0);
  if (out.is_invalid() || gu::bits_of(out) < 2 || gu::masked_output_width(n) < 2) {
    return false;
  }
  bool variable = false;
  for (const auto& sink : edges) {
    const auto d = sink.get_driver_pin();
    if (d.is_const()) {
      if (op != Ntype_op::Sum || gu::const_of(d).has_unknowns()) {
        return false;
      }
    } else {
      variable = true;
      if (gu::bits_of(d) < (op == Ntype_op::Sum ? 1 : 2)) {
        return false;
      }
    }
  }
  return variable && (op == Ntype_op::Sum || edges[0].get_driver_pin() != edges[1].get_driver_pin());
}

bool eligible(const partition::Region_body& rb, Stage half, Stage full, bool products, const tmap::Match_library& tech) {
  if ((!full.discrete && (!half.cell || !full.cell)) || rb.outputs.size() != 1 || rb.outputs.front().bits < 2 || rb.nodes.size() != 1) {
    return false;
  }
  const auto n = rb.outputs.front().src_driver.get_master_node();
  if (!supported(n, products, tech)) {
    return false;
  }
  const auto pins = n.inp_pins_snapshot();
  return std::ranges::all_of(pins,
                             [&](const auto& pin) {
                               auto d = pin.get_driver_pin();
                               return d.is_const() || std::ranges::find(rb.inputs, d, &partition::Region_body::Port::src_driver) != rb.inputs.end();
                             })
         && only_delay_options(*rb.src);
}

// hybrid: decoded groups of eight words, then a mux. muxed: a mux on the low address bits, then decoded groups.
enum class Read_tree { binary, quad, decoded, narrow, hybrid, muxed };
struct Bank_plan {
  Read_tree tree = Read_tree::decoded;
  bool gated = false;
  Binding predecode{};
};

struct Builder {
  hhds::Graph& graph;
  hhds::GraphLibrary& library;
  const tmap::Match_library& tech;
  synth::Region_qor& qor;
  unsigned row = 0, column = 0;
  std::string_view role = "ware";
  bool parallel = false, strong = false, paired_tree = false, size_inputs = false;
  // A minimum-area gate can be particularly slow into a prefix branch.
  // Sizes have identical truth tables in physical pin order.
  uint32_t drive(uint32_t base, unsigned fanout = 0) const {
    if (!(parallel || (size_inputs && fanout)) || !tech.timed()) {
      return base;
    }
    const auto cost = [&](uint32_t id) {
      const auto& g = tech.gate(id);
      float worst = 0;
      for (unsigned pin = 0; pin < g.pins; ++pin) {
        const float delay = fanout ? g.loaded_delay(pin, tech.reference_slew_ps(), tech.reference_load_ff() * fanout / 4) : g.delay[pin];
        // A larger drive also loads the preceding stage. Use an
        // inverter at reference slew as a common upstream driver.
        const auto& inv = tech.gate(tech.inverter());
        worst = std::max(worst, strong ? delay : delay + inv.loaded_delay(0, tech.reference_slew_ps(), g.cap[pin]));
      }
      return worst;
    };
    auto sizes = tech.sizes(base);
    return sizes.size() < 2 ? base : std::ranges::min(sizes, {}, cost);
  }
  Node cell(const std::shared_ptr<hhds::GraphIO>& io, double area, std::string name = {}) {
    auto n = gu::create_typed_node(graph, Ntype_op::Sub);
    n.set_subnode(io);
    n.attr(hhds::attrs::name).set(name.empty() ? instance_name(role, row, column, qor.gates) : name);
    n.attr(attrs::ware_slot).set((uint64_t{row} << 32) | column);
    ++qor.gates;
    qor.area += area;
    return n;
  }
  Pin pin(const Node& node, const std::string& output) {
    auto p = node.create_driver_pin(output);
    gu::set_ubits(p, 1);
    return p;
  }
  struct Input {
    Pin signal;
    unsigned row, column;
  };
  std::map<std::pair<std::string, int>, Input> ingress{};
  std::map<hhds::Pid, std::string> ports{};
  Pin bit(const std::string& name, int b) {
    const auto key = std::pair{name, b};
    if (auto it = ingress.find(key); it != ingress.end()) {
      return it->second.signal;
    }
    auto bus = graph.get_input_pin(name);
    if (gu::bits_of(bus) != 1) {
      bus = gu::create_get_mask(graph, bus, b).create_driver_pin(0);
      gu::set_ubits(bus, 1);
    }
    ingress.emplace(key, Input{bus, row, column});
    ports.emplace(bus.get_debug_pid(), gu::bits_of(graph.get_input_pin(name)) == 1 ? name : std::format("{}[{}]", name, b));
    return bus;
  }
  // Wait until the final topology is known. Single consumers (including
  // paired cells) need no isolation. The clock never goes through bit().
  // `estimate`: these buffers only stand for what the load costs in front of the block. The gate there drives a few readers
  // itself, for the delay of a buffer and none of its area.
  unsigned isolate(bool estimate = false) {
    constexpr size_t direct = 4;
    role = "input";
    unsigned peak = 0;
    for (auto& [key, input] : ingress) {
      auto signal = input.signal;
      std::vector<Pin> sinks;
      for (const auto& e : signal.out_edges()) {
        sinks.push_back(e.sink);
      }
      if (sinks.size() > 1) {
        row = input.row;
        column = input.column;
        Pin root;
        if (auto id = tech.buffer()) {
          const auto& type = tech.cells().type(drive(*id, sinks.size()));
          const auto desc = synth::declare_cell(library, type);
          auto n = cell(desc.io, !estimate ? type.area : sinks.size() > direct ? tech.buffer_area_bound() : 0);
          signal.connect_sink(n.create_sink_pin(desc.input_names.front()));
          root = pin(n, desc.output_name);
        } else {
          root = inv(inv(signal));
        }
        for (auto sink : sinks) {
          sink.del_sink(signal);
          root.connect_sink(sink);
        }
      }
      unsigned count = 0;
      for ([[maybe_unused]] const auto& edge : signal.out_edges()) {
        ++count;
      }
      peak = std::max(peak, count);
    }
    return peak;
  }
  // Put the select, decode and data nets of a bank behind the buffers that make them fastest. The mapper does the same for
  // the logic it covers, and until the last step nothing else would: every timing of the block before it reads these nets.
  void buffer_trees(const synth::Ware_environment& env) {
    const auto* models = tech.timing();
    if (!models || !tech.timed() || !tech.buffer()) {
      return;
    }
    std::unordered_map<std::string_view, uint32_t> gates;
    for (uint32_t id = 0; id < tech.size(); ++id) {
      gates.emplace(tech.gate(id).name, id);
    }
    const Strength strength(tech);
    size_t cells = 0;
    for ([[maybe_unused]] auto n : graph.body().nodes()) {
      ++cells;
    }
    const Block block{qor.area, cells};
    const auto known = [&](const Node& n) {
      const auto it = gu::type_op_of(n) == Ntype_op::Sub ? gates.find(n.get_subnode_io()->get_name()) : gates.end();
      return it == gates.end() ? std::nullopt : std::optional(it->second);
    };
    struct Net {
      Pin driver;
      uint32_t gate;
      std::vector<Pin> sinks;
    };
    std::vector<Net> nets;
    for (auto n : graph.body().nodes()) {
      const auto id = known(n);
      if (!id) {
        continue;  // storage, clock gates and the ports of the block
      }
      for (auto out : n.out_pins_snapshot()) {
        Net net{out, *id, {}};
        for (const auto& e : out.out_edges()) {
          net.sinks.push_back(e.sink);
        }
        if (net.sinks.size() > 3) {
          nets.push_back(std::move(net));
        }
      }
    }
    for (auto& net : nets) {
      double load = 0, footprint = tech.gate(net.gate).area * env.area_scale;
      unsigned terminals = 0;
      for (const auto& sink : net.sinks) {
        const auto n = sink.get_master_node();
        const auto cell = gu::type_op_of(n) == Ntype_op::Sub ? models->cells.find(std::string(n.get_subnode_io()->get_name())) : models->cells.end();
        if (cell == models->cells.end()) {
          ++terminals;
          load += tech.reference_load_ff();
          continue;
        }
        footprint += cell->second.area * env.area_scale;
        if (const auto pin = cell->second.pins.find(std::string(sink.get_pin_name())); pin != cell->second.pins.end()) {
          const auto& cap = pin->second.capacitance_ff;
          load += std::max(cap[0].value_or(0), cap[1].value_or(0));
        }
      }
      const auto wire = [&](unsigned readers) {
        const double share = double(readers) / net.sinks.size();
        return env.cap_ff_um * wire_length(env, readers, std::min(terminals, readers), footprint * share, block);
      };
      const auto stages = buffer_stages(strength, net.gate, load, net.sinks.size(), env.fanout, wire);
      if (stages.empty()) {
        continue;
      }
      const auto driver = net.driver.get_master_node();
      const auto id = identify(driver.attr(hhds::attrs::name).get());
      const std::string owner(id ? id->role : std::string_view("ware"));
      role = owner;
      row = id ? id->row : 0;
      column = id ? id->column : 0;
      auto readers = net.sinks;
      for (auto sink : readers) {
        sink.del_sink(net.driver);
      }
      for (const auto& stage : stages) {
        const auto& type = tech.cells().type(stage.gate);
        const auto desc = synth::declare_cell(library, type);
        std::vector<Pin> inputs;
        for (unsigned k = 0; k < stage.copies; ++k) {
          auto n = cell(desc.io, type.area);
          auto out = pin(n, desc.output_name);
          for (size_t i = readers.size() * k / stage.copies; i < readers.size() * (k + 1) / stage.copies; ++i) {
            out.connect_sink(readers[i]);
          }
          inputs.push_back(n.create_sink_pin(desc.input_names.front()));
        }
        readers = std::move(inputs);
      }
      for (auto sink : readers) {
        net.driver.connect_sink(sink);
      }
      role = "ware";
    }
  }
  void publish(const std::string& name, const std::vector<Pin>& bits, bool sign = false) {
    auto cat = gu::create_typed_node(graph, Ntype_op::Concat);
    auto one = gu::create_const(graph, *Dlop::create_integer(1));
    for (size_t i = 0; i < bits.size(); ++i) {
      const auto pid = static_cast<hhds::Port_id>(2 * (bits.size() - 1 - i));
      one.connect_sink(cat.create_sink_pin(pid + 1));
      bits[i].connect_sink(cat.create_sink_pin(pid));
      ports.emplace(bits[i].get_debug_pid(), bits.size() == 1 ? name : std::format("{}[{}]", name, i));
    }
    auto out = cat.create_driver_pin(0);
    gu::set_ubits(out, bits.size());
    if (sign) {
      // Concat is intrinsically unsigned. Restore the arithmetic type
      // explicitly so a wider consumer replicates the sign bit.
      auto sx = gu::create_typed_node(graph, Ntype_op::Sext);
      out.connect_sink(gu::setup_sink_by_name(sx, "a"));
      gu::create_const(graph, *Dlop::create_integer(static_cast<int>(bits.size()))).connect_sink(gu::setup_sink_by_name(sx, "b"));
      out = sx.create_driver_pin(0);
      gu::set_sbits(out, bits.size());
    }
    out.connect_sink(graph.get_output_pin(name));
  }
  Pin inv(Pin a, unsigned fanout = 0) {
    const auto& type = tech.cells().type(fanout ? drive(tech.inverter(), fanout) : tech.inverter());
    const auto desc = synth::declare_cell(library, type);
    auto n = cell(desc.io, type.area);
    a.connect_sink(n.create_sink_pin(desc.input_names.front()));
    return pin(n, desc.output_name);
  }
  Pin gate(Binding binding, std::initializer_list<Pin> inputs, unsigned fanout = 0) { return gate_range(binding, inputs, fanout); }
  Pin gate_range(Binding binding, std::span<const Pin> inputs, unsigned fanout = 0) {
    const auto& type = tech.cells().type(drive(binding.match->gate, binding.invert ? 0 : fanout));
    const auto desc = synth::declare_cell(library, type);
    auto n = cell(desc.io, type.area);
    unsigned i = 0;
    for (auto p : inputs) {
      if (binding.match->neg) {
        p = inv(p);
      }
      p.connect_sink(n.create_sink_pin(desc.input_names[binding.match->leaf_pin[i++]]));
    }
    if (binding.tie >= 0) {
      auto fixed = gu::create_const(graph, *Dlop::create_integer(binding.tie));
      fixed.connect_sink(n.create_sink_pin(desc.input_names[binding.match->leaf_pin[i]]));
    }
    auto out = pin(n, desc.output_name);
    return binding.invert ? inv(out, fanout) : out;
  }
  // A signal in either phase. The other one costs an inverter the first time something reads it.
  struct Phased {
    Pin pos, neg;
    [[nodiscard]] bool none() const { return pos.is_invalid() && neg.is_invalid(); }
  };
  Pin read(Phased& s, bool complement) {
    auto& wanted = complement ? s.neg : s.pos;
    if (wanted.is_invalid()) {
      wanted = inv(complement ? s.pos : s.neg);
    }
    return wanted;
  }
  struct Smallest {
    const tmap::Match* match = nullptr;
    bool complement = false;  // of the output
    double area = std::numeric_limits<double>::infinity();
  };
  // The smallest cell for a function of these signals, with the inverters for the phases that are missing. The fastest one of
  // equal cells. `positive`: only cells that give the function itself.
  Smallest smallest(uint64_t truth, std::initializer_list<Phased*> from, bool positive = false) const {
    Smallest best;
    float latest = std::numeric_limits<float>::infinity();
    const double inverter = tech.gate(tech.inverter()).area;
    for (const bool complement : {false, true}) {
      if (complement && positive) {
        break;
      }
      for (const auto& match : tech.matches(complement ? ~truth : truth, unsigned(from.size()))) {
        const auto& cell = tech.gate(match.gate);
        double area = cell.area;
        float delay = 0;
        unsigned i = 0;
        for (const auto* signal : from) {
          const bool missing = (((match.neg >> i) & 1U) ? signal->neg : signal->pos).is_invalid();
          area += missing ? inverter : 0;
          delay = std::max(delay, cell.delay[match.leaf_pin[i++]] + (missing ? tech.gate(tech.inverter()).delay[0] : 0));
        }
        if (area < best.area - 1e-9 || (area < best.area + 1e-9 && delay < latest)) {
          best = {&match, complement, area};
          latest = delay;
        }
      }
    }
    return best;
  }
  Phased build(const Smallest& choice, std::initializer_list<Phased*> from) {
    std::array<Pin, tmap::kMaxGatePins> inputs;
    unsigned n = 0;
    for (auto* signal : from) {
      inputs[n] = read(*signal, (choice.match->neg >> n) & 1U);
      ++n;
    }
    auto match = *choice.match;
    match.neg = 0;
    Phased out;
    (choice.complement ? out.neg : out.pos) = gate_range({&match}, std::span(inputs).first(n));
    return out;
  }

  // The carries into a few columns of a ripple adder. The columns between two of them form a group. A node is the smallest
  // cell that computes it from the phases there are: the ripple stages already read every other column inverted.
  struct Group_carries {
    static constexpr uint64_t kAnd = kVar[0] & kVar[1], kOr = kVar[0] | kVar[1], kMajority = kAnd | (kVar[2] & kOr), kMerge = kVar[0] | (kVar[1] & kVar[2]),
                              kBothPropagate = kOr & (kVar[2] | kVar[3]);
    Builder& build;
    int low_group, group;  // columns of the lowest group and of every other one
    std::vector<Phased> x{}, y{};
    std::map<std::pair<int, int>, Phased> generated{}, propagated{};

    Phased make(uint64_t truth, std::initializer_list<Phased*> from, int high, int level) {
      build.role = "cla";
      build.column = static_cast<unsigned>(high - 1);
      build.row = static_cast<unsigned>(level);
      return build.build(build.smallest(truth, from), from);
    }
    static int level(int low, int high) { return 1 + static_cast<int>(std::bit_width(static_cast<unsigned>(high - low - 1))); }
    // Whole groups split at a group. They merge as in a Brent-Kung tree, so few groups form a chain of carries.
    int split(int low, int high) const {
      const auto index = [&](int at) { return at ? (at - low_group) / group : -1; };
      const auto count = static_cast<unsigned>(high > low_group ? index(high) - index(low) : 1);
      if (count < 2) {
        return low + static_cast<int>(std::bit_floor(static_cast<unsigned>(high - low - 1)));
      }
      const auto part = low || std::has_single_bit(count) ? std::bit_floor(count - 1) : count - (count & -count);
      return low_group + (index(low) + static_cast<int>(part)) * group;
    }
    Phased& propagate(int low, int high) {
      auto [at, fresh] = propagated.try_emplace({low, high});
      if (!fresh) {
        return at->second;
      }
      Phased made;
      if (high == low + 1) {
        made = make(kOr, {&x[low], &y[low]}, high, 1);
      } else if (high == low + 2 && build.smallest(kBothPropagate, {&x[low], &y[low], &x[low + 1], &y[low + 1]}).match) {
        made = make(kBothPropagate, {&x[low], &y[low], &x[low + 1], &y[low + 1]}, high, 1);
      } else {
        const auto middle = split(low, high);
        auto &upper = propagate(middle, high), &lower = propagate(low, middle);
        made = make(kAnd, {&upper, &lower}, high, level(low, high));
      }
      return propagated[{low, high}] = made;
    }
    Phased& generate(int low, int high) {
      auto [at, fresh] = generated.try_emplace({low, high});
      if (!fresh) {
        return at->second;
      }
      Phased made;
      if (high == low + 1) {
        made = make(kAnd, {&x[low], &y[low]}, high, 1);
      } else {
        const auto middle = split(low, high);
        auto& lower = generate(low, middle);
        if (middle + 1 == high && build.smallest(kMajority, {&x[middle], &y[middle], &lower}).match) {
          made = make(kMajority, {&x[middle], &y[middle], &lower}, high, level(low, high));
        } else {
          auto &upper = generate(middle, high), &through = propagate(middle, high);
          made = make(kMerge, {&upper, &through, &lower}, high, level(low, high));
        }
      }
      return generated[{low, high}] = made;
    }
  };

  // The carries of a row of column pairs. Generate and propagate alternate phase at every level, so each level is one
  // inverting gate, and a subtree serves every carry that needs it.
  struct Lookahead {
    Builder& build;
    struct Gates {
      Binding nand, nor, aoi, oai;
      [[nodiscard]] bool complete() const { return nand.match && nor.match; }
    } gates;
    std::vector<std::pair<Pin, Pin>> columns;  // the second is invalid in a column with one bit
    unsigned first = 0;                        // product columns below the final carry chain are already complete
    std::map<std::pair<size_t, size_t>, Phased> generated{}, propagated{};
    std::vector<uint8_t> constant{};  // active bits, LSB first, for a constant addend

    static Gates bind(const tmap::Match_library& tech) {
      const auto a = kVar[0], b = kVar[1], c = kVar[2];
      const auto d = kVar[3];
      return {extend(tech, bind_gate(tech, ~(a & b), 2), ~(a & b & c), 2, 1), extend(tech, bind_gate(tech, ~(a | b), 2), ~(a | b | c), 2, 0),
              extend(tech, bind_gate(tech, ~(a | (b & c)), 3), ~((a & d) | (b & c)), 3, 1),
              extend(tech, bind_gate(tech, ~(a & (b | c)), 3), ~((a | d) & (b | c)), 3, 0)};
    }
    // Where [low, high) divides: prefixes of every length then share their low parts.
    enum class Topology { balanced, brent, han_carlson, ladner_fischer, kogge_stone };
    static Topology topology_of(std::string_view recipe) {
      if (recipe == "brent") {
        return Topology::brent;
      }
      if (recipe == "han_carlson") {
        return Topology::han_carlson;
      }
      if (recipe == "ladner_fischer") {
        return Topology::ladner_fischer;
      }
      return recipe == "kogge_stone" ? Topology::kogge_stone : Topology::balanced;
    }
    Topology topology = Topology::balanced;
    bool inverted_inputs = false;
    size_t middle(size_t low, size_t high) const {
      const auto length = high - low;
      // Dense overlapping prefixes split off a power-of-two upper span.
      // Sparse trees first finish the odd carry locally. Brent-Kung
      // distributes the completed power-of-two subtrees in the down sweep.
      if (topology == Topology::brent && !low && !std::has_single_bit(high)) {
        return high - (high & -high);
      }
      if ((topology == Topology::han_carlson || topology == Topology::ladner_fischer) && !low && (high & 1)) {
        return high - 1;
      }
      if (topology == Topology::kogge_stone || topology == Topology::han_carlson) {
        return high - std::bit_floor(length - 1);
      }
      return low + std::bit_floor(length - 1);
    }
    static bool positive_is_cheaper(std::initializer_list<const Phased*> inputs) {
      int missing = 0;
      for (const auto* s : inputs) {
        missing += int(s->pos.is_invalid()) - int(s->neg.is_invalid());
      }
      return missing <= 0;
    }
    enum class Function { generate, transmit, carry_one };
    // Above a single cell's fan-in, combine the complemented outputs
    // of whole nibbles in one gate. T of zeros is an AND. G of ones is
    // an OR, and G for a low one followed by zeros is an AND.
    bool merge_nibbles(size_t low, size_t high, Function fn, Phased& out) {
      const auto groups = (high - low) / 4;
      if ((high - low) % 4 || groups > kVar.size() || fn == Function::carry_one) {
        return false;
      }
      const bool gen = fn == Function::generate;
      const bool ones = constant[low + 1];
      if (constant[low] != gen || (!gen && ones)
          || !std::all_of(constant.begin() + low + 1, constant.begin() + high, [ones](bool bit) { return bit == ones; })) {
        return false;
      }
      uint64_t truth = kVar[0];
      for (size_t i = 1; i < groups; ++i) {
        truth = ones ? truth & kVar[i] : truth | kVar[i];
      }
      const auto binding = bind_gate(build.tech, ~truth, groups);
      if (!binding.match || binding.match->neg) {
        return false;
      }
      std::array<Pin, kVar.size()> inputs;
      for (size_t i = low; i < high; i += 4) {
        auto& sub = ones || (i == low && gen) ? generate(i, i + 4) : propagate(i, i + 4);
        inputs[(i - low) / 4] = build.read(sub, true);
      }
      build.column = first + high - 1;
      build.row = 2;
      (binding.invert ? out.neg : out.pos) = build.gate_range({binding.match}, std::span(inputs).first(groups));
      return true;
    }

    // For a fixed addend, each bit folds the incoming carry with x using
    // AND (zero) or OR (one). Transmit is the AND of just the zero positions.
    // Try a single Liberty cell before splitting the span, keeping either phase.
    bool fixed_function(size_t low, size_t high, Function fn, Phased& out) {
      if (constant.empty()) {
        return false;
      }
      if (high - low > tmap::kMaxGatePins) {
        return merge_nibbles(low, high, fn, out);
      }
      std::array<Pin, tmap::kMaxGatePins> inputs;
      unsigned n = 0;
      bool all_and = true, all_or = true;
      uint64_t truth = kVar[0];
      for (auto i = low; i < high; ++i) {
        const bool one = constant[i];
        // A fixed carry stays fixed until a bit differs from it.
        const bool unchanged = !n && one == (fn == Function::carry_one);
        if (fn == Function::transmit ? one : unchanged) {
          continue;
        }
        if (n) {
          all_and &= !one;
          all_or &= one;
          if (n < kVar.size()) {
            truth = one ? truth | kVar[n] : truth & kVar[n];
          }
        }
        inputs[n++] = columns[i].first;
      }
      if (!n) {
        return true;  // empty G is zero, empty T or carry_one is one
      }
      if (n == 1) {
        out.pos = inputs.front();
        return true;
      }
      // The grouped index above six inputs represents a wide AND by
      // singleton groups and a wide OR by its De Morgan dual.
      unsigned neg = 0;
      if (n > kVar.size()) {
        if (!all_and && !all_or) {
          return false;
        }
        const uint64_t groups = ((uint64_t{1} << (4 * n)) - 1) / 15;
        truth = all_or ? ~groups : groups;
        neg = all_or ? (1u << n) - 1 : 0;
      }
      // Both phases feed the next prefix cell, XOR/XNOR or mux directly.
      // Compare the native gates: a NAND8 can be much faster than an AND8.
      Binding best;
      double cost = std::numeric_limits<double>::infinity();
      for (bool invert : {false, true}) {
        for (const auto& match : build.tech.matches(invert ? ~truth : truth, n)) {
          if (match.neg != neg) {
            continue;
          }
          const auto& gate = build.tech.gate(match.gate);
          const double score = build.tech.timed() ? *std::max_element(gate.delay.begin(), gate.delay.begin() + n) : gate.area;
          if (score < cost) {
            best = {&match, invert};
            cost = score;
          }
        }
      }
      if (!best.match) {
        return false;
      }
      build.column = first + high - 1;
      build.row = 1;
      auto native = *best.match;
      native.neg = 0;
      (best.invert ? out.neg : out.pos) = build.gate_range({&native}, std::span(inputs).first(n));
      return true;
    }

    Phased& propagate(size_t low, size_t high) {
      auto [at, fresh] = propagated.try_emplace({low, high});
      auto& out = at->second;
      if (!fresh || fixed_function(low, high, Function::transmit, out)) {
        return out;
      }
      if (high == low + 1) {
        const auto [a, b] = columns[low];
        if (b.is_invalid()) {
          out.pos = a;
        } else {
          build.column = first + low;
          if (inverted_inputs) {
            out.pos = build.gate(gates.nand, {a, b});
          } else {
            out.neg = build.gate(gates.nor, {a, b});
          }
        }
        return out;
      }
      const auto mid = middle(low, high);
      auto& upper = propagate(mid, high);
      auto& lower = propagate(low, mid);
      // An absent propagate is the identity (the column adds a fixed one).
      if (upper.none() || lower.none()) {
        return out = upper.none() ? lower : upper;
      }
      const bool direct = positive_is_cheaper({&upper, &lower});
      const auto u = build.read(upper, !direct), l = build.read(lower, !direct);
      build.row = std::bit_width(high - low - 1) + 1;
      build.column = first + high - 1;
      (direct ? out.neg : out.pos) = build.gate(direct ? gates.nand : gates.nor, {u, l});
      return out;
    }
    // Nothing when no carry can leave [low, high).
    Phased& generate(size_t low, size_t high) {
      auto [at, fresh] = generated.try_emplace({low, high});
      auto& out = at->second;
      if (!fresh || fixed_function(low, high, Function::generate, out)) {
        return out;
      }
      if (high == low + 1) {
        const auto [a, b] = columns[low];
        if (!b.is_invalid()) {
          build.column = first + low;
          if (inverted_inputs) {
            out.pos = build.gate(gates.nor, {a, b});
          } else {
            out.neg = build.gate(gates.nand, {a, b});
          }
        }
        return out;
      }
      const auto mid = middle(low, high);
      auto& upper = generate(mid, high);
      auto& lower = generate(low, mid);
      if (lower.none()) {
        return out = upper;
      }
      auto& through = propagate(mid, high);
      if (through.none()) {
        // x + 1 passes every incoming carry and generates a carry when x is set.
        const bool direct = positive_is_cheaper({&upper, &lower});
        const auto u = build.read(upper, !direct), l = build.read(lower, !direct);
        build.row = std::bit_width(high - low - 1) + 1;
        build.column = first + high - 1;
        (direct ? out.neg : out.pos) = build.gate(direct ? gates.nor : gates.nand, {u, l});
        return out;
      }
      const bool direct = upper.none() ? positive_is_cheaper({&through, &lower}) : positive_is_cheaper({&upper, &through, &lower});
      // The prefix recurrence is G_hi | (P_hi & G_lo). If no
      // compound gate implements the preferred phase, use two ordinary
      // gates and keep the resulting phase for the next level.
      if (!upper.none() && !(direct ? gates.aoi : gates.oai).match) {
        auto term = build.gate(direct ? gates.nand : gates.nor, {build.read(through, !direct), build.read(lower, !direct)});
        build.row = std::bit_width(high - low - 1) + 1;
        build.column = first + high - 1;
        (direct ? out.pos : out.neg) = build.gate(direct ? gates.nand : gates.nor, {build.read(upper, direct), term});
        return out;
      }
      const auto p = build.read(through, !direct), l = build.read(lower, !direct);
      const auto g = upper.none() ? Pin{} : build.read(upper, !direct);
      build.row = std::bit_width(high - low - 1) + 1;
      build.column = first + high - 1;
      auto& result = direct ? out.neg : out.pos;
      result = upper.none() ? build.gate(direct ? gates.nand : gates.nor, {p, l}) : build.gate(direct ? gates.aoi : gates.oai, {g, p, l});
      return out;
    }

    // Compute local carry assuming a one at the group boundary. When no
    // cell implements it directly, reuse the group's G and T for G | T.
    Phased carry_one(size_t low, size_t high) {
      Phased result;
      if (fixed_function(low, high, Function::carry_one, result)) {
        return result;
      }
      auto& t = propagate(low, high);
      auto& g = generate(low, high);
      if (t.none() || g.none()) {
        return t;
      }
      result.neg = build.gate(gates.nor, {build.read(g, false), build.read(t, false)});
      return result;
    }

    // Balanced splits of a multiple of four stay on group boundaries.
    // Only group carries cross a select block. Local sums for both possible
    // carries depend exclusively on the four data bits and the constant.
    Pin constant_sum(std::vector<Pin>& bits, bool export_carry, Binding xor2, Binding xnor2, Binding mux) {
      const size_t stride = mux.match ? 4 : 1;
      for (size_t base = 0; base < columns.size(); base += stride) {
        build.role = "cla";
        const auto cin = base ? generate(0, base) : Phased{};
        for (auto i = base; i < std::min(base + stride, columns.size()); ++i) {
          const auto x = columns[i].first;
          const auto parity = [&](const Phased& c, bool high = false) {
            build.role = "cpa";
            build.row = 2;
            build.column = first + i;
            if (c.none()) {
              return constant[i] != high ? build.inv(x) : x;
            }
            const bool neg = c.pos.is_invalid();
            return build.gate(constant[i] != neg ? xnor2 : xor2, {x, neg ? c.neg : c.pos});
          };
          if (i == base) {
            bits.push_back(parity(cin));
            continue;
          }
          build.role = "cla";
          auto lo = parity(generate(base, i));
          if (cin.none()) {
            bits.push_back(lo);
            continue;
          }
          build.role = "cla";
          auto hi = parity(carry_one(base, i), true);
          build.row = 3;
          bits.push_back(cin.pos.is_invalid() ? build.gate(mux, {hi, lo, cin.neg}) : build.gate(mux, {lo, hi, cin.pos}));
        }
      }
      if (export_carry && !columns.empty()) {
        build.role = "cla";
        return build.read(generate(0, columns.size()), false);
      }
      return {};
    }
  };
  struct Term {
    Pin pin;
    unsigned level;
    bool negative = false;
  };
  using Columns = std::vector<std::vector<Term>>;
  struct Sum_columns {
    Columns data;
    Pin carry;
    bool borrow;
  };
  Pin phased(const Term& term, bool negative = false) { return term.negative == negative ? term.pin : inv(term.pin); }
  Pin literal(bool one) { return gu::create_const(graph, *Dlop::create_integer(one)); }

  Sum_columns sum_columns(const partition::Region_body& rb, bool scalar_step) {
    const auto& out = rb.outputs.front();
    Columns columns(out.bits);
    std::vector<int64_t> bias(out.bits);
    const auto pins = out.src_driver.get_master_node().inp_pins_snapshot();
    Pin carry;
    bool borrow = false;
    for (const auto& sink : pins) {
      const auto d = sink.get_driver_pin();
      const bool subtract = Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0;
      if (d.is_const()) {
        const auto& value = gu::const_of(d);
        const int width = gu::bits_of(d);
        for (int i = 0; i < out.bits; ++i) {
          const int index = width && i >= width ? (gu::is_unsign(d) ? -1 : width - 1) : i;
          if (index >= 0 && value.bit_test(index)) {
            bias[i] += subtract ? -1 : 1;
          }
        }
        continue;
      }
      const auto& in = *std::ranges::find(rb.inputs, d, &partition::Region_body::Port::src_driver);
      // x +/- an unsigned bit starts with that bit as carry or borrow.
      if (in.bits == 1 && !in.sign && pins.size() == 2 && rb.inputs.size() == 2 && scalar_step) {
        const auto& other = pins.front() == sink ? pins.back() : pins.front();
        if (!Ntype::sink_bank(Ntype_op::Sum, other.get_port_id()) && gu::bits_of(other.get_driver_pin()) >= out.bits) {
          borrow = subtract;
          carry = bit(in.name, 0);
          continue;
        }
      }
      // A negative-weight bit contributes ~x - 1 at its own weight.
      // This also handles narrow signed operands without a replicated sign bus.
      for (int i = 0; i < std::min(in.bits, out.bits); ++i) {
        column = i;
        const bool negative = subtract != (in.sign && i == in.bits - 1 && i + 1 < out.bits);
        columns[i].push_back({bit(in.name, i), 0, negative});
        bias[i] -= negative;
      }
    }
    // Normalize the combined constant modulo the output width, including
    // negative corrections. A third low bit is a free carry-in.
    for (int i = 0; i < out.bits; ++i) {
      const bool one = bias[i] & 1;
      if (i + 1 < out.bits) {
        bias[i + 1] += (bias[i] - one) / 2;
      }
      if (one) {
        columns[i].push_back({literal(true), 0});
      }
    }
    if (columns[0].size() == 3 && columns[1].size() <= 2) {
      carry = phased(columns[0].back());
      columns[0].pop_back();
    }
    return {std::move(columns), carry, borrow};
  }

  // Two variable bits in every column: full adders in groups of `group` columns that ripple, each behind the carry of a small
  // lookahead. The groups are counted from the top, and the lowest one takes the columns that are left. One group is a ripple
  // adder. Returns the carry out of the last column when `export_carry` asks for it.
  Pin ripple_groups(const Columns& columns, Pin carry, int count, int group, bool export_carry, const auto& raw_pair, const Stage& half, const Stage& full,
                    std::vector<Pin>& bits) {
    Group_carries carries{*this, count - ((count - 1) / group) * group, group};
    for (const auto& terms : columns | std::views::take(count)) {
      for (auto* to : {&carries.x, &carries.y}) {
        const auto& term = to == &carries.x ? terms.front() : terms.back();
        to->push_back(term.negative ? Phased{{}, term.pin} : Phased{term.pin, {}});
      }
    }
    const double inverter = tech.gate(tech.inverter()).area;
    constexpr auto parity = kVar[0] ^ kVar[1];
    Phased c{carry, {}};
    for (int i = 0; i < count; ++i) {
      const bool first = i >= carries.low_group && (i - carries.low_group) % group == 0;
      if (first) {
        c = carries.generate(0, i);
      }
      role = "cpa";
      row = 0;
      column = i;
      auto &x = carries.x[i], &y = carries.y[i];
      if (!i && carry.is_valid() && carry.is_const()) {  // x + y + 1
        const auto sum = smallest(~parity, {&x, &y}), out = smallest(kVar[0] | kVar[1], {&x, &y});
        if (sum.match && out.match && sum.area + out.area < full.cell->area) {
          auto bit = build(sum, {&x, &y});
          bits.push_back(read(bit, false));
          carries.generated[{0, 1}] = c = build(out, {&x, &y});
          continue;
        }
      }
      const bool last = i + 1 == count ? !export_carry : i + 1 >= carries.low_group && (i + 1 - carries.low_group) % group == 0;
      if (last && !c.none()) {
        // Nothing reads the carry out of this column: two XOR cells can be smaller than an adder.
        const auto front = smallest(parity, {&x, &y});
        if (front.match) {
          const auto any = x.pos.is_invalid() ? x.neg : x.pos;
          Phased either = front.complement ? Phased{{}, any} : Phased{any, {}};  // a value in the phase `front` gives
          const auto back = smallest(parity, {&either, &c}, true);
          if (back.match && front.area + back.area < full.cell->area + inverter) {
            auto half_sum = build(front, {&x, &y});
            bits.push_back(build(smallest(parity, {&half_sum, &c}, true), {&half_sum, &c}).pos);
            c = {};
            continue;
          }
        }
      }
      // Sum and carry complement when all their inputs do. A stage takes the phase its carry comes in.
      const bool negative = !c.none() && c.pos.is_invalid();
      const auto& pair = c.none() ? half : full;
      const auto [s, out] = raw_pair(read(x, negative), read(y, negative), negative ? c.neg : c.pos);
      bits.push_back(pair.invert_sum != negative ? inv(s) : s);
      c = pair.invert_carry != negative ? Phased{{}, out} : Phased{out, {}};
      if (!i) {
        carries.generated[{0, 1}] = c;
      }
    }
    return export_carry ? read(c, false) : Pin{};
  }

  bool arithmetic(const partition::Region_body& rb, Stage half, Stage full, bool products, std::string_view recipe) {
    if (recipe == Plan::kLogic || !eligible(rb, half, full, products, tech)) {
      return false;
    }
    Lookahead look{*this, Lookahead::bind(tech), {}};
    look.topology = Lookahead::topology_of(recipe);
    const unsigned group = look.gates.complete() ? Plan::group(recipe) : 0;
    const auto xor2 = bind_gate(tech, kVar[0] ^ kVar[1], 2);
    const auto xnor2 = bind_gate(tech, ~(kVar[0] ^ kVar[1]), 2);
    // Keep parity off the carry path. A carry tree can use A|B for
    // propagation and start both AND and OR before the XOR is ready.
    // The final XOR/XNOR consumes whichever carry phase the tree supplies.
    const auto parallel_sum = [&](std::vector<Pin>& bits, bool export_carry) {
      for (size_t i = 0; i < look.columns.size(); ++i) {
        role = "cla";
        auto* cin = i ? &look.generate(0, i) : nullptr;
        role = "cpa";
        column = look.first + i;
        row = 0;
        const auto& [x, y] = look.columns[i];
        auto parity = y.is_invalid() ? x : gate(xor2, {x, y});
        if (cin && !cin->none()) {
          row = std::bit_width(look.columns.size()) + 2;
          parity = cin->pos.is_invalid() ? gate(xnor2, {parity, cin->neg}) : gate(xor2, {parity, cin->pos});
        }
        bits.push_back(parity);
      }
      if (export_carry) {
        role = "cla";
        auto& carry = look.generate(0, look.columns.size());
        return carry.none() ? gu::create_const(graph, *Dlop::create_integer(0)) : read(carry, false);
      }
      return Pin{};
    };
    // Add one or two bits per column, from `column` on, with the pins of the result in `bits`. The carry out of the last
    // column is returned. Groups after the first take their carry from the lookahead tree.
    const auto carry_chain = [&](auto& compress, std::vector<std::pair<Pin, Pin>> pairs, std::vector<Pin>& bits) {
      const auto first = column;
      const auto chain_row = row;
      look.first = first;
      look.columns = std::move(pairs);
      if (parallel && !look.columns.empty()) {
        return parallel_sum(bits, first + look.columns.size() < size_t(rb.outputs.front().bits));
      }
      Pin carry;
      for (size_t i = 0; i < look.columns.size(); ++i) {
        if (group && i && i % group == 0) {
          role = "cla";
          row = chain_row + 1;
          auto& g = look.generate(0, i);
          carry = g.none() ? Pin{} : read(g, false);
        }
        role = "cpa";
        row = chain_row;
        column = first + i;
        auto [a, b] = look.columns[i];
        if (b.is_invalid()) {
          std::swap(b, carry);
        }
        if (b.is_invalid()) {  // one bit and no carry
          bits.push_back(a);
          carry = {};
          continue;
        }
        auto stage = compress(a, b, carry, first + i + 1 < size_t(rb.outputs.front().bits));
        bits.push_back(stage.first);
        carry = stage.second;
      }
      return carry;
    };
    const auto& out = rb.outputs.front();
    std::shared_ptr<hhds::GraphIO> ha, fa;
    if (half.cell) {
      ha = tmap::declare_pair(library, *half.cell);
      if (full.cell) {
        fa = tmap::declare_pair(library, *full.cell);
      }
      if (!ha || (full.cell && !fa)) {
        return false;
      }
    }
    const auto generate = bind_gate(tech, and2, 2);
    const auto combine = bind_gate(tech, kVar[0] | (kVar[1] & kVar[2]), 3);
    const auto carry_or = bind_gate(tech, kVar[0] | kVar[1], 2);
    const auto raw_pair = [&](Pin x, Pin y, Pin z) {
      const bool three = !z.is_invalid();
      const auto& stage = three ? full : half;
      const auto& pair = *stage.cell;
      auto n = cell(three ? fa : ha, pair.area);
      x.connect_sink(n.create_sink_pin(pair.inputs[0]));
      y.connect_sink(n.create_sink_pin(pair.inputs[1]));
      if (pair.inputs.size() == 3) {
        if (!three) {
          z = gu::create_const(graph, *Dlop::create_integer(0));
        }
        z.connect_sink(n.create_sink_pin(pair.inputs[2]));
      }
      auto sum = pin(n, pair.lanes[stage.sum].output);
      auto carry = pin(n, pair.lanes[1 - stage.sum].output);
      return std::pair{sum, carry};
    };
    const auto paired = [&](Pin x, Pin y, Pin z, bool need_carry) {
      const auto& stage = z.is_invalid() ? half : full;
      auto [sum, carry] = raw_pair(x, y, z);
      return std::pair{stage.invert_sum ? inv(sum) : sum, need_carry && stage.invert_carry ? inv(carry) : carry};
    };
    const auto compress = [&](Pin x, Pin y, Pin z = Pin{}, bool need_carry = true) {
      const bool three = !z.is_invalid();
      if (full.cell || (!three && half.cell)) {
        return paired(x, y, z, need_carry);
      }
      if (half.cell) {
        const auto [p, g] = paired(x, y, {}, need_carry);
        const auto [sum, c] = paired(p, z, {}, need_carry);
        return std::pair{sum, need_carry ? gate(carry_or, {g, c}) : Pin{}};
      }
      const auto propagate = gate(xor2, {x, y});
      auto sum = three ? gate(xor2, {propagate, z}) : propagate;
      Pin carry;
      if (need_carry) {
        carry = gate(generate, {x, y});
        if (three) {
          carry = combine.match ? gate(combine, {carry, propagate, z}) : gate(carry_or, {carry, gate(generate, {propagate, z})});
        }
      }
      return std::pair{sum, carry};
    };
    // x + 0 + cin propagates through AND, x + 1 + cin through OR.
    // A fixed carry-in (including the start of a carry-select group) leaves
    // only a wire or inverter. An absent carry denotes zero.
    const auto fixed_stage = [&](Pin x, bool one, Pin cin, bool need, bool borrow = false, bool complement = false) -> std::pair<Pin, Pin> {
      if (cin.is_invalid() || cin.is_const()) {
        const bool high = !cin.is_invalid() && gu::const_of(cin).bit_test(0);
        return high == one ? std::pair{x, cin} : std::pair{inv(x), x};
      }
      if (!need && xor2.match && xnor2.match) {
        return {gate(one != complement ? xnor2 : xor2, {x, cin}), {}};
      }
      if (one && carry_or.match && xnor2.match) {
        return {gate(xnor2, {x, cin}), gate(carry_or, {x, cin})};
      }
      // De Morgan's dual provides OR even with only half adders.
      auto [s, c] = compress(one || borrow ? inv(x) : x, one ? inv(cin) : cin, {}, need);
      return {one || borrow ? inv(s) : s, one && need ? inv(c) : c};
    };
    const bool sum_op = gu::type_op_of(out.src_driver.get_master_node()) == Ntype_op::Sum;
    const auto reduce = [&](Columns& columns) {
      role = "csa";
      const auto majority = bind_gate(tech, (kVar[0] & kVar[1]) | (kVar[2] & (kVar[0] | kVar[1])), 3);
      const auto parity3 = bind_gate(tech, kVar[0] ^ kVar[1] ^ kVar[2], 3);
      const bool split = parallel && !paired_tree;
      if (paired_tree) {
        qor.ware_selected = "paired-product-parallel";
      } else if (split) {
        qor.ware_selected = strong ? "parallel-product-strong" : "parallel-product";
      }
      // Plan the column heights backward from two: 2, 3, 4, 6, 9, ... Each stage only reduces what is over its height,
      // counting the carries that arrive in the same stage, so the depth grows with the logarithm of the width. Without
      // half adders a carry into a column of two costs one more stage per column.
      size_t height = 0;
      for (const auto& c : columns) {
        height = std::max(height, c.size());
      }
      std::vector<size_t> targets;
      for (size_t h = 2; h < height; h += h / 2) {
        targets.push_back(h);
      }
      for (const auto target : targets | std::views::reverse) {
        ++row;
        Columns next(columns.size());
        for (column = 0; column < columns.size(); ++column) {
          auto& in = columns[column];
          auto& reduced = next[column];
          std::ranges::stable_sort(in, {}, &Term::level);
          size_t j = 0;
          while (in.size() - j + reduced.size() > target) {
            // An isolated triple at the bottom of a sum can finish this bit here.
            const bool two = in.size() - j + reduced.size() == target + 1 && !(target == 2 && reduced.empty() && !column);
            const auto level = in.at(j + (two ? 1 : 2)).level + 1;
            const bool keep_carry = column + 1 < columns.size();
            // A correction bit is always one. Fold it before binding a
            // compressor so narrow signed inputs need no tied adder chain.
            const size_t end = j + (two ? 2 : 3);
            if (sum_op && in[end - 1].pin.is_const()) {
              auto [sum, co] = fixed_stage(phased(in[j]), true, two ? Pin{} : phased(in[j + 1]), keep_carry);
              reduced.push_back({sum, level});
              if (keep_carry) {
                next[column + 1].push_back({co, level});
              }
              j = end;
              continue;
            }
            // Both majority and three-input parity complement when all
            // three inputs complement. Keep each lane in its native phase
            // until a consumer really needs an inverter. A half adder
            // still needs positive operands (its carry is an AND).
            const auto& stage = two ? half : full;
            const bool negative_inputs = !two && !split && stage.cell && in[j].negative + in[j + 1].negative + in[j + 2].negative >= 2;
            auto x = phased(in[j], negative_inputs);
            auto y = phased(in[j + 1], negative_inputs);
            auto z = two ? Pin{} : phased(in[j + 2], negative_inputs);
            if (split) {
              // Majority and parity can start independently. In a pair
              // of XORs, leave the last arriving bit for the second one.
              auto sum = two ? gate(xor2, {x, y}) : parity3.match ? gate(parity3, {x, y, z}) : gate(xor2, {gate(xor2, {x, y}), z});
              reduced.push_back({sum, level + !two});
              if (keep_carry) {
                auto co = two              ? gate(generate, {x, y})
                          : majority.match ? gate(majority, {x, y, z})
                                           : gate(carry_or, {gate(generate, {x, y}), gate(generate, {gate(carry_or, {x, y}), z})});
                next[column + 1].push_back({co, level});
              }
              j += two ? 2 : 3;
              continue;
            }
            auto [sum, carry] = stage.cell ? raw_pair(x, y, z) : compress(x, y, z, keep_carry);
            j += two ? 2 : 3;
            reduced.push_back({sum, level + (paired_tree && !two), negative_inputs != stage.invert_sum});
            if (keep_carry) {
              next[column + 1].push_back({carry, level, negative_inputs != stage.invert_carry});
            }
          }
          reduced.insert(reduced.end(), in.begin() + j, in.end());
        }
        columns.swap(next);
      }
    };
    std::vector<Pin> bits;
    if (sum_op) {
      qor.ware_selected = half.cell ? "paired-add" : "gate-add";
      const bool variable_skip = recipe == "cska_variable";
      const bool skip = recipe == "cska" || variable_skip;
      const bool dual = recipe == "csla";
      auto [columns, carry, borrow] = sum_columns(rb, half.cell && !skip && !dual);
      if (std::ranges::any_of(columns, [](const auto& c) { return c.size() > 2; })) {
        reduce(columns);
      }
      int count = out.bits;
      while (count && (columns[count - 1].empty() || (columns[count - 1].size() == 1 && columns[count - 1][0].pin.is_const()))) {
        --count;
      }
      const bool export_carry = count < out.bits;
      row = 0;
      role = "cpa";
      if (parallel) {
        // One inverting input load per bit. Dual AND/OR leaves use
        // negative operands directly and the two parity inversions cancel.
        look.inverted_inputs = true;
        role = "input";
        for (int i = 0; i < count; ++i) {
          column = i;
          auto x = inv(columns[i][0].pin);
          auto y = inv(columns[i][1].pin);
          look.columns.emplace_back(x, y);
        }
        auto last = parallel_sum(bits, export_carry);
        if (export_carry) {
          bits.push_back(last);
        }
        qor.ware_selected = "parallel-add-" + std::string(recipe);
        publish(out.name, bits, out.sign);
        return true;
      }
      const int boundary = group ? ((count - 1) / group) * group : 0;
      const auto mux = bind_gate(tech, mux2, 3);
      const auto finish = [&](Pin last) {
        for (int i = count; i < out.bits; ++i) {
          column = i;
          const bool one = !columns[i].empty();
          bits.push_back(last.is_invalid() ? literal(one) : one ? inv(last) : last);
          if (!one) {
            last = {};
          }
        }
      };
      // Only one variable operand: every live column is x or x+1.
      // Keep the low wires out of both the prefix and speculative sums.
      if ((dual || recipe == "carry1" || recipe == "sklansky") && look.gates.complete() && xor2.match && xnor2.match && (!dual || mux.match)
          && rb.inputs.size() == 1 && carry.is_invalid()
          && std::ranges::all_of(columns | std::views::take(count), [](const auto& c) { return c.size() == 1 || c[1].pin.is_const(); })) {
        for (int i = 0; i < count; ++i) {
          column = i;
          auto x = phased(columns[i][0]);
          const bool one = columns[i].size() == 2;
          if (!one && look.constant.empty()) {
            bits.push_back(x);
            continue;
          }
          look.constant.push_back(one);
          look.columns.emplace_back(x, Pin{});
        }
        look.first = bits.size();
        finish(look.constant_sum(bits, export_carry, xor2, xnor2, dual ? mux : Binding{}));
        qor.ware_selected = dual ? "constant-add-csla" : "constant-add-prefix";
        publish(out.name, bits, out.sign);
        return true;
      }
      const bool plain = std::ranges::all_of(columns | std::views::take(count),
                                             [](const auto& c) { return c.size() == 2 && !c.front().pin.is_const() && !c.back().pin.is_const(); });
      const bool grouped = group > 1 && count > int(group) + 1;
      if (plain && count && group != 1 && !borrow && !skip && !dual && full.cell && half.cell
          && (!grouped || bind_gate(tech, kVar[0] | (kVar[1] & kVar[2]), 3).match)) {
        finish(ripple_groups(columns, carry, count, grouped ? int(group) : count, export_carry, raw_pair, half, full, bits));
        if (grouped) {
          qor.ware_selected += std::format("-carry{}", group);
        }
        publish(out.name, bits, out.sign);
        return true;
      }
      const auto nand = bind_gate(tech, ~and2, 2);
      const auto select = [&](Pin low, Pin high, Phased& control) {
        if (control.pos.is_const()) {
          return gu::const_of(control.pos).bit_test(0) ? high : low;
        }
        if (mux.match) {
          return gate(mux, {low, high, control.pos});
        }
        auto x = gate(nand, {low, read(control, true)});
        auto y = gate(nand, {high, control.pos});
        return gate(nand, {x, y});
      };
      const bool phased_prefix = group == 1 && half.cell && xor2.match && xnor2.match && (half.invert_sum || half.invert_carry);
      Pin speculative, skip_all;
      Phased incoming;
      int begin = 0, end = std::min(4, count);
      for (int i = 0; i < count; ++i) {
        column = i;
        row = 0;
        role = "cpa";
        auto& terms = columns[i];
        if (terms.front().pin.is_const()) {
          std::swap(terms.front(), terms.back());
        }
        auto x = phased(terms[0]);
        const bool fixed = terms.size() == 1 || terms[1].pin.is_const();
        const bool one = fixed && terms.size() == 2;
        auto y = fixed ? Pin{} : phased(terms[1]);
        const auto stage = [&](Pin cin, bool need = true, bool complement = false) {
          return fixed ? fixed_stage(x, one, cin, need, borrow, complement) : compress(x, y, cin, need);
        };
        // The first group has no incoming bit to skip or speculate on.
        // Later groups either bypass a propagate run or compute both cases.
        if ((skip || dual) && i == end) {
          begin = carry.is_invalid() ? 0 : i;
          const auto length = variable_skip ? std::min(8, 2 + std::min(i, count - i) / 3) : 4;
          end = std::min(count, i + length);
          incoming = {carry.is_invalid() ? literal(false) : carry, {}};
          skip_all = {};
          if (begin && dual) {
            carry = gu::create_const(graph, *Dlop::create_integer(0));
            speculative = gu::create_const(graph, *Dlop::create_integer(1));
          }
        }
        if (begin && dual) {
          auto [lo, c0] = stage(carry);
          row = 1;
          auto [hi, c1] = stage(speculative);
          row = 2;
          bits.push_back(select(lo, hi, incoming));
          speculative = c1;
          carry = i + 1 == end && (end < count || export_carry) ? select(c0, c1, incoming) : c0;
          continue;
        }
        if (begin && skip && (end < count || export_carry)) {
          row = 1;
          auto p = fixed ? (one ? inv(x) : x) : xor2.match ? gate(xor2, {x, y}) : compress(x, y, {}, false).first;
          skip_all = i == begin ? p : gate(bind_gate(tech, and2, 2), {skip_all, p});
          row = 0;
        }
        look.columns.emplace_back(x, y);
        if (one) {
          look.generated[{i, i + 1}].pos = x;
          look.propagated[{i, i + 1}] = {};
        } else if (borrow) {
          look.propagated[{i, i + 1}].neg = x;
        }
        const bool need = i + 1 < count ? !fixed || !group || (i + 1) % group != 0 || !i : export_carry;
        const bool prefix_bit = !fixed && i < boundary && (i || carry.is_invalid()) && group == 1;
        bool complement = false;
        const bool final_sum = !fixed && phased_prefix && i && i == count - 1 && !export_carry;
        if (group && i && i % group == 0) {
          role = "cla";
          auto& cin = look.generate(0, i);
          const bool absorb = (phased_prefix && prefix_bit) || final_sum || (fixed && !need && xor2.match && xnor2.match);
          complement = absorb && cin.pos.is_invalid();
          carry = cin.none() ? Pin{} : read(cin, complement);
          column = i;
          row = std::bit_width(unsigned(count)) + 2;
          role = "cpa";
        }
        if (final_sum && !carry.is_invalid()) {
          // Compute the last propagate in parallel with the tree. Only the sum
          // is observed, so an XOR can finish it without another carry stage.
          bits.push_back(gate(complement ? xnor2 : xor2, {gate(xor2, {x, y}), carry}));
        } else if (prefix_bit) {
          // An HA supplies both P and G with one physical input load. Keep
          // inverted lanes in their native phases when the sum XOR can absorb
          // the polarity. The tree already accepts either phase.
          auto [p, g] = phased_prefix ? raw_pair(x, y, {}) : compress(x, y);
          auto& prop = look.propagated[{i, i + 1}];
          auto& gen = look.generated[{i, i + 1}];
          const bool negative = phased_prefix && half.invert_sum;
          (negative ? prop.neg : prop.pos) = p;
          (phased_prefix && half.invert_carry ? gen.neg : gen.pos) = g;
          row = std::bit_width(unsigned(count)) + 2;
          if (carry.is_invalid()) {
            bits.push_back(read(prop, false));
          } else {
            bits.push_back(xor2.match ? gate(complement != negative ? xnor2 : xor2, {p, carry}) : compress(p, carry).first);
          }
        } else {
          auto [sum, next] = stage(carry, need, complement);
          bits.push_back(sum);
          carry = next;
          if (begin && skip && i + 1 == end && (end < count || export_carry)) {
            row = 2;
            Phased propagate{skip_all, {}};
            carry = select(next.is_invalid() ? literal(false) : next, incoming.pos, propagate);
          }
          if (!i) {
            look.generated[{0, 1}].pos = carry;
          }
        }
      }
      if (skip || dual) {
        qor.ware_selected += "-" + std::string(recipe);
      }
      finish(carry);
    } else {
      // Reduce only columns that can reach a live output bit. A wider result
      // extends the product once, after reduction, rather than extending each row.
      const auto& a = rb.inputs[0];
      const auto& b = rb.inputs[1];
      const int width = std::min(out.bits, a.bits + b.bits);
      Columns columns(width);
      qor.ware_selected = half.cell ? "paired-product" : "gate-product";
      role = "pp";
      const auto negative = bind_gate(tech, ~and2, 2);
      std::vector<Pin> rhs;
      for (int j = 0; j < std::min(b.bits, width); ++j) {
        rhs.push_back(bit(b.name, j));
      }
      for (int i = 0; i < std::min(a.bits, width); ++i) {
        auto x = bit(a.name, i);
        row = i;
        for (int j = 0; j < std::min(b.bits, width - i); ++j) {
          column = i + j;
          const bool complement = (a.sign && i == a.bits - 1) != (b.sign && j == b.bits - 1);
          columns[column].push_back({gate(complement ? negative : generate, {x, rhs[j]}), 0});
        }
      }
      // Baugh-Wooley: each complemented term adds one at its own weight.
      // Negating that bias modulo 2^(m+n) adds the top bit and one bit
      // at each signed input's sign position. Fold coincident bits here.
      const auto correction = [&](int index) {
        if (index < width) {
          columns[index].push_back({gu::create_const(graph, *Dlop::create_integer(1)), 0});
        }
      };
      if (a.sign || b.sign) {
        correction(a.bits + b.bits - 1);
        if (a.sign && b.sign && a.bits == b.bits) {
          correction(a.bits);
        } else {
          if (a.sign) {
            correction(a.bits - 1);
          }
          if (b.sign) {
            correction(b.bits - 1);
          }
        }
      }
      reduce(columns);
      ++row;
      column = 0;
      while (column < columns.size() && columns[column].size() == 1) {
        bits.push_back(phased(columns[column++].front()));
      }
      // The top column holds only the carry of the one below it when compression left it empty.
      std::vector<std::pair<Pin, Pin>> pairs;
      for (size_t i = column; i < columns.size() && !columns[i].empty(); ++i) {
        column = i;
        auto x = phased(columns[i][0]);
        pairs.emplace_back(x, columns[i].size() == 2 ? phased(columns[i][1]) : Pin{});
      }
      column = bits.size();
      const auto carry = carry_chain(compress, std::move(pairs), bits);
      if (bits.size() < columns.size()) {
        bits.push_back(carry);
      }
      if (out.bits > width) {
        bits.resize(out.bits, a.sign || b.sign ? bits.back() : gu::create_const(graph, *Dlop::create_integer(0)));
      }
    }
    if (group) {
      qor.ware_selected += recipe.starts_with("carry") || recipe == Plan::kFastest ? std::format("-carry{}", group) : "-" + std::string(recipe);
    }
    publish(out.name, bits, out.sign);
    return true;
  }
  // A balanced decode shares the low and high products across words.
  // Only the last group can be incomplete at non-power-of-two depth.
  struct Decoder {
    Binding product;
    unsigned fanout;
    Binding predecode{};
    std::span<const Pin> enables{};
  };
  std::vector<Pin> decode_rows(std::span<const Pin> address, int rows, Binding land, Decoder decoder) {
    std::vector<std::vector<Pin>> groups;
    column = row = 0;
    // A wider first level trades address fanout for one less stage.
    // Use three-bit predecoders, or a single four-bit decode.
    const unsigned width = decoder.predecode.match ? tech.gate(decoder.predecode.match->gate).pins : 1;
    for (size_t j = 0; j < address.size();) {
      if (width == 1 || j + width > address.size()) {
        groups.push_back({inv(address[j]), address[j]});
        ++j;
        continue;
      }
      auto& group = groups.emplace_back();
      std::array<Pin, 4> low, terms;
      for (unsigned i = 0; i < width; ++i) {
        low[i] = inv(address[j + i]);
      }
      auto loads = width == address.size() ? decoder.fanout : 0;
      for (unsigned code = 0; code < std::min(unsigned(rows), 1u << width); ++code) {
        row = code;
        for (unsigned i = 0; i < width; ++i) {
          terms[i] = (code >> i) & 1 ? address[j + i] : low[i];
        }
        group.push_back(gate_range(decoder.predecode, std::span(terms).first(width), loads));
      }
      j += width;
    }
    while (groups.size() > 1) {
      std::vector<std::vector<Pin>> next;
      for (size_t j = 0; j < groups.size(); j += 2) {
        if (j + 1 == groups.size()) {
          next.push_back(std::move(groups[j]));
          break;
        }
        const bool fold = groups.size() == 2 && !decoder.enables.empty();
        const auto lanes = fold ? decoder.enables.size() : 1;
        auto& group = next.emplace_back();
        for (auto hi : groups[j + 1]) {
          for (auto lo : groups[j]) {
            if (group.size() >= unsigned(rows) * lanes) {
              break;
            }
            row = group.size() / lanes;
            if (fold) {
              for (auto en : decoder.enables) {
                group.push_back(gate(decoder.product, {lo, hi, en}, decoder.fanout));
              }
            } else {
              group.push_back(gate(land, {lo, hi}, groups.size() == 2 ? decoder.fanout : 0));
            }
          }
        }
      }
      groups.swap(next);
    }
    return std::move(groups.front());
  }

  // Address bits a muxed read consumes in front of its decoder.
  int mux_low_bits() const { return bind_gate(tech, mux4, 6).match ? 2 : 1; }

  void regfile(const Register_file& spec, Bank_plan plan, const liberty::Dff_cell& ff, const std::array<std::optional<liberty::Dff_cell>, 2>& async,
               const std::optional<liberty::Icg_cell>& icg) {
    const bool hybrid = plan.tree == Read_tree::hybrid;
    const bool muxed = plan.tree == Read_tree::muxed;
    const bool quad = plan.tree == Read_tree::quad || (muxed && mux_low_bits() == 2);
    const bool narrow = plan.tree == Read_tree::narrow;
    const auto land = bind_gate(tech, and2, 2), lor = bind_gate(tech, kVar[0] | kVar[1], 2);
    const auto mux_four = bind_gate(tech, mux4, 6);
    const auto mux = bind_gate(tech, mux2, 3), nmux = bind_gate(tech, ~mux2, 3);
    const auto nand = bind_gate(tech, ~and2, 2);
    const auto read_nand = narrow ? extend(tech, nand, ~(and2 & kVar[2]), 2, 1) : nand;
    constexpr auto pairs = and2 | (kVar[2] & kVar[3]);
    const auto ao = bind_gate(tech, pairs, 4), aoi = bind_gate(tech, ~pairs, 4);
    const auto wide = bind_gate(tech, ~(pairs | (kVar[4] & kVar[5])), 6);
    const auto xor2 = bind_gate(tech, kVar[0] ^ kVar[1], 2);
    auto constant = [&](bool value) { return gu::create_const(graph, *Dlop::create_integer(value)); };
    const auto idle_controls = [&](Node n, const liberty::Dff_cell& master) {
      for (const bool value : {false, true}) {
        if (!master.reset_pin(value).empty()) {
          constant(master.reset_low(value)).connect_sink(n.create_sink_pin(master.reset_pin(value)));
        }
      }
    };
    auto either = [&](Pin a, Pin b) { return lor.match ? gate(lor, {a, b}) : gate(nand, {inv(a), inv(b)}); };
    // Bind the mux and flop together. With a negative D-to-Q arc,
    // a single AOI cell both selects the word and supplies its phase.
    auto choose = [&](Pin a, Pin b, Phased& sel, bool negative = false) {
      const auto m = negative ? nmux : mux, pair = negative ? aoi : ao;
      auto yes = read(sel, false);
      if (m.match && (!m.invert || !pair.match || pair.invert)) {
        return gate(m, {a, b, yes});
      }
      auto no = read(sel, true);
      if (pair.match) {
        return gate(pair, {a, no, b, yes});
      }
      auto x = gate(nand, {a, no}), y = gate(nand, {b, yes});
      auto result = gate(nand, {x, y});
      return negative ? inv(result) : result;
    };
    auto clk = graph.get_input_pin("clk");
    gu::add_signal_roles(clk, attrs::signal_clock);
    Phased reset;
    if (spec.reset) {
      reset.pos = bit("memory_14", 0);
    }
    const int lane_width = spec.bits / spec.lanes;
    const bool sync_reset = spec.reset && !spec.async;
    std::vector<std::vector<Pin>> addresses(spec.writes), data(spec.writes), enables(spec.writes);
    std::vector<std::vector<Phased>> select(spec.writes);
    for (int w = 0; w < spec.writes; ++w) {
      role = "dec";
      row = column = 0;
      for (int i = 0; i < spec.address; ++i) {
        addresses[w].push_back(bit(std::format("wr_addr_{}", w), i));
      }
      // A word select can include the write enable in the decoder.
      // Try one level for short addresses. On wider banks or libraries
      // without such a cell, share the factored decoder across lanes.
      uint64_t mask = kVar[0];
      for (int j = 1; j <= spec.address && j < 6; ++j) {
        mask &= kVar[j];
      }
      const auto flat = spec.address < 6 && spec.lanes == 1 && spec.enable[w].front() >= 0 ? bind_gate(tech, mask, spec.address + 1) : Binding{};
      for (auto idx : spec.enable[w]) {
        enables[w].push_back(idx < 0 ? constant(idx == -1) : bit(std::format("wr_enable_{}", w), idx));
      }
      // Fold each lane enable into the final high/low product when possible.
      const auto enabled = bind_gate(tech, and2 & kVar[2], 3);
      // A short lane fits the reference load. Avoid increasing the
      // predecoder load to drive a single clock gate or a narrow mask.
      const unsigned loads = !plan.gated && lane_width > 4 ? lane_width : 0;
      const bool fold = spec.address >= 2 && enabled.match && !enabled.invert;
      std::vector<Pin> selected, low;
      if (flat.match && !flat.invert) {
        for (auto a : addresses[w]) {
          low.push_back(inv(a));
        }
      } else {
        selected = decode_rows(addresses[w], spec.rows, land, fold ? Decoder{enabled, loads, {}, enables[w]} : Decoder{});
      }
      for (int r = 0; r < spec.rows; ++r) {
        row = r;
        for (int lane = 0; lane < spec.lanes; ++lane) {
          Pin active;
          if (low.empty()) {
            active = fold ? selected[r * spec.lanes + lane] : gate(land, {selected[r], enables[w][lane]}, loads);
          } else {
            std::array<Pin, 6> terms;
            for (int j = 0; j < spec.address; ++j) {
              terms[j] = ((r >> j) & 1) ? addresses[w][j] : low[j];
            }
            terms[spec.address] = enables[w][lane];
            active = gate_range(flat, std::span(terms).first(spec.address + 1), loads);
          }
          select[w].push_back({active, {}});
        }
      }
      row = 0;
      const auto din = std::format("wr_din_{}", w);
      const auto width = gu::bits_of(graph.get_input_pin(din));
      for (int i = 0; i < spec.bits; ++i) {
        column = i + 1;
        data[w].push_back(i < width ? bit(din, i) : constant(false));
      }
    }
    std::vector<std::vector<Pin>> columns(spec.bits);
    role = "hold";
    const auto init = [&](int r, int i) { return !spec.initial.empty() && spec.initial[r * spec.bits + i]; };
    // A common reset word is another write at the column entrance.
    bool shared = sync_reset && spec.writes == 1;
    for (int r = 1; r < spec.rows && shared; ++r) {
      for (int i = 0; i < spec.bits; ++i) {
        shared &= init(r, i) == init(0, i);
      }
    }
    auto write_data = data;
    if (shared) {
      for (auto& s : select.front()) {
        s.pos = either(s.pos, reset.pos);
      }
      for (int i = 0; i < spec.bits; ++i) {
        column = i + 1;
        write_data[0][i] = init(0, i) ? either(data[0][i], reset.pos) : gate(land, {data[0][i], read(reset, true)});
      }
    }
    if (plan.gated && ff.q_inverted) {
      for (auto& d : write_data.front()) {
        d = inv(d, spec.rows);  // one column of storage bits
      }
    }
    for (int r = 0; r < spec.rows; ++r) {
      row = r;
      std::vector<Pin> clocks(spec.lanes, clk);
      if (plan.gated) {
        column = 0;
        for (int lane = 0; lane < spec.lanes; ++lane) {
          // The mapper gives the gate of a stored word this name. The same name is the same check to the design timer.
          auto g = cell(liberty::create_icg_io(library, *icg), icg->area, std::format("_mem[{}]_clkgate__icg{}", r, lane ? std::to_string(lane) : ""));
          clk.connect_sink(g.create_sink_pin(icg->clk_pin));
          select[0][r * spec.lanes + lane].pos.connect_sink(g.create_sink_pin(icg->en_pin));
          if (!icg->test_pin.empty()) {
            constant(false).connect_sink(g.create_sink_pin(icg->test_pin));
          }
          clocks[lane] = pin(g, icg->out_pin);
          gu::add_signal_roles(clocks[lane], attrs::signal_clock);
        }
      }
      auto origin = std::format("_mem[{}]", r);
      for (int i = 0; i < spec.bits; ++i) {
        column = i + 1;
        const bool value = init(r, i);
        const auto& master = spec.async ? *async[value] : ff;
        auto n = cell(liberty::create_dff_io(library, master), master.area, std::format("{}[{}]", origin, i));
        n.attr(attrs::aggregate_origin).set(origin);
        n.attr(attrs::aggregate_extent).set(spec.bits);
        n.attr(attrs::aggregate_source_index).set(r);
        n.attr(attrs::aggregate_lane_ordinal).set(i);
        n.attr(attrs::aggregate_bit_offset).set(i);
        n.attr(attrs::aggregate_bit_width).set(1);
        clocks[i / lane_width].connect_sink(n.create_sink_pin(master.clk_pin));
        if (spec.async) {
          read(reset, master.reset_low(value)).connect_sink(n.create_sink_pin(master.reset_pin(value)));
          if (!master.reset_pin(!value).empty()) {
            constant(master.reset_low(!value)).connect_sink(n.create_sink_pin(master.reset_pin(!value)));
          }
        } else {
          idle_controls(n, master);
        }
        auto d = pin(n, master.q_pin);
        columns[i].push_back(d);
        if (plan.gated) {
          write_data[0][i].connect_sink(n.create_sink_pin(master.d_pin));
          continue;
        }
        // Increasing port order gives the last enabled writer priority per lane.
        int last = spec.writes - 1;
        while (last >= 0 && spec.enable[last][i / lane_width] == -2) {
          --last;
        }
        if (last < 0 && master.q_inverted) {
          d = inv(d);
        }
        for (int w = 0; w <= last; ++w) {
          if (spec.enable[w][i / lane_width] != -2) {
            d = choose(d, write_data[w][i], select[w][r * spec.lanes + i / lane_width], master.q_inverted && w == last);
          }
        }
        if (sync_reset && !shared) {
          d = value != master.q_inverted ? either(d, reset.pos) : gate(land, {d, read(reset, true)});
        }
        d.connect_sink(n.create_sink_pin(master.d_pin));
      }
    }
    // One-hot local products, then a reduction in alternating phases.
    // Pick the largest available reduction of each polarity up to six.
    std::array<std::array<Binding, 7>, 2> reductions{};
    uint64_t all = kVar[0], any = kVar[0];
    for (unsigned n = 2; n <= 6; ++n) {
      all &= kVar[n - 1];
      any |= kVar[n - 1];
      reductions[0][n] = bind_gate(tech, ~any, n);
      reductions[1][n] = bind_gate(tech, ~all, n);
    }
    const bool onehot = plan.tree != Read_tree::binary && plan.tree != Read_tree::quad;
    const unsigned group = wide.match && !wide.invert && (!narrow || !aoi.match) ? 3 : aoi.match ? 2 : 1;
    for (int port = 0; port < spec.reads; ++port) {
      const auto read_role = std::format("rd{}", port);
      role = read_role;
      row = column = 0;
      std::vector<Pin> addr;
      for (int j = 0; j < spec.address; ++j) {
        addr.push_back(bit(std::format("rd_addr_{}", port), j));
      }
      const int low_bits = muxed ? mux_low_bits() : 0;
      const int groups = (spec.rows + (1 << low_bits) - 1) >> low_bits;
      const auto local_bits = hybrid ? 3 : spec.address - low_bits;
      const int local_rows = hybrid ? 8 : groups;
      const unsigned loads = spec.bits * ((groups + local_rows - 1) / local_rows);
      auto decoded = onehot ? decode_rows(std::span(addr).subspan(low_bits, local_bits), local_rows, land, {{}, loads, plan.predecode}) : std::vector<Pin>{};
      std::vector<Phased> controls;
      for (auto a : addr) {
        controls.push_back({a, {}});
      }
      std::vector<std::vector<Phased>> bypass(spec.writes);
      for (int w = 0; w < spec.writes; ++w) {
        if (!spec.forward[port * spec.writes + w]) {
          continue;
        }
        std::vector<Pin> equal;
        for (int j = 0; j < spec.address; ++j) {
          auto x = addr[j], y = addresses[w][j];
          if (xor2.match) {
            equal.push_back(inv(gate(xor2, {x, y})));
          } else {
            equal.push_back(either(gate(land, {x, y}), gate(land, {inv(x), inv(y)})));
          }
        }
        while (equal.size() > 1) {
          std::vector<Pin> next;
          for (size_t j = 0; j < equal.size(); j += 2) {
            next.push_back(j + 1 == equal.size() ? equal[j] : gate(land, {equal[j], equal[j + 1]}));
          }
          equal.swap(next);
        }
        for (auto en : enables[w]) {
          bypass[w].push_back({gate(land, {equal.front(), en}), {}});
        }
      }
      Phased enabled;
      if (spec.read_enable[port] && spec.sync[port]) {
        enabled.pos = bit(std::format("rd_enable_{}", port), 0);
      }
      std::vector<Pin> bits;
      for (int i = 0; i < spec.bits; ++i) {
        column = i + 1;
        Pin result;
        std::vector<Pin> words;
        const auto select_words = [&](std::vector<Pin>& level, int from, int to) {
          for (int j = from; j < to; ++j) {
            if (quad && j + 1 < to) {
              // Consume two address bits. Repeat the last word in an
              // incomplete group only for addresses outside the array.
              for (size_t k = 0; k < level.size(); k += 4) {
                row = (k + 1) << j;
                auto word = [&](size_t x) { return level[std::min(k + x, level.size() - 1)]; };
                level[k / 4] = gate(mux_four, {word(0), word(1), word(2), word(3), controls[j].pos, controls[j + 1].pos});
              }
              level.resize((level.size() + 3) / 4);
              ++j;
              continue;
            }
            for (size_t k = 0; k < level.size(); k += 2) {
              row = (k + 1) << j;
              level[k / 2] = k + 1 < level.size() ? choose(level[k], level[k + 1], controls[j]) : level[k];
            }
            level.resize((level.size() + 1) / 2);
          }
        };
        auto v = columns[i];
        select_words(v, 0, low_bits);
        if (onehot) {
          for (size_t base = 0; base < v.size(); base += local_rows) {
            auto slice = std::span(v).subspan(base, std::min<size_t>(local_rows, v.size() - base));
            std::vector<Pin> level;
            for (size_t j = 0; j < slice.size(); j += group) {
              row = ((base + j) << low_bits) + 1;
              if (j + 2 < slice.size() && group == 3) {
                level.push_back(gate(wide, {slice[j], decoded[j], slice[j + 1], decoded[j + 1], slice[j + 2], decoded[j + 2]}));
              } else if (j + 1 < slice.size() && aoi.match) {
                level.push_back(gate(aoi, {slice[j], decoded[j], slice[j + 1], decoded[j + 1]}));
              } else {
                level.push_back(gate(read_nand, {slice[j], decoded[j]}));
              }
            }
            bool negative = true;
            for (unsigned pitch = group; level.size() > 1; negative = !negative) {
              std::vector<Pin> next;
              unsigned width = narrow ? 4 : 6;
              while (width > 2 && !reductions[negative][width].match) {
                --width;
              }
              for (size_t j = 0; j < level.size();) {
                row = std::min<size_t>(spec.rows - 1, (base + (j + 1) * pitch) << low_bits);
                unsigned n = std::min<size_t>(width, level.size() - j);
                while (n > 1 && !reductions[negative][n].match) {
                  --n;
                }
                next.push_back(n == 1 ? inv(level[j]) : gate_range(reductions[negative][n], std::span(level).subspan(j, n)));
                j += n;
              }
              pitch *= width;
              level.swap(next);
            }

            words.push_back(negative ? inv(level.front()) : level.front());
          }
        } else {
          words = v;
        }
        select_words(words, onehot ? low_bits + local_bits : 0, spec.address);

        result = words.front();
        row = spec.rows + port;
        for (int w = 0; w < spec.writes; ++w) {
          if (!bypass[w].empty()) {
            result = choose(result, data[w][i], bypass[w][i / lane_width]);
          }
        }
        if (spec.sync[port]) {
          auto n = cell(liberty::create_dff_io(library, ff), ff.area);
          clk.connect_sink(n.create_sink_pin(ff.clk_pin));
          idle_controls(n, ff);
          auto q = pin(n, ff.q_pin);
          auto d = enabled.none() ? (ff.q_inverted ? inv(result) : result) : choose(q, result, enabled, ff.q_inverted);
          d.connect_sink(n.create_sink_pin(ff.d_pin));
          result = q;
        }
        bits.push_back(result);
      }
      publish(std::format("rd_dout_{}", port), bits);
    }
    qor.ware_selected = onehot ? std::format("register-file-onehot{}", group) : "register-file-binary";
    if (muxed) {
      qor.ware_selected += quad ? "-low4" : "-low2";
    } else if (quad) {
      qor.ware_selected += "-mux4";
    }
    if (plan.predecode.match) {
      qor.ware_selected += "-wide";
    }
    if (hybrid) {
      qor.ware_selected += "-mux";
    }
    if (plan.gated) {
      qor.ware_selected += "-icg";
    }
  }
};

// `two`: a sum of two variable operands.
std::vector<std::string> arithmetic_recipes(const tmap::Match_library& tech, bool sum, bool two, int width) {
  std::vector<std::string> kinds;
  kinds.push_back("ripple");
  for (auto group : {48, 32, 24, 20, 16, 12, 10, 8, 6, 5, 4, 3, 2}) {
    if (width > group + 2 && (two || group == 8 || group == 4 || group == 2)) {
      kinds.push_back(std::format("carry{}", group));
    }
  }
  kinds.push_back("carry1");
  if (sum && width > 9 && bind_gate(tech, and2, 2).match) {
    for (const char* kind : {"cska", "cska_variable", "csla"}) {
      kinds.push_back(kind);
    }
  }
  if (width > 5) {
    for (const char* prefix : {"brent", "han_carlson", "ladner_fischer", "kogge_stone"}) {
      kinds.push_back(prefix);
    }
  }
  return kinds;
}
}  // namespace

bool Generator::competitive_sum(const Node& node, const synth::Ware_environment& env, double area, double window_ps) const {
  const auto pins = node.inp_pins_snapshot();
  if (pins.size() != 2 || pins[0].get_driver_pin().is_const() == pins[1].get_driver_pin().is_const() || !tech->timing() || !supported(node, false, *tech)
      || !Builder::Lookahead::bind(*tech).complete()) {
    return true;
  }
  const auto x = (pins.front().get_driver_pin().is_const() ? pins.back() : pins.front()).get_driver_pin();
  const auto y = node.get_driver_pin(0);
  const int width = std::min(gu::bits_of(y), int(gu::masked_output_width(node)));
  partition::Region_body rb;
  rb.src = node.get_graph();
  rb.nodes = std::span(&node, 1);
  rb.inputs.push_back({"x", x, gu::bits_of(x), !gu::is_unsign(x)});
  rb.outputs.push_back({"y", y, width, !gu::is_unsign(y)});
  // The mapper tries minimum-area ripple first. Stop as soon as any
  // implementation could save area within the native setup window.
  for (const auto& kind : arithmetic_recipes(*tech, true, false, width)) {
    hhds::GraphLibrary scratch;
    auto io = scratch.create_io("sum");
    auto body = io->create_graph();
    io->add_input("x", 1);
    io->add_output("y", 2);
    gu::set_ubits(body->get_input_pin("x"), gu::bits_of(x));
    synth::Region_qor trial;
    Builder builder{*body, scratch, *tech, trial};
    builder.size_inputs = kind != Plan::kRipple;
    if (!builder.arithmetic(rb, half, full, false, kind)) {
      return true;
    }
    builder.isolate(true);
    if (trial.area >= area) {
      continue;
    }
    const auto score = price(*body, *tech, env, nullptr, trial.area, window_ps, builder.ports);
    if (score.area < area && score.delay <= window_ps) {
      return true;
    }
  }
  return false;
}

void Generator::extract(synth::Prepared_design& design) const {
  if (!full.cell && !full.discrete) {
    return;
  }
  // Leave single-operator regions in place. In a larger graph share the
  // original ware specializer's typed ports, source sites and definitions.
  std::vector<std::shared_ptr<hhds::Graph>> graphs;
  for (const auto& graph : design.definitions) {
    if (!graph || !only_delay_options(*graph)) {
      continue;
    }
    const auto nodes = graph->body().nodes();
    auto it = nodes.begin();
    if (it != nodes.end() && ++it != nodes.end()) {
      graphs.push_back(graph);
    }
  }
  std::map<hhds::Gid, std::pair<uint32_t, size_t>> numbering;  // of a module: its tag, operations so far
  const auto accept = [&](const Node& n) -> std::optional<synth::Direct_ware> {
    const auto op = gu::type_op_of(n);
    if (!supported(n, products, *tech)) {
      return {};
    }
    // Number every candidate, whatever its recipe, so a name means the same operation under every plan. Number them per
    // module: the order of the modules differs between runs, and an edit of one must not rename the operations of others.
    const auto graph = n.get_graph();
    const auto module = numbering.try_emplace(graph->get_gid(), static_cast<uint32_t>(hash_util::fnv1a64(graph->get_name())), 0).first;
    auto& [tag, count] = module->second;
    auto instance = std::format("{}{}_{:08x}_{}", kIdentityPrefix, op == Ntype_op::Mult ? "mult" : "add", tag, count++);
    const auto pin = direct_pin(n);
    const auto recipe = pin.empty() ? std::string(plan.recipe(instance, Plan::region_key(graph->get_name(), gu::node_color_of(n)))) : pin;
    if (recipe == Plan::kLogic) {
      return {};
    }
    return synth::Direct_ware{.recipe = recipe, .instance = std::move(instance), .source = n.attr(attrs::synth_policy).has(), .asked = !pin.empty()};
  };
  auto children = synth::build_ware_modules(graphs, {}, accept);
  design.resolve_graphs.insert(design.resolve_graphs.end(), children.begin(), children.end());
}

std::string Generator::recipe_of(const partition::Region_body& rb) const {
  auto recorded = synth::ware_recipe(*rb.src);
  if (!recorded.empty()) {
    return recorded;
  }
  // A one-operator region bound in place: its operation's own attribute wins over the plan.
  if (rb.outputs.size() == 1) {
    if (auto pin = direct_pin(rb.outputs.front().src_driver.get_master_node()); !pin.empty()) {
      return pin == "false" ? std::string(Plan::kLogic) : pin;
    }
  }
  return std::string(plan.recipe(std::format("@{}", rb.module_name), Plan::region_key(rb.src->get_name(), rb.color)));
}

bool Generator::claim(std::string_view name, const Node& memory, const Node& source) {
  const auto pin = direct_pin(source);
  auto recipe = pin.empty() ? std::string(plan.recipe(std::format("@{}", name), Plan::kMemory)) : pin;
  const auto large = pin.empty() && recipe == Plan::kLogic ? plan.entry(Plan::kLargeMemory) : std::string_view{};
  if ((recipe == Plan::kLogic && large.empty()) || recipe == "false" || !flop || flop->latch || !bind_gate(*tech, and2, 2).match) {
    return false;
  }
  auto spec = decode(memory, source);
  if (spec && recipe == Plan::kLogic) {
    if (int64_t{spec->rows} * spec->bits < Plan::kLargeBits || spec->reads + spec->writes > Plan::kLargePorts) {
      return false;
    }
    recipe = large;
  }
  if (!spec) {
    if (diag::enabled("pass.tmap", "ware-decline")) {
      std::string shape;
      for (auto p : memory.inp_sorted_pins()) {
        auto d = p.get_driver_pin();
        shape += std::format(" {}={}", p.get_port_id(), d.is_const() ? gu::const_of(d).to_pyrope() : std::format("{}[{}]", d.get_pin_name(), gu::bits_of(d)));
      }
      diag::info("pass.tmap", "ware-decline", "progress").msg("{} unsupported memory pins{}", name, shape).emit();
    }
    return false;
  }
  if (spec->async && (!reset_flops[0] || !reset_flops[1])) {
    if (spec->initial.empty() && !reset_flops[0]) {
      return false;
    }
    for (bool value : spec->initial) {
      if (!reset_flops[value]) {
        return false;
      }
    }
  }
  spec->recipe = recipe;
  if (auto a = source.attr(attrs::synth_policy); a.has()) {
    spec->budget = synth::ware_delay_target(synth_attr::get(synth_attr::read(a.get()), "delay"));
  }
  return memories.emplace(name, std::move(*spec)).second;
}

std::string Generator::unbound(hhds::GraphLibrary& output) const {
  for (const auto& [name, spec] : memories) {
    if (output.find_io(name)) {
      return name;
    }
  }
  return {};
}

bool Generator::build(const partition::Region_body& rb, std::vector<synth::Region_qor>& report) {
  auto memory = memories.find(rb.module_name);
  const bool bank = memory != memories.end();
  std::string recipe = bank ? memory->second.recipe : recipe_of(rb);
  if (!bank && (recipe == Plan::kLogic || !eligible(rb, half, full, products, *tech))) {
    return false;
  }
  const auto* profile = static_cast<const synth::Physical_record::Region*>(nullptr);
  const synth::Ware_environment defaults;
  const auto& env = options ? options->ware_env : defaults;
  double target = env.budget_ps;
  // The rank of the read structure to take among the fastest of each kind.
  const size_t runner_up = !bank ? 0 : recipe == Plan::kSecond ? 1 : recipe == Plan::kThird ? 2 : 0;
  if (recipe == Plan::kSecond || recipe == Plan::kThird) {
    recipe = Plan::kFastest;
  }
  if (recipe.starts_with("auto@")) {
    target = synth::ware_delay_target(std::string_view(recipe).substr(5));
    recipe = "auto";
  }
  if (env.placement) {
    auto it = env.placement->regions.find(rb.module_name);
    // Mapping alone records the structure. Until placement measures ports, keep using
    // the unplaced wire estimate, including on a second mapping in the same workdir.
    if (it != env.placement->regions.end() && it->second.structure.starts_with("ware/") && !it->second.ports.empty()) {
      profile = &it->second;
    }
  }
  double override_ps = bank ? memory->second.budget : 0;
  if (!bank) {
    if (auto a = rb.outputs.front().src_driver.get_master_node().attr(attrs::synth_policy); a.has()) {
      override_ps = synth::ware_delay_target(synth_attr::get(synth_attr::read(a.get()), "delay"));
    }
  }
  if (override_ps <= 0) {
    const auto opts = synth::graph_region_options(*rb.src);
    if (auto it = opts.find(rb.color); it != opts.end() && it->second.delay) {
      override_ps = synth::ware_delay_target(*it->second.delay);
    }
  }
  if (override_ps > 0) {
    target = override_ps;
    profile = nullptr;
  }
  struct Candidate {
    std::string kind;
    Bank_plan bank{};
    bool parallel = false, strong = false, paired_tree = false;
  };
  std::vector<Candidate> choices;
  if (bank) {
    auto& spec = memory->second;
    // Select a read network independently of the write and storage
    // implementation. A native AOI22 or MUX2 is an optimization, not
    // a prerequisite for a decoded read or a binary selector.
    const int low_bits = bind_gate(*tech, mux4, 6).match ? 2 : 1;
    const auto add_read = [&](Read_tree tree) {
      choices.push_back({recipe, {tree}});
      const auto bits = tree == Read_tree::hybrid ? 3 : tree == Read_tree::muxed ? spec.address - low_bits : spec.address;
      if (tree != Read_tree::quad && tree != Read_tree::binary && bits >= 3) {
        const auto triple = and2 & kVar[2];
        auto predecode = bits == 4 ? bind_gate(*tech, triple & kVar[3], 4) : bind_gate(*tech, triple, 3);
        if (predecode.match && !predecode.invert) {
          choices.push_back({
              recipe, {.tree = tree, .predecode = predecode}
          });
        }
      }
    };
    add_read(Read_tree::binary);
    if (spec.address >= 2 && bind_gate(*tech, mux4, 6).match) {
      add_read(Read_tree::quad);
    }
    add_read(Read_tree::decoded);
    if (bind_gate(*tech, and2 | (kVar[2] & kVar[3]), 4).match || bind_gate(*tech, ~(and2 & kVar[2] & kVar[3] & kVar[4] & kVar[5]), 6).match) {
      add_read(Read_tree::narrow);
    }
    if (spec.address > 3) {
      add_read(Read_tree::hybrid);
    }
    if (spec.address > low_bits) {
      add_read(Read_tree::muxed);
    }
    if (icg && spec.writes == 1 && !spec.async && unsigned(spec.bits / spec.lanes) >= options->seed_state->clock_gate_min_bits) {
      bool uniform = true;
      if (spec.reset) {
        for (unsigned i = spec.bits; i < spec.initial.size(); ++i) {
          uniform &= spec.initial[i] == spec.initial[i % spec.bits];
        }
      }
      if (uniform) {
        auto count = choices.size();
        for (size_t i = 0; i < count; ++i) {
          auto gated = choices[i];
          gated.bank.gated = true;
          choices.push_back(gated);
        }
      }
    }
  } else if ((recipe == "auto" || recipe == Plan::kFastest) && Builder::Lookahead::bind(*tech).complete()) {
    const bool sum = gu::type_op_of(rb.outputs.front().src_driver.get_master_node()) == Ntype_op::Sum;
    const auto pins = rb.outputs.front().src_driver.get_master_node().inp_pins_snapshot();
    const bool plain = sum && pins.size() == 2 && rb.inputs.size() == 2 && rb.inputs[0].bits == rb.inputs[1].bits && rb.inputs[0].bits >= 2
                       && rb.outputs.front().bits <= rb.inputs[0].bits + int(!rb.inputs[0].sign && !rb.inputs[1].sign)
                       && std::ranges::all_of(pins, [](auto pin) { return Ntype::sink_bank(Ntype_op::Sum, pin.get_port_id()) == 0; });
    const auto xor2 = bind_gate(*tech, kVar[0] ^ kVar[1], 2);
    const auto xnor2 = bind_gate(*tech, ~(kVar[0] ^ kVar[1]), 2);
    const bool split = xor2.match && xnor2.match && (!sum || plain);
    if (split) {
      choices.push_back({.kind = "kogge_stone", .parallel = true});
      if (sum) {
        choices.push_back({.kind = "han_carlson", .parallel = true});
      } else {
        if (tech->timed()) {
          choices.push_back({.kind = "kogge_stone", .parallel = true, .strong = true});
        }
        if (half.cell) {
          // Keep hardware compressors even when the fastest final sum
          // uses independent XOR and carry planes.
          choices.push_back({.kind = "kogge_stone", .parallel = true, .paired_tree = true});
        }
      }
    }
    for (auto& kind : arithmetic_recipes(*tech, sum, sum && pins.size() == 2 && rb.inputs.size() == 2, rb.outputs.front().bits)) {
      choices.push_back({std::move(kind)});
    }
  } else {
    choices.push_back({recipe});
  }
  const auto emit = [&](Builder& builder, const Candidate& choice) {
    builder.parallel = choice.parallel;
    builder.strong = choice.strong;
    builder.paired_tree = choice.paired_tree;
    builder.size_inputs = recipe == Plan::kFastest || (recipe == "auto" && target > 0);
    if (bank) {
      builder.regfile(memory->second, choice.bank, *flop, reset_flops, icg);
    } else if (!builder.arithmetic(rb, half, full, products, choice.kind)) {
      return false;
    }
    return true;
  };
  const bool fastest = recipe == Plan::kFastest;
  const double budget = recipe == "auto" ? target : 0;
  size_t best = 0;
  Price selected, quickest;
  size_t fastest_index = 0;
  std::map<std::string, std::pair<Price, size_t>, std::less<>> structures;  // the fastest candidate of each read structure
  const bool deferred = options && options->virtual_data;
  unsigned peak = 0;
  if (choices.size() > 1 || deferred) {
    // Candidate libraries are private. Input stages here model the cost of
    // isolation for local ranking and never enter the selected region.
    for (size_t i = 0; i < choices.size(); ++i) {
      hhds::GraphLibrary scratch;
      auto io = scratch.create_io(rb.module_name);
      auto body = io->create_graph();
      auto source = rb.body->get_io();
      for (const auto& port : source->get_input_pin_decls()) {
        io->add_input(port.name, port.port_id);
        gu::set_ubits(body->get_input_pin(port.name), gu::bits_of(rb.body->get_input_pin(port.name)));
      }
      for (const auto& port : source->get_output_pin_decls()) {
        io->add_output(port.name, port.port_id);
      }
      synth::Region_qor trial;
      Builder builder{*body, scratch, *tech, trial};
      if (!emit(builder, choices[i])) {
        return false;
      }
      const auto input_fanout = builder.isolate(deferred);
      if (bank) {
        builder.buffer_trees(env);
      }
      auto score = price(*body, *tech, env, budget > 0 || choices.size() == 1 ? profile : nullptr, trial.area, budget, builder.ports, bank);
      if (diag::enabled("pass.tmap", "ware-price")) {
        diag::info("pass.tmap", "ware-price", "progress")
            .msg("{} {} delay={:.2f} area={:.3f}", rb.module_name, trial.ware_selected, score.delay, score.area)
            .emit();
      }
      if (runner_up) {
        auto kind = trial.ware_selected;
        for (const std::string_view suffix : {"-icg", "-wide"}) {
          if (const auto at = kind.find(suffix); at != std::string::npos) {
            kind.erase(at, suffix.size());
          }
        }
        const auto [it, added] = structures.try_emplace(std::move(kind), score, i);
        if (!added && score.better_than(it->second.first, true)) {
          it->second = {score, i};
        }
      }
      if (!i || score.better_than(quickest, true)) {
        quickest = score;
        fastest_index = i;
      }
      if (!i || score.better_than(selected, fastest)) {
        selected = score;
        best = i;
        peak = input_fanout;
      }
    }
  }
  if (runner_up && !structures.empty()) {
    std::vector<std::pair<Price, size_t>> ranked;
    for (const auto& [kind, entry] : structures) {
      ranked.push_back(entry);
    }
    std::ranges::stable_sort(ranked, [](const auto& a, const auto& b) { return a.first.better_than(b.first, true); });
    std::tie(selected, best) = ranked[std::min(runner_up, ranked.size() - 1)];
  }
  synth::Region_qor q;
  q.module = rb.module_name;
  q.direct_ware = true;
  q.color = rb.color;
  q.input_nodes = rb.nodes.size();
  q.ware_trials = choices.size();
  // A fastest retry uses identical input sizing, but ignores the port profile.
  q.ware_auto = recipe == "auto";
  q.ware_already_fastest = !profile && recipe == "auto" && budget > 0 && choices.size() > 1 && best == fastest_index;
  q.budget = target;
  Builder builder{*rb.body, *rb.body->get_io()->get_library(), *tech, q};
  if (!emit(builder, choices[best])) {
    return false;
  }
  // Record boundary pins without inventing subject-graph literals for
  // direct cells. The placer measures their arrival and required times.
  q.structure = "ware/" + q.ware_selected;
  // Only the local cost model sees isolated inputs in virtual mode. The
  // assembled timer and the realizer must see every load behind each bit.
  if (!deferred) {
    peak = builder.isolate();
    if (bank) {
      builder.buffer_trees(env);
    }
  }
  if (choices.size() == 1 && !deferred) {
    selected = price(*rb.body, *tech, env, profile, q.area, budget, builder.ports, bank);
  }
  if (bank) {
    memories.erase(memory);
  }
  if (tech->timing()) {
    q.delay = selected.delay;
    q.delay_ps = true;
  }
  diag::stat("pass.tmap", "ware-direct", "progress")
      .msg("{} {} {} cells area {:.4f} input_fanout={} virtual_inputs={} target_ps={:.2f} estimated_ps={:.2f} candidates={} measured_ports={}", q.module,
           q.ware_selected, q.gates, q.area, peak, deferred, target, q.delay, choices.size(), profile ? profile->ports.size() : 0)
      .emit();
  report.push_back(std::move(q));
  return true;
}
}  // namespace livehd::ware
