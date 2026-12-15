// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "generator.hpp"

#include <algorithm>
#include <bit>
#include <format>
#include <limits>

#include "attr_carry.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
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

Generator::Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult)
    : tech(std::move(library)), flop(std::move(dff)), products(allow_mult) {
  if (allow_add) {
    half = find_stage(tech->pairs(), 2);
    full = find_stage(tech->pairs(), 3);
  }
}

namespace {
using Pin = hhds::Pin_class;
using Node = hhds::Node_class;
constexpr auto and2 = kVar[0] & kVar[1];
constexpr auto mux2 = (~kVar[2] & kVar[0]) | (kVar[2] & kVar[1]);

// Prefer positive phases before spending a cell on the result. Inputs to
// the mux are (held data, new data, select) in this truth table only.
struct Binding {
  const tmap::Match* match = nullptr;
  bool invert = false;
};
Binding bind_gate(const tmap::Match_library& tech, uint64_t truth, unsigned n) {
  for (bool invert : {false, true}) {
    for (const auto& match : tech.matches(invert ? ~truth : truth, n)) {
      if (!match.neg) {
        return {&match, invert};
      }
    }
  }
  return {};
}

std::optional<Register_file> decode(const Node& memory) {
  // Accept only the exact specialized memory-module convention. In particular
  // an enable narrowed to a lane pattern is not a whole-word enable.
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
  const auto bits = literal(1), rows = literal(9);
  if (bits <= 0 || bits > std::numeric_limits<int>::max() / 2 || rows < 2 || rows > std::numeric_limits<int>::max() / bits
      || !std::has_single_bit(static_cast<unsigned>(rows)) || literal(5) != 0 || literal(6) != 1 || literal(7) != 0 || literal(8) != 1
      || literal(10) != Ntype::Memory_rdport_write || memory.attr(attrs::memory_async_reset).has()) {
    return {};
  }
  const int address = std::countr_zero(static_cast<unsigned>(rows));
  if (!port(0, address) || !port(2, 1) || !port(3, bits) || !port(4, 1)) {
    return {};
  }
  int reads = 0;
  for (int pid = Ntype::Memory_port_stride; pins.contains(pid); pid += Ntype::Memory_port_stride) {
    if (!port(pid, address) || literal(pid + 4) != 1 || literal(pid + 10) != Ntype::Memory_rdport_async) {
      return {};
    }
    ++reads;
  }
  // This excludes initial data, masks, reset, updates, additional clocks,
  // undefined collisions and noncontiguous ports.
  if (!reads || pins.size() != 11u + 3u * reads) {
    return {};
  }
  int outputs = 0;
  for (auto pin : memory.out_sorted_pins()) {
    if (pin.get_port_id() < 1 || pin.get_port_id() > unsigned(reads) || gu::bits_of(pin) != bits) {
      return {};
    }
    ++outputs;
  }
  if (outputs != reads) {
    return {};
  }
  return Register_file{int(rows), int(bits), reads};
}

bool eligible(const partition::Region_body& rb, Stage half, Stage full, bool products, const tmap::Match_library& tech) {
  if (!half.cell || !full.cell || rb.inputs.size() != 2 || rb.outputs.size() != 1 || rb.nodes.size() != 1) {
    return false;
  }
  const auto& out = rb.outputs.front();
  auto sum = out.src_driver.get_master_node();
  const auto op = gu::type_op_of(sum);
  if ((op != Ntype_op::Sum && (op != Ntype_op::Mult || !products || !bind_gate(tech, and2, 2).match)) || sum.attr(attrs::synth_policy).has() || out.sign) {
    return false;
  }
  const auto& a = rb.inputs[0];
  const auto& b = rb.inputs[1];
  if (a.bits < 2 || b.bits < 2 || a.sign || b.sign
      || (op == Ntype_op::Sum ? a.bits != b.bits || out.bits != a.bits + 1 : out.bits != int64_t(a.bits) + b.bits)) {
    return false;
  }
  unsigned mask = 0;
  for (auto p : sum.inp_sorted_pins()) {
    if (op == Ntype_op::Sum && Ntype::sink_bank(Ntype_op::Sum, p.get_port_id())) {
      return false;
    }
    auto src = p.get_driver_pin();
    const unsigned which = src == a.src_driver ? 1 : src == b.src_driver ? 2 : 0;
    if (!which || (mask & which)) {
      return false;
    }
    mask |= which;
  }
  return mask == 3 && synth::graph_region_options(*rb.src).empty();
}

struct Builder {
  hhds::Graph& graph;
  hhds::GraphLibrary& library;
  const tmap::Match_library& tech;
  synth::Region_qor& qor;
  unsigned row = 0, column = 0;
  Node cell(const std::shared_ptr<hhds::GraphIO>& io, double area, std::string name = {}) {
    auto n = gu::create_typed_node(graph, Ntype_op::Sub);
    n.set_subnode(io);
    n.attr(hhds::attrs::name).set(name.empty() ? std::format("ware_{}_{}", qor.gates, io->get_name()) : name);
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
  Pin bit(const std::string& name, int b) {
    auto bus = graph.get_input_pin(name);
    if (gu::bits_of(bus) == 1) {
      return bus;
    }
    auto out = gu::create_get_mask(graph, bus, b).create_driver_pin(0);
    gu::set_ubits(out, 1);
    return out;
  }
  void publish(const std::string& name, const std::vector<Pin>& bits) {
    auto cat = gu::create_typed_node(graph, Ntype_op::Concat);
    auto one = gu::create_const(graph, *Dlop::create_integer(1));
    for (size_t i = 0; i < bits.size(); ++i) {
      const auto pid = static_cast<hhds::Port_id>(2 * (bits.size() - 1 - i));
      one.connect_sink(cat.create_sink_pin(pid + 1));
      bits[i].connect_sink(cat.create_sink_pin(pid));
    }
    auto out = cat.create_driver_pin(0);
    gu::set_ubits(out, bits.size());
    out.connect_sink(graph.get_output_pin(name));
  }
  Pin inv(Pin a) {
    const auto& type = tech.cells().type(tech.inverter());
    const auto desc = synth::declare_cell(library, type);
    auto n = cell(desc.io, type.area);
    a.connect_sink(n.create_sink_pin(desc.input_names.front()));
    return pin(n, desc.output_name);
  }
  Pin gate(Binding binding, std::initializer_list<Pin> inputs) {
    const auto& type = tech.cells().type(binding.match->gate);
    const auto desc = synth::declare_cell(library, type);
    auto n = cell(desc.io, type.area);
    unsigned i = 0;
    for (auto p : inputs) {
      p.connect_sink(n.create_sink_pin(desc.input_names[binding.match->leaf_pin[i++]]));
    }
    auto out = pin(n, desc.output_name);
    return binding.invert ? inv(out) : out;
  }
  bool arithmetic(const partition::Region_body& rb, Stage half, Stage full, bool products) {
    if (!eligible(rb, half, full, products, tech)) {
      return false;
    }
    const auto& out = rb.outputs.front();
    const auto& a = rb.inputs[0];
    const auto& b = rb.inputs[1];
    auto ha = tmap::declare_pair(library, *half.cell), fa = tmap::declare_pair(library, *full.cell);
    if (!ha || !fa) {
      return false;
    }
    const auto compress = [&](Pin x, Pin y, Pin z = Pin{}) {
      const bool three = !z.is_invalid();
      const auto& stage = three ? full : half;
      const auto& pair = *stage.cell;
      auto n = cell(three ? fa : ha, pair.area);
      x.connect_sink(n.create_sink_pin(pair.inputs[0]));
      y.connect_sink(n.create_sink_pin(pair.inputs[1]));
      if (three) {
        z.connect_sink(n.create_sink_pin(pair.inputs[2]));
      }
      auto sum = pin(n, pair.lanes[stage.sum].output);
      auto carry = pin(n, pair.lanes[1 - stage.sum].output);
      return std::pair{stage.invert_sum ? inv(sum) : sum, stage.invert_carry ? inv(carry) : carry};
    };
    std::vector<Pin> bits;
    if (gu::type_op_of(out.src_driver.get_master_node()) == Ntype_op::Sum) {
      qor.ware_selected = "paired-add";
      Pin carry;
      for (int i = 0; i < a.bits; ++i) {
        column = i;
        auto stage = compress(bit(a.name, i), bit(b.name, i), carry);
        bits.push_back(stage.first);
        carry = stage.second;
      }
      bits.push_back(carry);
    } else {
      std::vector<std::vector<Pin>> columns(out.bits);
      qor.ware_selected = "paired-product";
      const auto land = bind_gate(tech, and2, 2);
      std::vector<Pin> rhs;
      for (int j = 0; j < b.bits; ++j) {
        rhs.push_back(bit(b.name, j));
      }
      for (int i = 0; i < a.bits; ++i) {
        auto x = bit(a.name, i);
        row = i;
        for (int j = 0; j < b.bits; ++j) {
          column = i + j;
          columns[column].push_back(gate(land, {x, rhs[j]}));
        }
      }
      // Wallace reduction. Each stage consumes only the previous stage's
      // bits. Both lanes share one master, carry always advances one column.
      while (std::ranges::any_of(columns, [](const auto& c) { return c.size() > 2; })) {
        ++row;
        std::vector<std::vector<Pin>> next(columns.size());
        for (column = 0; column < columns.size(); ++column) {
          const auto& c = columns[column];
          size_t j = 0;
          for (; j + 2 < c.size(); j += 3) {
            auto [sum, carry] = compress(c[j], c[j + 1], c[j + 2]);
            next[column].push_back(sum);
            next.at(column + 1).push_back(carry);
          }
          next[column].insert(next[column].end(), c.begin() + j, c.end());
        }
        columns.swap(next);
      }
      ++row;
      for (column = 0; column < columns.size(); ++column) {
        auto& c = columns[column];
        if (c.size() == 1) {
          bits.push_back(c.front());
        } else {
          auto [sum, carry] = compress(c.at(0), c.at(1), c.size() == 3 ? c[2] : Pin{});
          bits.push_back(sum);
          columns.at(column + 1).push_back(carry);
        }
      }
    }
    publish(out.name, bits);
    return true;
  }
  void regfile(Register_file spec, const liberty::Dff_cell& ff) {
    const auto land = bind_gate(tech, and2, 2), mux = bind_gate(tech, mux2, 3);
    const auto nand = bind_gate(tech, ~and2, 2), nand4 = bind_gate(tech, ~(and2 & kVar[2] & kVar[3]), 4);
    const auto choose = [&](Pin a, Pin b, Pin sel, Pin nsel) {
      if (mux.match) {
        return gate(mux, {a, b, sel});
      }
      auto x = gate(nand, {a, nsel});
      auto y = gate(nand, {b, sel});
      return gate(nand, {x, y});
    };
    auto io = liberty::create_dff_io(library, ff);
    auto clk = graph.get_input_pin("clk");
    gu::add_signal_roles(clk, attrs::signal_clock);
    std::vector<Pin> data, select{graph.get_input_pin("wr_enable_0")};
    for (int i = 0; i < spec.bits; ++i) {
      data.push_back(bit("wr_din_0", i));
    }
    // Decode shared prefixes once. Row and column are logical positions,
    // not physical coordinates. Leave high-fanout nets visible to the tree planner.
    for (int stride = spec.rows / 2; stride; stride /= 2) {
      const auto a = bit("wr_addr_0", std::countr_zero(unsigned(stride))), na = inv(a);
      std::vector<Pin> next;
      row = 0;
      for (auto p : select) {
        next.push_back(gate(land, {p, na}));
        row += stride;
        next.push_back(gate(land, {p, a}));
        row += stride;
      }
      select = std::move(next);
    }
    std::vector<std::vector<Pin>> columns(spec.bits);
    for (int r = 0; r < spec.rows; ++r) {
      row = r;
      column = 0;
      const auto hold = mux.match ? Pin{} : inv(select[r]);
      auto origin = std::format("_mem[{}]", r);
      for (int i = 0; i < spec.bits; ++i) {
        column = i + 1;
        auto n = cell(io, ff.area, std::format("{}[{}]", origin, i));
        n.attr(attrs::aggregate_origin).set(origin);
        n.attr(attrs::aggregate_extent).set(spec.bits);
        n.attr(attrs::aggregate_source_index).set(r);
        n.attr(attrs::aggregate_lane_ordinal).set(i);
        n.attr(attrs::aggregate_bit_offset).set(i);
        n.attr(attrs::aggregate_bit_width).set(1);
        clk.connect_sink(n.create_sink_pin(ff.clk_pin));
        auto q = pin(n, ff.q_pin);
        columns[i].push_back(q);
        auto d = choose(q, data[i], select[r], hold);
        (ff.q_inverted ? inv(d) : d).connect_sink(n.create_sink_pin(ff.d_pin));
      }
    }
    const bool local = spec.rows >= 4 && nand4.match && !nand4.invert;
    for (int port = 0; port < spec.reads; ++port) {
      auto values = columns;
      // A four-word local read shares the low-bit decoder over the columns.
      // Only bind it when the library actually offers the four-input reduction.
      if (local) {
        row = column = 0;
        const auto address = std::format("rd_addr_{}", port);
        auto x = bit(address, 0), y = bit(address, 1), nx = inv(x), ny = inv(y);
        const std::array low{gate(land, {nx, ny}), gate(land, {x, ny}), gate(land, {nx, y}), gate(land, {x, y})};
        for (int i = 0; i < spec.bits; ++i) {
          column = i + 1;
          auto& v = values[i];
          for (size_t j = 0; j < v.size(); j += 4) {
            std::array<Pin, 4> masked;
            for (unsigned k = 0; k < 4; ++k) {
              row = j + k;
              masked[k] = gate(nand, {v[j + k], low[k]});
            }
            row = j + 1;
            v[j / 4] = gate(nand4, {masked[0], masked[1], masked[2], masked[3]});
          }
          v.resize(v.size() / 4);
        }
      }
      for (int stride = local ? 4 : 1; stride < spec.rows; stride *= 2) {
        row = column = 0;
        auto a = bit(std::format("rd_addr_{}", port), std::countr_zero(unsigned(stride)));
        const auto na = mux.match ? Pin{} : inv(a);
        for (int i = 0; i < spec.bits; ++i) {
          column = i + 1;
          auto& v = values[i];
          for (size_t j = 0; j < v.size(); j += 2) {
            row = (j + 1) * stride - 1;
            v[j / 2] = choose(v[j], v[j + 1], a, na);
          }
          v.resize(v.size() / 2);
        }
      }
      std::vector<Pin> bits;
      for (const auto& v : values) {
        bits.push_back(v.front());
      }
      publish(std::format("rd_dout_{}", port), bits);
    }
    qor.ware_selected = local ? "register-file-local4" : "register-file-binary";
  }
};
}  // namespace

void Generator::extract(synth::Prepared_design& design) const {
  if (!half.cell || !full.cell) {
    return;
  }
  // Leave single-operator regions in place. In a larger graph share the
  // original ware specializer's typed ports, source sites and definitions.
  std::vector<std::shared_ptr<hhds::Graph>> graphs;
  for (const auto& graph : design.definitions) {
    if (!graph || !synth::graph_region_options(*graph).empty()) {
      continue;
    }
    const auto nodes = graph->body().nodes();
    auto it = nodes.begin();
    if (it != nodes.end() && ++it != nodes.end()) {
      graphs.push_back(graph);
    }
  }
  const auto accept = [&](const Node& n) {
    const auto op = gu::type_op_of(n);
    if ((op != Ntype_op::Sum && (op != Ntype_op::Mult || !products || !bind_gate(*tech, and2, 2).match)) || n.attr(attrs::synth_policy).has()) {
      return false;
    }
    auto edges = n.inp_pins_snapshot();
    if (edges.size() != 2) {
      return false;
    }
    const auto a = edges[0].get_driver_pin(), b = edges[1].get_driver_pin();
    if (a == b || a.is_const() || b.is_const() || !gu::is_unsign(a) || !gu::is_unsign(b)) {
      return false;
    }
    const int64_t x = gu::bits_of(a), y = gu::bits_of(b);
    if (x < 2 || y < 2) {
      return false;
    }
    if (op == Ntype_op::Sum && (x != y || Ntype::sink_bank(op, edges[0].get_port_id()) || Ntype::sink_bank(op, edges[1].get_port_id()))) {
      return false;
    }
    const auto out = n.get_driver_pin(0);
    return !out.is_invalid() && gu::is_unsign(out) && gu::bits_of(out) == (op == Ntype_op::Mult ? x + y : x + 1)
           && gu::masked_output_width(n) >= unsigned(gu::bits_of(out));
  };
  auto children = synth::build_ware_modules(graphs, {}, {}, false, accept);
  design.resolve_graphs.insert(design.resolve_graphs.end(), children.begin(), children.end());
}

bool Generator::defer(const partition::Region_body& rb) const {
  if (!eligible(rb, half, full, products, *tech)) {
    return false;
  }
  const auto& out = rb.outputs.front();
  auto original = out.src_driver.get_master_node();
  auto n = gu::create_typed_node(*rb.body, gu::type_op_of(original));
  gu::carry_node_attrs(original, n);
  for (auto p : original.inp_sorted_pins()) {
    const auto& input = rb.inputs[p.get_driver_pin() == rb.inputs[0].src_driver ? 0 : 1];
    rb.body->get_input_pin(input.name).connect_sink(n.create_sink_pin(p.get_port_id()));
  }
  auto y = n.create_driver_pin(0);
  gu::set_ubits(y, out.bits);
  y.connect_sink(rb.body->get_output_pin(out.name));
  return true;
}

bool Generator::claim(std::string_view name, const Node& memory) {
  if (!flop || flop->latch || flop->is_async() || !bind_gate(*tech, and2, 2).match) {
    return false;
  }
  auto spec = decode(memory);
  return spec && memories.emplace(name, *spec).second;
}

bool Generator::build(const partition::Region_body& rb, std::vector<synth::Region_qor>& report) {
  synth::Region_qor q;
  q.module = rb.module_name;
  q.color = rb.color;
  q.ctrl = rb.ctrl;
  q.input_nodes = rb.nodes.size();
  Builder builder{*rb.body, *rb.body->get_io()->get_library(), *tech, q};
  if (auto it = memories.find(rb.module_name); it != memories.end()) {
    builder.regfile(it->second, *flop);
    memories.erase(it);
  } else if (!builder.arithmetic(rb, half, full, products)) {
    return false;
  }
  diag::stat("pass.tmap", "ware-direct", "progress").msg("{} {} {} cells area {:.4f}", q.module, q.ware_selected, q.gates, q.area).emit();
  report.push_back(std::move(q));
  return true;
}
}  // namespace livehd::ware
