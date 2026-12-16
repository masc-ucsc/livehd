// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "generator.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <format>
#include <limits>
#include <ranges>
#include <stdexcept>

#include "attr_carry.hpp"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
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

unsigned Plan::group(std::string_view recipe) {
  if (recipe == kFastest) {
    return 1;
  }
  if (!recipe.starts_with(kCarry)) {
    return 0;
  }
  recipe.remove_prefix(kCarry.size());
  unsigned bits = 0;
  const auto [end, error] = std::from_chars(recipe.data(), recipe.data() + recipe.size(), bits);
  return error == std::errc{} && end == recipe.data() + recipe.size() && bits <= 16 ? bits : 0;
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
    if (recipe != kRipple && recipe != kLogic && recipe != kSmallest && !group(recipe)) {
      throw std::invalid_argument("a ware recipe is smallest, fastest, ripple, carryN or logic, got '" + std::string(recipe) + "'");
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

std::string direct_pin(const hhds::Node_class& node) {
  const auto a = node.attr(attrs::synth_policy);
  if (!a.has()) {
    return {};
  }
  auto pin = synth_attr::get(synth_attr::read(a.get()), "ware.direct");
  return pin == "auto" ? std::string{} : pin;
}

Generator::Generator(std::shared_ptr<const tmap::Match_library> library, std::optional<liberty::Dff_cell> dff, bool allow_add, bool allow_mult, Plan choices)
    : tech(std::move(library)), flop(std::move(dff)), products(allow_mult), plan(std::move(choices)) {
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

// A source policy on an operation keeps it with the generic mapping (an adder kind, a color...), unless the policy
// itself asks for a generated circuit. ::[synth.ware.direct=false] always keeps it.
bool unpinned_or_generated(const Node& n) {
  const auto pin = direct_pin(n);
  return pin.empty() ? !n.attr(attrs::synth_policy).has() : pin != "false";
}

bool eligible(const partition::Region_body& rb, Stage half, Stage full, bool products, const tmap::Match_library& tech) {
  if (!half.cell || !full.cell || rb.inputs.size() != 2 || rb.outputs.size() != 1 || rb.nodes.size() != 1) {
    return false;
  }
  const auto& out = rb.outputs.front();
  auto sum = out.src_driver.get_master_node();
  const auto op = gu::type_op_of(sum);
  if ((op != Ntype_op::Sum && (op != Ntype_op::Mult || !products || !bind_gate(tech, and2, 2).match)) || out.sign || !unpinned_or_generated(sum)) {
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
  std::string_view role = "ware";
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
  // The carries of a row of column pairs. Generate and propagate alternate phase at every level, so each level is one
  // inverting gate, and a subtree serves every carry that needs it.
  struct Lookahead {
    Builder& build;
    struct Gates {
      Binding nand, nor, aoi, oai;
      [[nodiscard]] bool complete() const { return nand.match && nor.match && aoi.match && oai.match; }
    } gates;
    std::vector<std::pair<Pin, Pin>> columns;  // the second is invalid in a column with one bit
    unsigned first = 0;                        // product columns below the final carry chain are already complete
    std::map<std::pair<size_t, size_t>, Phased> generated{}, propagated{};

    static Gates bind(const tmap::Match_library& tech) {
      const auto a = kVar[0], b = kVar[1], c = kVar[2];
      return {bind_gate(tech, ~(a & b), 2), bind_gate(tech, ~(a | b), 2), bind_gate(tech, ~(a | (b & c)), 3), bind_gate(tech, ~(a & (b | c)), 3)};
    }
    // Where [low, high) divides: prefixes of every length then share their low parts.
    static size_t middle(size_t low, size_t high) { return low + std::bit_floor(high - low - 1); }
    static bool positive_is_cheaper(std::initializer_list<const Phased*> inputs) {
      int missing = 0;
      for (const auto* s : inputs) {
        missing += int(s->pos.is_invalid()) - int(s->neg.is_invalid());
      }
      return missing <= 0;
    }
    Phased& propagate(size_t low, size_t high) {
      auto [at, fresh] = propagated.try_emplace({low, high});
      auto& out = at->second;
      if (!fresh) {
        return out;
      }
      if (high == low + 1) {
        const auto [a, b] = columns[low];
        if (b.is_invalid()) {
          out.pos = a;
        } else {
          build.column = first + low;
          out.neg = build.gate(gates.nor, {a, b});
        }
        return out;
      }
      const auto mid = middle(low, high);
      auto& upper = propagate(mid, high);
      auto& lower = propagate(low, mid);
      const bool direct = positive_is_cheaper({&upper, &lower});
      const auto u = build.read(upper, !direct), l = build.read(lower, !direct);
      build.column = first + high - 1;
      (direct ? out.neg : out.pos) = build.gate(direct ? gates.nand : gates.nor, {u, l});
      return out;
    }
    // Nothing when no carry can leave [low, high).
    Phased& generate(size_t low, size_t high) {
      auto [at, fresh] = generated.try_emplace({low, high});
      auto& out = at->second;
      if (!fresh) {
        return out;
      }
      if (high == low + 1) {
        const auto [a, b] = columns[low];
        if (!b.is_invalid()) {
          build.column = first + low;
          out.neg = build.gate(gates.nand, {a, b});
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
      const bool direct = upper.none() ? positive_is_cheaper({&through, &lower}) : positive_is_cheaper({&upper, &through, &lower});
      const auto p = build.read(through, !direct), l = build.read(lower, !direct);
      const auto g = upper.none() ? Pin{} : build.read(upper, !direct);
      build.column = first + high - 1;
      auto& result = direct ? out.neg : out.pos;
      result = upper.none() ? build.gate(direct ? gates.nand : gates.nor, {p, l}) : build.gate(direct ? gates.aoi : gates.oai, {g, p, l});
      return out;
    }
  };
  bool arithmetic(const partition::Region_body& rb, Stage half, Stage full, bool products, std::string_view recipe) {
    if (recipe == Plan::kLogic || !eligible(rb, half, full, products, tech)) {
      return false;
    }
    Lookahead look{*this, Lookahead::bind(tech), {}};
    const unsigned group = look.gates.complete() ? Plan::group(recipe) : 0;
    // Add one or two bits per column, from `column` on, with the pins of the result in `bits`. The carry out of the last
    // column is returned. Groups after the first take their carry from the lookahead tree.
    const auto carry_chain = [&](auto& compress, std::vector<std::pair<Pin, Pin>> pairs, std::vector<Pin>& bits) {
      const auto first = column;
      const auto chain_row = row;
      look.first = first;
      look.columns = std::move(pairs);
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
        auto stage = compress(a, b, carry);
        bits.push_back(stage.first);
        carry = stage.second;
      }
      return carry;
    };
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
      std::vector<std::pair<Pin, Pin>> pairs;
      for (int i = 0; i < a.bits; ++i) {
        pairs.emplace_back(bit(a.name, i), bit(b.name, i));
      }
      const auto carry = carry_chain(compress, std::move(pairs), bits);
      bits.push_back(carry);
    } else {
      // A partial bit and the paired cells in front of it.
      struct Term {
        Pin pin;
        unsigned level;
      };
      std::vector<std::vector<Term>> columns(out.bits);
      qor.ware_selected = "paired-product";
      role = "pp";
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
          columns[column].push_back({gate(land, {x, rhs[j]}), 0});
        }
      }
      role = "csa";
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
        std::vector<std::vector<Term>> next(columns.size());
        for (column = 0; column < columns.size(); ++column) {
          auto& in = columns[column];
          auto& reduced = next[column];
          std::ranges::stable_sort(in, {}, &Term::level);
          size_t j = 0;
          while (in.size() - j + reduced.size() > target) {
            const bool two = in.size() - j + reduced.size() == target + 1;
            const auto level = in.at(j + (two ? 1 : 2)).level + 1;
            auto [sum, carry] = compress(in[j].pin, in[j + 1].pin, two ? Pin{} : in[j + 2].pin);
            j += two ? 2 : 3;
            reduced.push_back({sum, level});
            next.at(column + 1).push_back({carry, level});
          }
          reduced.insert(reduced.end(), in.begin() + j, in.end());
        }
        columns.swap(next);
      }
      ++row;
      column = 0;
      while (columns[column].size() == 1) {
        bits.push_back(columns[column++].front().pin);
      }
      // The top column holds only the carry of the one below it when compression left it empty.
      std::vector<std::pair<Pin, Pin>> pairs;
      for (size_t i = column; i < columns.size() && !columns[i].empty(); ++i) {
        pairs.emplace_back(columns[i][0].pin, columns[i].size() == 2 ? columns[i][1].pin : Pin{});
      }
      const auto carry = carry_chain(compress, std::move(pairs), bits);
      if (bits.size() < columns.size()) {
        bits.push_back(carry);
      }
    }
    if (group) {
      qor.ware_selected += std::format("-carry{}", group);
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
    role = "dec";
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
    role = "hold";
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
      const auto read_role = std::format("rd{}", port);
      role = read_role;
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
  size_t operations = 0;
  const auto accept = [&](const Node& n) -> std::optional<synth::Direct_ware> {
    const auto op = gu::type_op_of(n);
    if ((op != Ntype_op::Sum && (op != Ntype_op::Mult || !products || !bind_gate(*tech, and2, 2).match)) || !unpinned_or_generated(n)) {
      return {};
    }
    auto edges = n.inp_pins_snapshot();
    if (edges.size() != 2) {
      return {};
    }
    const auto a = edges[0].get_driver_pin(), b = edges[1].get_driver_pin();
    if (a == b || a.is_const() || b.is_const() || !gu::is_unsign(a) || !gu::is_unsign(b)) {
      return {};
    }
    const int64_t x = gu::bits_of(a), y = gu::bits_of(b);
    if (x < 2 || y < 2) {
      return {};
    }
    if (op == Ntype_op::Sum && (x != y || Ntype::sink_bank(op, edges[0].get_port_id()) || Ntype::sink_bank(op, edges[1].get_port_id()))) {
      return {};
    }
    const auto out = n.get_driver_pin(0);
    if (out.is_invalid() || !gu::is_unsign(out) || gu::bits_of(out) != (op == Ntype_op::Mult ? x + y : x + 1)
        || gu::masked_output_width(n) < unsigned(gu::bits_of(out))) {
      return {};
    }
    // Number every candidate, whatever its recipe, so a name means the same operation under every plan.
    auto instance = std::format("{}{}_{}", kIdentityPrefix, op == Ntype_op::Mult ? "mult" : "add", operations++);
    const auto pin = direct_pin(n);
    const auto recipe = pin.empty() ? std::string(plan.recipe(instance)) : pin;
    if (recipe == Plan::kLogic) {
      return {};
    }
    return synth::Direct_ware{recipe, std::move(instance), !pin.empty()};
  };
  auto children = synth::build_ware_modules(graphs, {}, false, accept);
  design.resolve_graphs.insert(design.resolve_graphs.end(), children.begin(), children.end());
}

bool Generator::defer(const partition::Region_body& rb) const {
  if (recipe_of(rb) == Plan::kLogic || !eligible(rb, half, full, products, *tech)) {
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
  return std::string(plan.recipe(std::format("@{}", rb.module_name)));
}

bool Generator::claim(std::string_view name, const Node& memory, const Node& source) {
  const auto pin = direct_pin(source);
  const auto recipe = pin.empty() ? std::string(plan.recipe(std::format("@{}", name), Plan::kMemory)) : pin;
  if (recipe == Plan::kLogic || recipe == "false" || !flop || flop->latch || flop->is_async() || !bind_gate(*tech, and2, 2).match) {
    return false;
  }
  auto spec = decode(memory);
  if (!spec) {
    return false;
  }
  spec->fast = recipe == Plan::kFastest;
  return memories.emplace(name, *spec).second;
}

bool Generator::build(const partition::Region_body& rb, std::vector<synth::Region_qor>& report) {
  synth::Region_qor q;
  q.module = rb.module_name;
  q.color = rb.color;
  q.input_nodes = rb.nodes.size();
  Builder builder{*rb.body, *rb.body->get_io()->get_library(), *tech, q};
  if (auto it = memories.find(rb.module_name); it != memories.end()) {
    builder.regfile(it->second, *flop);
    memories.erase(it);
  } else if (!builder.arithmetic(rb, half, full, products, recipe_of(rb))) {
    return false;
  }
  diag::stat("pass.tmap", "ware-direct", "progress").msg("{} {} {} cells area {:.4f}", q.module, q.ware_selected, q.gates, q.area).emit();
  report.push_back(std::move(q));
  return true;
}
}  // namespace livehd::ware
