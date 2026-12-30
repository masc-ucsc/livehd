// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Random word-level definitions and the value of their pins for given inputs, for tests that compare a pass with brute force.
#include <algorithm>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "gtest/gtest.h"
#include "inline_sub.hpp"
#include "node_util.hpp"

namespace livehd::random_graphs {
namespace gu = livehd::graph_util;

// What a pin of `bits` bits carries when its cell computes `v`.
inline int64_t cut(int64_t v, int bits, bool unsign) {
  const int64_t low = v & ((int64_t{1} << bits) - 1);
  return !unsign && ((low >> (bits - 1)) & 1) != 0 ? low - (int64_t{1} << bits) : low;
}

// The value of every pin of a graph for one assignment of its inputs, by the definition of each cell (graph/cell.hpp), on
// integers. Nothing here looks at single bits, except where the cell does.
class Values {
public:
  explicit Values(std::map<hhds::Port_id, int64_t> inputs) : inputs_(std::move(inputs)) {}

  // The same inputs, with nothing worked out: after a pass changed the graph.
  [[nodiscard]] Values again() const { return Values(inputs_); }

  // The value of a pin that no input tells: of a register, or of a memory.
  void set(const hhds::Pin_class& pin, int64_t v) { known_[pin] = cut(v, gu::bits_of(pin), gu::is_unsign(pin)); }

  // What its cell computes, before the declared width of the pin cuts it.
  int64_t uncut(const hhds::Pin_class& pin) { return compute(pin); }

  int64_t of(const hhds::Pin_class& pin) {
    if (pin.is_const()) {
      return gu::const_of(pin).to_just_i64();
    }
    if (gu::is_graph_input_pin(pin)) {
      return cut(inputs_.at(pin.get_port_id()), gu::bits_of(pin), gu::is_unsign(pin));
    }
    if (const auto it = known_.find(pin); it != known_.end()) {
      return it->second;
    }
    const auto v = cut(compute(pin), gu::bits_of(pin), gu::is_unsign(pin));
    known_.emplace(pin, v);
    return v;
  }

private:
  int64_t compute(const hhds::Pin_class& pin) {
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    std::vector<std::pair<hhds::Port_id, int64_t>> in;
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& d : sink.get_driver_pins()) {
        in.emplace_back(sink.get_port_id(), of(d));
      }
    }
    const auto at = [&](std::string_view name) { return of(gu::get_driver_of_sink_name(node, name)); };
    switch (op) {
      case Ntype_op::And: return fold(in, -1, [](int64_t a, int64_t b) { return a & b; });
      case Ntype_op::Or : return fold(in, 0, [](int64_t a, int64_t b) { return a | b; });
      case Ntype_op::Xor: return fold(in, 0, [](int64_t a, int64_t b) { return a ^ b; });
      case Ntype_op::Not: return -1 - in.front().second;
      case Ntype_op::Sum: {
        int64_t v = 0;
        for (const auto& [pid, x] : in) {
          v += Ntype::sink_bank(op, pid) != 0 ? -x : x;
        }
        return v;
      }
      case Ntype_op::Mult: return fold(in, 1, [](int64_t a, int64_t b) { return a * b; });
      case Ntype_op::EQ  : return std::ranges::all_of(in, [&](const auto& x) { return x.second == in.front().second; }) ? 1 : 0;
      case Ntype_op::Ror : return std::ranges::any_of(in, [](const auto& x) { return x.second != 0; }) ? 1 : 0;
      case Ntype_op::Mux : {
        const auto arms = static_cast<int64_t>(in.size()) - 1;
        const auto s = in.front().second;
        return in[static_cast<size_t>(s >= 0 && s < arms ? s + 1 : arms)].second;  // past the last arm: the last one
      }
      case Ntype_op::Hotmux: {
        for (size_t i = 0; i + 1 < in.size(); i += 2) {
          if (in[i].second != 0) {
            return in[i + 1].second;
          }
        }
        return in.size() % 2 != 0 ? in.back().second : 0;
      }
      case Ntype_op::Concat: {
        int64_t v = 0;
        for (size_t i = 0; i + 1 < in.size(); i += 2) {  // the highest lane first
          v = (v << in[i + 1].second) + cut(in[i].second, static_cast<int>(in[i + 1].second), true);
        }
        return v;
      }
      case Ntype_op::SHL     : return at("a") << at("b");
      case Ntype_op::SRA     : return at("a") >> at("b");
      case Ntype_op::Get_mask: return (at("a") >> at("lo")) & ((int64_t{1} << (at("hi") - at("lo"))) - 1);
      case Ntype_op::Set_mask: {
        const auto window = ((int64_t{1} << (at("hi") - at("lo"))) - 1) << at("lo");
        return (at("a") & ~window) | ((at("value") << at("lo")) & window);
      }
      case Ntype_op::Sext: return cut(at("a"), static_cast<int>(at("b")), false);
      case Ntype_op::Sub : {
        std::map<hhds::Port_id, int64_t> inside;
        for (const auto& [pid, x] : in) {
          inside.emplace(pid, x);
        }
        for (const auto& decl : node.get_subnode_io()->get_output_pin_decls()) {
          if (decl.port_id == pin.get_port_id()) {
            return cut(Values(inside).of(node.get_subnode_graph()->get_output_pin(decl.name).get_driver_pin()), static_cast<int>(decl.bits), decl.unsign);
          }
        }
        return 0;
      }
      default: ADD_FAILURE() << "no rule for " << Ntype::get_name(op); return 0;
    }
  }

  template <class F>
  static int64_t fold(const std::vector<std::pair<hhds::Port_id, int64_t>>& in, int64_t v, F f) {
    for (const auto& x : in) {
      v = f(v, x.second);
    }
    return v;
  }

  std::map<hhds::Port_id, int64_t> inputs_;
  absl::flat_hash_map<hhds::Pin_class, int64_t> known_;
};

// The cells of a definition, a line for each, for the message of a test that fails.
inline std::string text(hhds::Graph& graph) {
  const auto name = [](const hhds::Pin_class& pin) {
    if (pin.is_const()) {
      return gu::const_of(pin).to_pyrope();
    }
    const auto from = gu::is_graph_input_pin(pin) ? std::string("in") : std::format("n{}", pin.get_master_node().get_debug_nid());
    return std::format("{}.{}:{}{}", from, pin.get_port_id(), gu::is_unsign(pin) ? 'u' : 's', gu::bits_of(pin));
  };
  std::string out;
  for (auto node : graph.body().nodes()) {
    if (gu::is_builtin_node(node)) {
      continue;
    }
    out += std::format("n{} {}", node.get_debug_nid(), Ntype::get_name(gu::type_op_of(node)));
    for (const auto& pin : node.out_sorted_pins()) {
      out += std::format(" {}", name(pin));
    }
    out += " =";
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& d : sink.get_driver_pins()) {
        out += std::format(" {}<-{}", sink.get_port_id(), name(d));
      }
    }
    out += '\n';
  }
  for (const auto& decl : graph.get_io()->get_output_pin_decls()) {
    out += std::format("{} = {}\n", decl.name, name(graph.get_output_pin(decl.name).get_driver_pin()));
  }
  return out;
}

struct Port {
  int bits;
  bool unsign;
};

inline int width_of(int64_t low, int64_t high, bool unsign) {
  int bits = 1;
  while (unsign ? high >= (int64_t{1} << bits) : high >= (int64_t{1} << (bits - 1)) || low < -(int64_t{1} << (bits - 1))) {
    ++bits;
  }
  return bits;
}

// Definitions of random cells. The operands are inputs, constants of both signs and the cells made before. Every value is known
// for every assignment of the inputs while a definition grows, so each cell gets a width that holds its values, a wider one, or
// (with `cuts`) one that cuts them. Passes that rewrite cells expect pins and ports that hold their value.
class Maker {
public:
  Maker(std::mt19937& random, hhds::GraphLibrary& library, bool cuts = true, int instance_percent = 15)
      : random_(random), library_(library), cuts_(cuts), instance_percent_(instance_percent) {}

  // Every number that the selector of a Mux can have gets an arm. What a Mux reads past its arms depends on who is asked: the
  // prover takes the last arm, the Verilog writer and the blaster a zero.
  bool whole_muxes = false;

  std::shared_ptr<hhds::Graph> definition(const std::string& name, const std::vector<Port>& inputs, int outputs, int cells,
                                          const std::vector<std::shared_ptr<hhds::Graph>>& children) {
    auto io = library_.create_io(name);
    for (size_t i = 0; i < inputs.size(); ++i) {
      const auto port = std::format("i{}", i);
      io->add_input(port, static_cast<hhds::Port_id>(i + 1));
      io->set_bits(port, static_cast<uint32_t>(inputs[i].bits));
      io->set_unsign(port, inputs[i].unsign);
    }
    std::vector<Port> out;
    for (int i = 0; i < outputs; ++i) {
      out.push_back({between(1, 9), chance(60)});
      const auto port = std::format("o{}", i);
      io->add_output(port, static_cast<hhds::Port_id>(inputs.size() + 1 + static_cast<size_t>(i)));
      io->set_bits(port, static_cast<uint32_t>(out.back().bits));
      io->set_unsign(port, out.back().unsign);
    }
    graph_ = io->create_graph();
    pins_.clear();
    cells_.clear();
    for (size_t i = 0; i < inputs.size(); ++i) {
      const auto pin = graph_->get_input_pin(std::format("i{}", i));
      gu::set_bits(pin, inputs[i].bits);
      inputs[i].unsign ? gu::set_unsign(pin) : gu::set_sign(pin);
      pins_.push_back(pin);
    }
    assign(inputs);
    for (int i = 0; i < cells; ++i) {
      const auto n = children.empty() ? 0 : static_cast<int>(children.size());
      n > 0 && chance(instance_percent_) ? instance(children[static_cast<size_t>(between(0, n - 1))]) : cell();
    }
    for (int i = 0; i < outputs; ++i) {
      const auto& pin = pins_[pins_.size() - 1 - static_cast<size_t>(between(0, 3))];
      fitted(pin, out[static_cast<size_t>(i)]).connect_sink(graph_->get_output_pin(std::format("o{}", i)));
    }
    return graph_;
  }

  [[nodiscard]] const std::vector<hhds::Pin_class>& cells() const { return cells_; }
  [[nodiscard]] const std::vector<hhds::Node_class>& instances() const { return instances_; }
  [[nodiscard]] std::vector<Values>& values() { return values_; }

private:
  int between(int a, int b) { return std::uniform_int_distribution<int>(a, b)(random_); }
  bool chance(int percent) { return between(1, 100) <= percent; }

  void assign(const std::vector<Port>& inputs) {
    std::vector<std::map<hhds::Port_id, int64_t>> all{{}};
    for (size_t i = 0; i < inputs.size(); ++i) {
      std::vector<std::map<hhds::Port_id, int64_t>> next;
      for (const auto& one : all) {
        for (int64_t v = 0; v < (int64_t{1} << inputs[i].bits); ++v) {
          next.push_back(one);
          next.back()[static_cast<hhds::Port_id>(i + 1)] = v;
        }
      }
      all = std::move(next);
    }
    values_.clear();
    for (auto& one : all) {
      values_.emplace_back(std::move(one));
    }
  }

  hhds::Pin_class constant(int64_t v) { return gu::create_const(*graph_, *Dlop::create_integer(v)); }

  // `pin` for a port of this width and sign.
  hhds::Pin_class fitted(const hhds::Pin_class& pin, const Port& port) {
    if (cuts_) {
      return pin;
    }
    if (pin.is_const()) {
      return constant(cut(gu::const_of(pin).to_just_i64(), port.bits, port.unsign));
    }
    return gu::is_unsign(pin) == port.unsign && gu::bits_of(pin) <= port.bits ? pin : gu::fit_to_port(*graph_, pin, port.bits, !port.unsign);
  }

  // One of the pins that `good` accepts, if there is one: often a new one.
  template <class F>
  hhds::Pin_class pick(F good) {
    for (int tries = 0; tries < 20; ++tries) {
      const auto n = static_cast<int>(pins_.size());
      const auto& pin = pins_[static_cast<size_t>(chance(50) ? between(std::max(0, n - 4), n - 1) : between(0, n - 1))];
      if (good(pin)) {
        return pin;
      }
    }
    return {};
  }

  hhds::Pin_class operand() {
    if (chance(35)) {
      static constexpr int64_t kValues[] = {0, 1, -1, 2, 6, 8, -8, 12, 0x30, 0x55, 0xF0, -2, -16, -86};
      return chance(80) ? constant(kValues[between(0, std::size(kValues) - 1)]) : constant(between(-70, 200));
    }
    return pick([](const auto&) { return true; });
  }

  hhds::Pin_class condition() {
    if (const auto pin = pick([](const auto& p) { return gu::bits_of(p) == 1 && gu::is_unsign(p); }); !pin.is_invalid()) {
      return pin;
    }
    auto node = gu::create_typed_node(*graph_, Ntype_op::Ror);
    operand().connect_sink(gu::setup_sink_by_name(node, "as"));
    return finish(node.create_driver_pin(0), Port{1, true});
  }

  hhds::Pin_class narrow(int bits) {
    const auto pin = pick([&](const auto& p) { return gu::bits_of(p) <= bits && gu::is_unsign(p); });
    return pin.is_invalid() ? constant(between(0, 3)) : pin;
  }

  // Zero or more: a constant, a narrow value, the index * scale + bias of a word select, or a choice of constants.
  hhds::Pin_class amount() {
    switch (between(0, 3)) {
      case 0: return constant(between(0, 9));
      case 1: return narrow(3);
      case 2: {
        auto scale = gu::create_typed_node(*graph_, Ntype_op::Mult);
        narrow(2).connect_sink(gu::setup_sink_by_name(scale, "as"));
        constant(between(1, 4)).connect_sink(gu::setup_sink_by_name(scale, "as"));
        const auto scaled = finish(scale.create_driver_pin(0), Port{5, true});
        auto bias = gu::create_typed_node(*graph_, Ntype_op::Sum);
        scaled.connect_sink(gu::setup_sink_by_name(bias, "as"));
        constant(between(0, 3)).connect_sink(gu::setup_sink_by_name(bias, "as"));
        return finish(bias.create_driver_pin(0), Port{6, true});
      }
      default: {
        auto mux = gu::create_typed_node(*graph_, Ntype_op::Mux);
        condition().connect_sink(gu::setup_sink_pid(mux, 0));
        constant(between(0, 9)).connect_sink(gu::setup_sink_pid(mux, 1));
        constant(between(0, 9)).connect_sink(gu::setup_sink_pid(mux, 2));
        return finish(mux.create_driver_pin(0), Port{4, true});
      }
    }
  }

  // The cell of `pin` has its operands: give it a width, and its value for every assignment.
  hhds::Pin_class finish(const hhds::Pin_class& pin, std::optional<Port> stamp = {}) {
    if (!stamp) {
      int64_t low = 0, high = 0;
      for (auto& v : values_) {
        const auto x = v.uncut(pin);
        low = std::min(low, x);
        high = std::max(high, x);
      }
      stamp = Port{0, low >= 0 && chance(80)};
      const int whole = width_of(low, high, stamp->unsign);
      stamp->bits = chance(60) ? whole : chance(50) ? whole + between(1, 3) : cuts_ ? between(1, whole) : whole;
      stamp->unsign = stamp->unsign || (stamp->bits < whole && chance(50));
      if (stamp->bits > kMostBits && !cuts_) {
        static_cast<void>(finish(pin, stamp));
        return finish(gu::create_get_mask(*graph_, pin, 0, kMostBits - 2).create_driver_pin(0));
      }
      stamp->bits = std::min(stamp->bits, kMostBits);
    }
    gu::set_bits(pin, stamp->bits);
    stamp->unsign ? gu::set_unsign(pin) : gu::set_sign(pin);
    for (auto& v : values_) {
      static_cast<void>(v.of(pin));
    }
    if (stamp->bits <= kMostBits) {
      pins_.push_back(pin);
      cells_.push_back(pin);
    }
    return pin;
  }

  void cell() {
    static constexpr Ntype_op kOps[]
        = {Ntype_op::And, Ntype_op::Or,     Ntype_op::Xor,    Ntype_op::Not, Ntype_op::Sum, Ntype_op::Mult,     Ntype_op::EQ,       Ntype_op::Ror,
           Ntype_op::Mux, Ntype_op::Hotmux, Ntype_op::Concat, Ntype_op::SHL, Ntype_op::SRA, Ntype_op::Get_mask, Ntype_op::Set_mask, Ntype_op::Sext};
    const auto op = kOps[between(0, std::size(kOps) - 1)];
    std::vector<std::pair<hhds::Port_id, hhds::Pin_class>> in;
    std::vector<std::pair<std::string_view, hhds::Pin_class>> named;
    switch (op) {
      case Ntype_op::Not:
        named = {
            {"a", operand()}
        };
        break;
      case Ntype_op::Sum:
        for (int i = between(2, 4); i > 0; --i) {
          named.emplace_back(chance(60) ? "as" : "bs", operand());
        }
        break;
      case Ntype_op::Mult:
        named = {
            {"as", chance(40) ? condition() : operand()},
            {"as",                            operand()}
        };
        break;
      case Ntype_op::Mux: {
        const int bits = between(1, 2);
        int arms = between(2, 1 << bits);
        const auto select = chance(15) ? constant(between(0, 3)) : narrow(bits);
        if (whole_muxes) {
          arms = select.is_const() ? std::max(arms, static_cast<int>(gu::const_of(select).to_just_i64()) + 1) : 1 << bits;
        }
        in = {
            {0, select}
        };
        for (int i = arms; i > 0; --i) {
          in.emplace_back(static_cast<hhds::Port_id>(in.size()), operand());
        }
        break;
      }
      case Ntype_op::Hotmux: {  // at most one control is active: they compare one value to different numbers
        const auto x = narrow(3);
        const int arms = between(1, 3), first = between(0, 3);
        for (int i = 0; i < arms; ++i) {
          auto same = gu::create_typed_node(*graph_, Ntype_op::EQ);
          x.connect_sink(gu::setup_sink_by_name(same, "as"));
          constant(first + i).connect_sink(gu::setup_sink_by_name(same, "as"));
          in.emplace_back(static_cast<hhds::Port_id>(2 * i), finish(same.create_driver_pin(0), Port{1, true}));
          in.emplace_back(static_cast<hhds::Port_id>(2 * i + 1), operand());
        }
        if (chance(50)) {
          in.emplace_back(static_cast<hhds::Port_id>(2 * arms), operand());
        }
        break;
      }
      case Ntype_op::Concat:
        for (int i = 0; i < 3; ++i) {
          const int window = between(1, 5);
          in.emplace_back(static_cast<hhds::Port_id>(2 * i), fitted(operand(), {window, true}));
          in.emplace_back(static_cast<hhds::Port_id>(2 * i + 1), constant(window));
        }
        break;
      case Ntype_op::SHL:
      case Ntype_op::SRA:
        named = {
            {"a", operand()},
            {"b",  amount()}
        };
        break;
      case Ntype_op::Get_mask:
        named = {
            {"a", operand()}
        };
        break;
      case Ntype_op::Set_mask:
        named = {
            {    "a", operand()},
            {"value", operand()}
        };
        break;
      case Ntype_op::Sext:
        named = {
            {"a", operand()},
            {"b", constant(between(1, 9))}
        };
        break;
      default:
        for (int i = op == Ntype_op::Ror ? 1 : between(2, 3); i > 0; --i) {
          named.emplace_back("as", operand());
        }
    }
    auto node = gu::create_typed_node(*graph_, op);
    for (const auto& [pid, pin] : in) {
      pin.connect_sink(gu::setup_sink_pid(node, pid));
    }
    for (const auto& [name, pin] : named) {
      pin.connect_sink(gu::setup_sink_by_name(node, name));
    }
    if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask) {
      const int lo = between(0, 6);
      gu::connect_bit_range(node, lo, lo + between(1, 6));
    }
    finish(node.create_driver_pin(0));
  }

  void instance(const std::shared_ptr<hhds::Graph>& child) {
    auto node = gu::create_typed_node(*graph_, Ntype_op::Sub);
    node.set_subnode(child->get_io());
    for (const auto& decl : child->get_io()->get_input_pin_decls()) {
      fitted(operand(), {static_cast<int>(decl.bits), decl.unsign}).connect_sink(node.create_sink_pin(decl.port_id));
    }
    for (const auto& decl : child->get_io()->get_output_pin_decls()) {
      finish(node.create_driver_pin(decl.port_id), Port{static_cast<int>(decl.bits), decl.unsign});
    }
    instances_.push_back(node);
  }

  static constexpr int kMostBits = 14;  // of an operand, so that no value leaves 64 bits

  std::mt19937& random_;
  hhds::GraphLibrary& library_;
  bool cuts_;
  int instance_percent_;
  std::shared_ptr<hhds::Graph> graph_;
  std::vector<hhds::Pin_class> pins_, cells_;
  std::vector<hhds::Node_class> instances_;
  std::vector<Values> values_;
};

}  // namespace livehd::random_graphs
