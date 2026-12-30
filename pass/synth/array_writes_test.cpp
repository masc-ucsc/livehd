// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "array_writes.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "affine_amount.hpp"
#include "gtest/gtest.h"
#include "hhds/graph.hpp"
#include "memory_view.hpp"
#include "node_util.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;
using Pin = hhds::Pin_class;
using Inputs = std::map<std::string, int64_t>;

// Writes to arrays as the front ends emit them, over words of at most 60 bits. Of a wider shift the checks see the low bits.
struct Fixture {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::GraphIO> io;
  std::shared_ptr<hhds::Graph> graph;
  hhds::Port_id port = 1;

  struct Port {
    std::string name;
    int bits;
    bool is_signed = false;
  };
  std::vector<Port> ports;

  explicit Fixture(std::vector<Port> inputs, int bits, int outputs = 1) : ports(std::move(inputs)) {
    io = library.create_io("dut");
    for (const auto& input : ports) {
      io->add_input(input.name, port++);
      io->set_bits(input.name, static_cast<uint32_t>(input.bits));
      io->set_unsign(input.name, !input.is_signed);
    }
    for (int k = 0; k < outputs; ++k) {
      const auto name = std::format("q{}", k);
      io->add_output(name, port++);
      io->set_bits(name, static_cast<uint32_t>(bits));
      io->set_unsign(name, true);
    }
    graph = io->create_graph();
    for (const auto& input : ports) {
      const auto pin = graph->get_input_pin(input.name);
      input.is_signed ? gu::set_sbits(pin, input.bits) : gu::set_ubits(pin, input.bits);
    }
  }

  Pin input(const std::string& name) { return graph->get_input_pin(name); }
  Pin number(int64_t value) { return gu::create_const(*graph, *Dlop::create_integer(value)); }
  static int64_t ones(int bits) { return bits < 63 ? (int64_t{1} << bits) - 1 : -1; }

  Pin cell(Ntype_op op, const std::vector<Pin>& inputs, int bits, bool is_signed = false) {
    const auto node = gu::create_typed_node(*graph, op);
    const bool positional = op == Ntype_op::Mux || op == Ntype_op::Hotmux || op == Ntype_op::Concat;
    for (hhds::Port_id at = 0; const auto& pin : inputs) {
      if (positional) {
        pin.connect_sink(node.create_sink_pin(at++));
      } else if (op == Ntype_op::SHL || op == Ntype_op::SRA || op == Ntype_op::Sext) {
        pin.connect_sink(gu::setup_sink_by_name(node, at++ == 0 ? "a" : "b"));
      } else {
        pin.connect_sink(gu::setup_sink_by_name(node, "as"));
      }
    }
    const auto out = node.create_driver_pin(0);
    is_signed ? gu::set_sbits(out, bits) : gu::set_ubits(out, bits);
    return out;
  }
  Pin slice(const Pin& pin, int low, int bits) {
    const auto out = gu::create_get_mask(*graph, pin, low, low + bits).create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  }
  Pin times(const Pin& pin, int64_t factor, int bits) { return cell(Ntype_op::Mult, {pin, number(factor)}, bits); }
  Pin plus(const std::vector<Pin>& pins, int bits) { return cell(Ntype_op::Sum, pins, bits); }

  // word[position +: size] = data. The shifts can reach past the word.
  Pin write(const Pin& word, const Pin& position, const Pin& data, int size, int reach = 0) {
    const int bits = gu::bits_of(word), wide = std::max(bits, reach);
    const auto mask = cell(Ntype_op::SHL, {number(ones(size)), position}, wide);
    const auto keep = cell(Ntype_op::And, {word, cell(Ntype_op::Xor, {mask, number(ones(bits))}, wide)}, bits);
    const auto shifted = cell(Ntype_op::SHL, {data, position}, wide);
    return cell(Ntype_op::Or, {keep, wide > bits ? slice(shifted, 0, bits) : shifted}, bits);
  }
  // word[position +: size], or entry `position` of that size, which a memory without a clock reads.
  Pin read(const Pin& word, const Pin& position, int size) { return slice(cell(Ntype_op::SRA, {word, position}, gu::bits_of(word)), 0, size); }
  Pin memory_read(const Pin& word, const Pin& position, int size) {
    const auto node = gu::create_typed_node(*graph, Ntype_op::Memory);
    for (const auto& [name, value] : {std::pair("bits", size), std::pair("size", gu::bits_of(word) / size), std::pair("type", int{Ntype::Memory_type_array})}) {
      number(value).connect_sink(gu::setup_sink_by_name(node, name));
    }
    word.connect_sink(gu::setup_sink_by_name(node, "update"));
    position.connect_sink(gu::setup_sink_by_name(node, "addr"));
    const auto out = node.create_driver_pin(0);
    gu::set_ubits(out, size);
    return out;
  }
  // `pin` with other bits from bit `low` up.
  Pin with(const Pin& pin, int low, const Pin& other) {
    const auto out = gu::create_set_mask(*graph, pin, other, low, low + gu::bits_of(other)).create_driver_pin(0);
    gu::set_ubits(out, gu::bits_of(pin));
    return out;
  }
  Pin mux(const Pin& when, const Pin& data, const Pin& other) { return cell(Ntype_op::Mux, {when, other, data}, gu::bits_of(other)); }
  void connect(const Pin& pin, int k = 0) { pin.connect_sink(graph->get_output_pin(std::format("q{}", k))); }

  // ---- values as the cells pass them on -------------------------------------------

  static int64_t fit(const Pin& pin, int64_t value) {
    const int bits = std::min(gu::bits_of(pin), 63);
    value &= ones(bits);
    return !gu::is_unsign(pin) && bits < 63 && (value >> (bits - 1) & 1) != 0 ? value - (int64_t{1} << bits) : value;
  }
  // One pass over the cells. In a loop a cell reads what the pass before has left.
  struct Pass {
    std::map<uint64_t, int64_t> values, before;
    std::set<uint64_t> open;
    bool loop = false;
  };
  int64_t eval(const Pin& pin, const Inputs& inputs, Pass& pass) {
    if (pin.is_const()) {
      return gu::const_of(pin).to_just_i64();
    }
    if (gu::is_graph_input_pin(pin)) {
      return inputs.at(std::string(pin.get_pin_name()));
    }
    const auto key = static_cast<uint64_t>(pin.get_class_index().value);
    if (const auto it = pass.values.find(key); it != pass.values.end()) {
      return it->second;
    }
    if (!pass.open.insert(key).second) {
      pass.loop = true;
      return pass.before[key];
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    std::vector<std::pair<hhds::Port_id, int64_t>> in;
    for (const auto& sink : node.inp_sorted_pins()) {
      in.emplace_back(sink.get_port_id(), eval(sink.get_driver_pin(), inputs, pass));
    }
    const auto unsigned_of = [](const Pin& p, int64_t value) { return p.is_const() ? value : value & ones(gu::bits_of(p)); };
    int64_t out = in.front().second;
    switch (op) {
      case Ntype_op::And:
        for (const auto& [_, v] : in) {
          out &= v;
        }
        break;
      case Ntype_op::Or:
        for (const auto& [_, v] : in) {
          out |= v;
        }
        break;
      case Ntype_op::Xor:
        out = 0;
        for (const auto& [_, v] : in) {
          out ^= v;
        }
        break;
      case Ntype_op::Not: out = ~out; break;
      case Ntype_op::Ror: out = std::ranges::any_of(in, [](const auto& v) { return v.second != 0; }) ? 1 : 0; break;
      case Ntype_op::EQ : out = in[0].second == in[1].second ? 1 : 0; break;
      case Ntype_op::Sum:
        out = 0;
        for (const auto& [p, v] : in) {
          out += Ntype::sink_bank(op, p) == 1 ? -v : v;
        }
        break;
      case Ntype_op::Mult:
        out = 1;
        for (const auto& [_, v] : in) {
          out *= v;
        }
        break;
      case Ntype_op::Mux   : out = in[in.size() > 3 ? static_cast<size_t>(in[0].second) + 1 : in[0].second != 0 ? 2 : 1].second; break;
      case Ntype_op::Hotmux: {
        const auto from = gu::hotmux_inputs(node);
        out = from.fallback.is_invalid() ? 0 : eval(from.fallback, inputs, pass);
        int active = 0;
        for (const auto& [control, value] : from.arms) {
          if (eval(control, inputs, pass) != 0) {
            out = eval(value, inputs, pass);
            ++active;
          }
        }
        EXPECT_LE(active, 1) << "the conditions of a Hotmux overlap";
        break;
      }
      case Ntype_op::SHL: {
        const auto by = static_cast<uint64_t>(unsigned_of(gu::get_driver_of_sink_name(node, "b"), in[1].second));
        out = by >= 63 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(in[0].second) << by);
        break;
      }
      case Ntype_op::SRA: {
        const auto by = static_cast<uint64_t>(unsigned_of(gu::get_driver_of_sink_name(node, "b"), in[1].second));
        out = in[0].second >> std::min(by, uint64_t{63});
        break;
      }
      case Ntype_op::Sext: {
        const int keep = static_cast<int>(in[1].second);
        out = (out & ones(keep)) - ((out >> (keep - 1) & 1) != 0 ? int64_t{1} << keep : 0);
        break;
      }
      case Ntype_op::Get_mask: {
        const auto [low, high] = *gu::bit_range(node);
        out = out >> low & ones(high - low);
        break;
      }
      case Ntype_op::Set_mask: {
        const auto [low, high] = *gu::bit_range(node);
        const auto value = eval(gu::get_driver_of_sink_name(node, "value"), inputs, pass);
        out = (out & ~(ones(high - low) << low)) | ((value & ones(high - low)) << low);
        break;
      }
      case Ntype_op::Memory: {
        const auto memory = gu::memory_view(node);
        const auto index = eval(memory.reads.at(0).addr, inputs, pass);
        out = index < memory.size ? eval(memory.update, inputs, pass) >> (index * memory.bits) : 0;
        break;
      }
      case Ntype_op::Concat: {
        out = 0;
        for (const auto& lane : gu::concat_lanes(node)) {
          EXPECT_TRUE(gu::concat_lane_fits(lane));
          out |= (eval(lane.value, inputs, pass) & ones(lane.width)) << lane.offset;
        }
        break;
      }
      default: ADD_FAILURE() << "unexpected " << Ntype::get_name(op);
    }
    pass.open.erase(key);
    return pass.values[key] = fit(pin, out);
  }
  int64_t output(int k, const Inputs& inputs) {
    const auto pin = graph->get_output_pin(std::format("q{}", k));
    for (Pass pass;; pass = {.values = {}, .before = std::move(pass.values), .open = {}}) {
      const auto value = eval(pin.get_driver_pin(), inputs, pass);
      if (!pass.loop || pass.values == pass.before) {
        return value & ones(static_cast<int>(io->get_bits(pin.get_pin_name())));
      }
    }
  }

  // ---- the check --------------------------------------------------------------------

  // Splits the writes and compares all outputs for every value of the narrow inputs with random others.
  Array_writes_stats split(int outputs = 1, int rounds = 400, uint64_t seed = 7) {
    std::mt19937_64 random(seed);
    std::vector<Inputs> vectors(static_cast<size_t>(rounds));
    for (size_t round = 0; round < vectors.size(); ++round) {
      size_t all = round;  // the narrow inputs count through their values
      for (const auto& input : ports) {
        int64_t value = static_cast<int64_t>(random()) & ones(input.bits);
        if (input.bits <= 4) {
          value = static_cast<int64_t>(all) & ones(input.bits);
          all >>= input.bits;
        } else if (random() % 2 == 0) {
          value &= 15;  // of a wide index, the ones that name an entry
        }
        vectors[round][input.name] = fit(graph->get_input_pin(input.name), value);
      }
    }
    std::vector<int64_t> before;
    for (const auto& vector : vectors) {
      for (int k = 0; k < outputs; ++k) {
        before.push_back(output(k, vector));
      }
    }
    const auto stats = split_array_writes(*graph);
    for (size_t i = 0; const auto& vector : vectors) {
      for (int k = 0; k < outputs; ++k) {
        std::string text;
        for (const auto& [name, value] : vector) {
          text += std::format(" {}={:x}", name, value);
        }
        EXPECT_EQ(output(k, vector), before[i++]) << "q" << k << text;
      }
    }
    return stats;
  }

  // The widest cell of these operations.
  int widest(std::initializer_list<Ntype_op> ops) {
    int bits = 0;
    for (const auto& node : graph->body().nodes()) {
      if (std::ranges::contains(ops, gu::type_op_of(node))) {
        bits = std::max(bits, gu::bits_of(node.create_driver_pin(0)));
      }
    }
    return bits;
  }
  int count(Ntype_op op) {
    int cells = 0;
    for (const auto& node : graph->body().nodes()) {
      cells += gu::type_op_of(node) == op ? 1 : 0;
    }
    return cells;
  }
  int selected_bits() {
    int bits = 0;
    for (const auto& node : graph->body().nodes()) {
      bits += gu::type_op_of(node) == Ntype_op::Mux || gu::type_op_of(node) == Ntype_op::Hotmux ? gu::bits_of(node.create_driver_pin(0)) : 0;
    }
    return bits;
  }
  int gates() { return widest({Ntype_op::And, Ntype_op::Or, Ntype_op::Xor, Ntype_op::Mux, Ntype_op::Hotmux}); }
};

// a[i].field = data, if (en), with five entries of 11 bits and three index bits.
TEST(Array_writes, a_field_write_reads_the_index_once_per_entry) {
  Fixture f(
      {
          { "a", 55},
          { "i",  3},
          {"en",  1},
          { "d",  3}
  },
      55);
  const auto position = f.plus({f.times(f.input("i"), 11, 7), f.number(4)}, 7);
  f.connect(f.mux(f.input("en"), f.write(f.input("a"), position, f.input("d"), 3), f.input("a")));
  const auto stats = f.split();
  EXPECT_EQ(stats.writes, 2U);
  EXPECT_EQ(stats.words, 1U);
  EXPECT_EQ(stats.windows, 5U);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
  EXPECT_EQ(f.count(Ntype_op::Mult), 0);
  EXPECT_EQ(f.count(Ntype_op::EQ), 5);
  EXPECT_EQ(f.count(Ntype_op::Mux), 5);
  EXPECT_EQ(f.gates(), 3);
}

// The conditions of a Hotmux can hold together when nothing says that they do not.
TEST(Array_writes, a_hotmux_without_a_proof_stays) {
  for (const bool proven : {false, true}) {
    Fixture f(
        {
            {"a", 40},
            {"i",  3},
            {"c",  2},
            {"d",  8}
    },
        40);
    const auto c = f.slice(f.input("c"), 0, 1), only = f.cell(Ntype_op::EQ, {c, f.number(0)}, 1);
    const auto next = f.write(f.input("a"), f.times(f.input("i"), 8, 6), f.input("d"), 8);
    const auto other = f.cell(Ntype_op::And, {only, f.slice(f.input("c"), 1, 1)}, 1);
    const auto pin = f.cell(Ntype_op::Hotmux, {c, next, other, f.number(0), f.input("a")}, 40);
    if (proven) {
      gu::set_proven(pin.get_master_node(), gu::kFormalOnehot);
    }
    f.connect(pin);
    f.split();
    EXPECT_EQ(f.widest({Ntype_op::Hotmux}), proven ? 8 : 40);
  }
}

// Two writes one after the other: the later one wins where both name an entry, and another entry keeps the first.
TEST(Array_writes, the_last_write_wins) {
  Fixture f(
      {
          {"a", 40},
          {"i",  3},
          {"j",  3},
          {"d",  8},
          {"e",  8}
  },
      40);
  const auto first = f.write(f.input("a"), f.times(f.input("i"), 8, 6), f.input("d"), 8);
  f.connect(f.write(first, f.times(f.input("j"), 8, 6), f.input("e"), 8));
  EXPECT_EQ(f.split().words, 1U);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
  EXPECT_EQ(f.gates(), 8);
  EXPECT_EQ(f.count(Ntype_op::Mux) + f.count(Ntype_op::Hotmux), 10);  // two selects for each entry
}

// if (c) a[i] = d; else a[j] = e: one select for each entry and no other over the array.
TEST(Array_writes, both_arms_of_an_if_write) {
  Fixture f(
      {
          {"a", 40},
          {"i",  3},
          {"j",  3},
          {"c",  1},
          {"d",  8},
          {"e",  8}
  },
      40);
  const auto then = f.write(f.input("a"), f.times(f.input("i"), 8, 6), f.input("d"), 8);
  const auto other = f.write(f.input("a"), f.times(f.input("j"), 8, 6), f.input("e"), 8);
  f.connect(f.mux(f.input("c"), then, other));
  f.split();
  EXPECT_EQ(f.count(Ntype_op::Hotmux), 5);
  EXPECT_EQ(f.count(Ntype_op::Mux), 0);
  EXPECT_EQ(f.gates(), 8);
}

// if (g) a[i] = d; if (h) a[i] = d; the two enables share the comparison with the entry.
TEST(Array_writes, equal_writes_join_their_conditions) {
  Fixture f(
      {
          {"a", 40},
          {"i",  3},
          {"g",  1},
          {"h",  1},
          {"d",  8}
  },
      40);
  const auto position = f.times(f.input("i"), 8, 6);
  const auto first = f.mux(f.input("g"), f.write(f.input("a"), position, f.input("d"), 8), f.input("a"));
  f.connect(f.mux(f.input("h"), f.write(first, position, f.input("d"), 8), first));
  f.split();
  EXPECT_EQ(f.count(Ntype_op::Mux), 5);
  EXPECT_EQ(f.count(Ntype_op::Or), 1);
  EXPECT_EQ(f.count(Ntype_op::And), 5);
}

// The arms of a case write different fields of an entry, and one of them the whole array.
TEST(Array_writes, arms_of_a_case) {
  for (const bool index : {false, true}) {
    Fixture f(
        {
            {"a", 54},
            {"b", 54},
            {"i",  4},
            {"s",  2},
            {"d",  5}
    },
        54);
    const auto low = f.times(f.input("i"), 9, 8);
    const auto one = f.write(f.input("a"), low, f.input("d"), 5);
    const auto other = f.write(f.input("a"), f.plus({low, f.number(5)}, 8), f.slice(f.input("d"), 0, 4), 4);
    const std::vector<Pin> values{one, other, f.input("b"), f.input("a")};
    std::vector<Pin> inputs;
    if (index) {
      inputs = values;
      inputs.insert(inputs.begin(), f.input("s"));
    } else {
      for (int k = 0; k < 3; ++k) {
        inputs.push_back(f.cell(Ntype_op::EQ, {f.input("s"), f.number(k)}, 1));
        inputs.push_back(values[static_cast<size_t>(k)]);
      }
      inputs.push_back(values[3]);
    }
    f.connect(f.cell(index ? Ntype_op::Mux : Ntype_op::Hotmux, inputs, 54));
    EXPECT_EQ(f.split().words, 1U);
    EXPECT_LE(f.gates(), 5);
    EXPECT_EQ(f.count(Ntype_op::Hotmux), 12);
  }
}

// a[i][j] with an inner index past its dimension names a place in the next outer entry, as the shift does.
TEST(Array_writes, nested_indexes) {
  Fixture f(
      {
          {"a", 60},
          {"i",  3},
          {"j",  2},
          {"d",  5}
  },
      60);
  const auto position = f.plus({f.times(f.input("i"), 15, 7), f.times(f.input("j"), 5, 4)}, 7);
  f.connect(f.write(f.input("a"), position, f.input("d"), 5));
  EXPECT_EQ(f.split().windows, 12U);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
  EXPECT_EQ(f.gates(), 5);
}

// An index of any width and sign: numbers outside of the array write nothing.
TEST(Array_writes, wide_and_signed_indexes) {
  Fixture f(
      {
          {"a", 42},
          {"w", 40},
          {"s", 4, true},
          {"d", 6}
  },
      42, 2);
  f.connect(f.write(f.input("a"), f.times(f.input("w"), 6, 43), f.input("d"), 6), 0);
  const auto position = f.cell(Ntype_op::Sum, {f.cell(Ntype_op::Mult, {f.input("s"), f.number(6)}, 8, true), f.number(12)}, 8, true);
  f.connect(f.write(f.input("a"), position, f.input("d"), 6), 1);
  EXPECT_EQ(f.split(2).writes, 4U);
  EXPECT_EQ(f.gates(), 6);
}

// The shifts of a wide index reach far past the array. Only the positions that something reads count.
TEST(Array_writes, positions_that_nothing_reads) {
  constexpr int kReach = 6 << 14;
  const auto check = [&](const char* what, bool splits, const auto& read) {
    SCOPED_TRACE(what);
    Fixture f(
        {
            {"a", 42},
            {"w", 14},
            {"c",  1},
            {"d",  6}
    },
        42);
    const auto shift = [&](const Pin& data) { return f.cell(Ntype_op::SHL, {data, f.times(f.input("w"), 6, 17)}, kReach); };
    f.connect(read(f, shift));
    f.split();
    EXPECT_EQ(f.count(Ntype_op::SHL), splits ? 0 : 1);
  };
  check("write", true, [](Fixture& f, const auto&) { return f.write(f.input("a"), f.times(f.input("w"), 6, 17), f.input("d"), 6, kReach); });
  check("Not", true,
        [](Fixture& f, const auto& shift) { return f.cell(Ntype_op::And, {f.input("a"), f.cell(Ntype_op::Not, {shift(f.number(63))}, kReach, true)}, 42); });
  check("Or", true, [](Fixture& f, const auto& shift) { return f.slice(f.cell(Ntype_op::Or, {shift(f.input("d")), f.input("a")}, kReach), 0, 42); });
  check("Mux", true,
        [](Fixture& f, const auto& shift) { return f.slice(f.cell(Ntype_op::Mux, {f.input("c"), f.input("a"), shift(f.input("d"))}, kReach), 0, 42); });
  check("Hotmux", true, [](Fixture& f, const auto& shift) {
    const auto wide = f.cell(Ntype_op::Hotmux, {f.input("c"), shift(f.input("d")), f.input("a")}, kReach);
    gu::set_proven(wide.get_master_node(), gu::kFormalOnehot);
    return f.slice(wide, 0, 42);
  });
  check("Concat", true, [](Fixture& f, const auto& shift) {
    return f.slice(f.cell(Ntype_op::Concat, {shift(f.input("d")), f.number(kReach), f.input("c"), f.number(1)}, kReach + 1), 0, 42);
  });
  check("Set_mask", true, [](Fixture& f, const auto& shift) { return f.slice(f.with(shift(f.input("d")), 3, f.input("c")), 0, 42); });
  check("a field", true, [](Fixture& f, const auto& shift) { return f.slice(shift(f.input("d")), 20, 9); });
  check("the end", false, [](Fixture& f, const auto& shift) { return f.slice(shift(f.input("d")), kReach - 9, 9); });
  check("a cell of unknown width", false, [](Fixture& f, const auto& shift) {
    const auto wide = shift(f.input("d"));
    return f.cell(Ntype_op::Or, {f.slice(wide, 0, 42), f.slice(f.cell(Ntype_op::Or, {wide, f.input("a")}, 0), 0, 42)}, 42);
  });
  check("a condition", false,
        [](Fixture& f, const auto& shift) { return f.slice(f.cell(Ntype_op::Mux, {shift(f.input("d")), f.input("a"), f.input("d")}, 42), 0, 5); });
}

// a[i*8 + 5 +: 8] writes the top of one entry and the bottom of the next.
TEST(Array_writes, a_window_across_two_entries) {
  Fixture f(
      {
          {"a", 45},
          {"i",  3},
          {"d",  8}
  },
      45);
  f.connect(f.write(f.input("a"), f.plus({f.times(f.input("i"), 8, 6), f.number(5)}, 7), f.input("d"), 8));
  EXPECT_EQ(f.split().windows, 5U);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
}

// The array between two writes, read at a run-time index, and the second write under what was read.
TEST(Array_writes, a_read_between_writes) {
  Fixture f(
      {
          {"a", 35},
          {"i",  3},
          {"j",  3},
          {"d",  7}
  },
      35);
  const auto first = f.write(f.input("a"), f.times(f.input("i"), 7, 6), f.input("d"), 7);
  const auto at = f.times(f.input("j"), 7, 6);
  const auto entry = f.slice(f.cell(Ntype_op::SRA, {first, at}, 35), 0, 7);
  const auto second = f.write(first, f.plus({at, f.number(1)}, 6), f.slice(entry, 3, 2), 2);
  f.connect(f.mux(f.slice(entry, 0, 1), second, first));
  f.split();
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
  EXPECT_LE(f.gates(), 7);
  // An entry that the second write names is the one that was read.
  EXPECT_EQ(f.count(Ntype_op::SRA), 0);
}

// An entry is read, changed in one field and written back: its other fields stay the wires they were. The front ends read an entry with a
// shift or from a memory that holds the array.
TEST(Array_writes, an_entry_written_back) {
  for (const bool memory : {false, true}) {
    Fixture f(
        {
            {"a", 48},
            {"i",  3},
            {"j",  3},
            {"d",  3},
            {"e",  1}
    },
        48);
    const auto update = [&](const Pin& word, const std::string& index, int low, const Pin& data) {
      const auto position = f.times(f.input(index), 12, 7);
      const auto entry = memory ? f.memory_read(word, f.input(index), 12) : f.read(word, position, 12);
      return f.write(word, position, f.with(entry, low, data), 12);
    };
    f.connect(update(update(f.input("a"), "i", 5, f.input("d")), "j", 0, f.input("e")));
    EXPECT_EQ(f.split().windows, 8U);
    EXPECT_EQ(f.count(Ntype_op::SHL) + f.count(Ntype_op::SRA) + f.count(Ntype_op::Memory), 0);
    EXPECT_EQ(f.selected_bits(), 4 * (3 + 1));
  }
}

// A lookup reads the new array, and nothing of the old one stays for it.
TEST(Array_writes, a_read_after_two_writes) {
  Fixture f(
      {
          {"a", 32},
          {"i",  2},
          {"j",  2},
          {"d",  4},
          {"e",  4}
  },
      32, 2);
  const auto at = f.times(f.input("i"), 8, 5);
  const auto first = f.write(f.input("a"), f.times(f.input("j"), 8, 5), f.input("e"), 4);
  const auto second = f.write(first, f.plus({at, f.number(4)}, 6), f.input("d"), 4);
  f.connect(second, 0);
  f.connect(f.cell(Ntype_op::SRA, {second, at}, 8), 1);
  f.split(2);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
  EXPECT_EQ(f.count(Ntype_op::SRA), 1);
  EXPECT_EQ(f.selected_bits(), 4 * (4 + 4));
}

// Bits can lead back to themselves: from = next | d << i, next = write(from).
TEST(Array_writes, a_loop_of_cells) {
  Fixture f(
      {
          {"i", 2},
          {"j", 2},
          {"d", 3},
          {"e", 3}
  },
      32, 2);
  const auto from = gu::create_typed_node(*f.graph, Ntype_op::Or);
  gu::set_ubits(from.create_driver_pin(0), 32);
  const auto at = [&](const char* index) { return f.plus({f.times(f.input(index), 8, 5), f.number(2)}, 5); };
  const auto next = f.write(from.create_driver_pin(0), at("j"), f.input("e"), 3);
  for (const auto& pin : {next, f.cell(Ntype_op::SHL, {f.input("d"), at("i")}, 32)}) {
    pin.connect_sink(gu::setup_sink_by_name(from, "as"));
  }
  f.connect(next, 0);
  f.connect(f.slice(next, 6, 2), 1);
  EXPECT_NE(f.split(2).words, 0U);

  // A sign that is a copy of itself.
  Fixture g(
      {
          {"a", 32},
          {"i",  2}
  },
      32);
  const auto wide = gu::create_typed_node(*g.graph, Ntype_op::Sext);
  gu::set_sbits(wide.create_driver_pin(0), 8);
  const auto top = g.slice(wide.create_driver_pin(0), 4, 4);
  top.connect_sink(gu::setup_sink_by_name(wide, "a"));
  g.number(4).connect_sink(gu::setup_sink_by_name(wide, "b"));
  g.connect(g.write(g.input("a"), g.times(g.input("i"), 8, 5), top, 4));
  EXPECT_NE(g.split().words, 0U);
}

// Bits that no write names stay the wires they were.
TEST(Array_writes, other_bits_pass_through) {
  Fixture f(
      {
          {"a", 48},
          {"i",  2},
          {"d",  3}
  },
      16, 2);
  const auto next = f.write(f.input("a"), f.plus({f.times(f.input("i"), 12, 6), f.number(2)}, 6), f.input("d"), 3);
  f.connect(f.slice(next, 5, 9), 0);    // between two windows
  f.connect(f.slice(next, 12, 14), 1);  // with one of them
  f.split(2);
  const auto between = f.graph->get_output_pin("q0").get_driver_pin();
  EXPECT_EQ(gu::type_op_of(between.get_master_node()), Ntype_op::Get_mask);
  EXPECT_EQ(gu::get_driver_of_sink_name(between.get_master_node(), "a"), f.input("a"));
  EXPECT_EQ(f.count(Ntype_op::EQ), 1);
}

// Between two positions that share their index, the distance is a constant: the size of the window that a mask covers.
TEST(Array_writes, a_size_between_two_positions) {
  Fixture f(
      {
          {"a", 40},
          {"i",  2},
          {"d",  8}
  },
      40, 2);
  const auto sum = gu::create_typed_node(*f.graph, Ntype_op::Sum);  // before the cells that it reads
  gu::set_sbits(sum.create_driver_pin(0), 7);
  const auto at = f.times(f.input("i"), 8, 5), low = f.plus({f.number(2), at}, 6);
  const auto distance = [&](int64_t end) {
    const auto node = gu::create_typed_node(*f.graph, Ntype_op::Sum);
    f.plus({at, f.number(end)}, 6).connect_sink(gu::setup_sink_by_name(node, "as"));
    low.connect_sink(gu::setup_sink_by_name(node, "bs"));
    gu::set_sbits(node.create_driver_pin(0), 7);
    return node.create_driver_pin(0);
  };
  distance(10).connect_sink(gu::setup_sink_by_name(sum, "as"));
  f.number(1).connect_sink(gu::setup_sink_by_name(sum, "bs"));
  const auto shift = [&](const Pin& amount) { return f.cell(Ntype_op::SHL, {f.number(1), amount}, 40); };
  const auto one = shift(distance(10)), two = shift(sum.create_driver_pin(0));
  const auto other = shift(f.cell(Ntype_op::Sum, {distance(9), f.input("i")}, 4));
  f.connect(f.cell(Ntype_op::Or, {f.cell(Ntype_op::SHL, {f.input("d"), low}, 40), one, two, other}, 40));
  f.connect(f.input("a"), 1);
  EXPECT_TRUE(fold_window_sizes(*f.graph));
  const auto amount = [](const Pin& pin) { return gu::get_driver_of_sink_name(pin.get_master_node(), "b"); };
  EXPECT_EQ(gu::const_of(amount(one)).to_just_i64(), 8);
  EXPECT_EQ(gu::const_of(amount(two)).to_just_i64(), 7);
  EXPECT_FALSE(amount(other).is_const());
  EXPECT_FALSE(fold_window_sizes(*f.graph));
}

// Windows that overlap keep the shift.
TEST(Array_writes, overlapping_windows_stay) {
  Fixture f(
      {
          {"a", 48},
          {"i",  6},
          {"d",  8}
  },
      48);
  f.connect(f.write(f.input("a"), f.input("i"), f.input("d"), 8));
  const auto stats = f.split();
  EXPECT_EQ(stats.words, 0U);
  EXPECT_EQ(f.count(Ntype_op::SHL), 2);
}

// A write of one bit selects each bit on its own, next to a field as well.
TEST(Array_writes, single_bits) {
  Fixture f(
      {
          {"a", 40},
          {"i",  6},
          {"j",  3},
          {"d",  1},
          {"e",  7}
  },
      40, 3);
  const auto first = f.write(f.input("a"), f.input("i"), f.input("d"), 1);
  f.connect(first, 0);
  f.connect(f.write(first, f.times(f.input("j"), 8, 6), f.input("e"), 7), 1);
  f.connect(f.cell(Ntype_op::SHL, {f.number(1), f.input("i")}, 40), 2);
  EXPECT_EQ(f.split(3).writes, 5U);
  EXPECT_LE(f.gates(), 7);
  EXPECT_EQ(f.count(Ntype_op::SHL), 0);
}

// An arm that others read as well is not built twice.
TEST(Array_writes, a_shared_arm_keeps_its_cells) {
  Fixture f(
      {
          {"a", 40},
          {"i",  3},
          {"j",  3},
          {"c",  1},
          {"d",  8},
          {"e",  8}
  },
      40, 2);
  const auto both = f.write(f.write(f.input("a"), f.times(f.input("i"), 8, 6), f.input("d"), 8), f.times(f.input("j"), 8, 6), f.input("e"), 8);
  f.connect(both, 0);
  f.connect(f.mux(f.input("c"), both, f.input("a")), 1);
  f.split(2);
  EXPECT_EQ(f.selected_bits(), 3 * 40);
}

// Random programs of writes, reads and selects over arrays of any shape.
TEST(Array_writes, random_programs_keep_their_values) {
  std::vector<uint64_t> seeds(250);
  std::iota(seeds.begin(), seeds.end(), uint64_t{0});
  // Conditions that take more steps to decide than there are.
  seeds.insert(seeds.end(), {1470, 3792, 4714, 5983, 6856, 8044, 8481, 9707, 10076, 11330});
  size_t writes = 0;
  for (const auto seed : seeds) {
    SCOPED_TRACE(seed);
    std::mt19937_64 random(seed);
    const auto pick = [&](int n) { return static_cast<int>(random() % static_cast<uint64_t>(n)); };
    const int stride = 1 + pick(14), entries = 2 + pick(std::min(8, 58 / stride - 1)), bits = stride * entries + pick(3);
    Fixture f(
        {
            {"a", bits},
            {"b", bits},
            {"i", 3},
            {"j", 2},
            {"s", 4, true},
            {"w", 12},
            {"c", 4},
            {"d", 16}
    },
        bits, 2);
    std::vector<Pin> words{f.input("a"), f.input("b")}, flags;
    for (int k = 0; k < 4; ++k) {
      flags.push_back(f.slice(f.input("c"), k, 1));
    }
    const auto word = [&] { return words[words.size() - 1 - static_cast<size_t>(pick(std::min(4, static_cast<int>(words.size()))))]; };
    // Conditions of all sorts, each built from earlier ones.
    const auto flag = [&] {
      const auto one = flags[static_cast<size_t>(pick(static_cast<int>(flags.size())))], two = flags[static_cast<size_t>(pick(static_cast<int>(flags.size())))];
      switch (pick(7)) {
        case 0:
        case 1 : flags.push_back(f.cell(Ntype_op::And, {one, two}, 1)); break;
        case 2 :
        case 3 : flags.push_back(f.cell(Ntype_op::Or, {one, two}, 1)); break;
        case 4 : flags.push_back(f.cell(Ntype_op::EQ, {one, f.number(0)}, 1)); break;
        case 5 : flags.push_back(f.cell(Ntype_op::EQ, {f.input(pick(2) == 0 ? "i" : "j"), f.number(pick(4))}, 1)); break;
        default: return one;
      }
      return flags.back();
    };
    for (int k = pick(20); k > 0; --k) {
      (void)flag();
    }
    // An input, a cell of its own, or what an array holds.
    const auto index = [&](const char* name) {
      const auto pin = f.input(name);
      const int kind = pick(4), size = gu::bits_of(pin);
      const auto from = word();
      return kind == 0   ? f.cell(Ntype_op::Xor, {pin, f.number(1 + pick(3))}, size)
             : kind == 1 ? f.slice(f.read(from, f.times(f.input("j"), stride, 6), std::min(size, bits)), 0, size)
                         : pin;
    };
    const auto position = [&] {
      const int offset = pick(stride);
      const auto i = index("i"), j = index("j");
      switch (pick(6)) {
        case 0 : return f.plus({f.times(i, stride, 7), f.number(offset)}, 8);
        case 1 : return f.plus({f.times(i, stride, 7), f.times(j, 1 + pick(stride), 6)}, 8);
        case 2 : return f.cell(Ntype_op::Sum, {f.cell(Ntype_op::Mult, {f.input("s"), f.number(stride)}, 8, true), f.number(offset)}, 9, true);
        case 3 : return f.times(f.input("w"), stride, 16);
        case 4 : return f.plus({f.cell(Ntype_op::SHL, {j, f.number(pick(5))}, 7), f.number(offset)}, 8);
        default: return f.times(i, stride, 7);
      }
    };
    for (int step = 0; step < 12; ++step) {
      switch (pick(9)) {
        case 0:
        case 1:
        case 2: {
          const int size = 1 + pick(stride);
          const auto from = words[static_cast<size_t>(pick(static_cast<int>(words.size())))], base = word(), at = position();
          const auto data = pick(3) == 0 ? f.slice(from, pick(bits - size + 1), size) : f.slice(f.input("d"), pick(3), size);
          const int reach = (seed + static_cast<uint64_t>(step)) % 3 == 0 ? 62 : 0;  // of the shifts, past the word
          words.push_back(f.write(base, at, data, size, reach));
          break;
        }
        case 3: {
          const auto when = flag(), one = word(), two = word();
          words.push_back(f.mux(when, one, two));
          break;
        }
        case 4: {  // the first condition that holds selects
          std::vector<Pin> inputs;
          auto none = f.number(1);
          for (int k = 0; k < 2 + pick(2); ++k) {
            const auto when = flag();
            inputs.push_back(none.is_const() ? when : f.cell(Ntype_op::And, {none, when}, 1));
            inputs.push_back(word());
            const auto otherwise = f.cell(Ntype_op::EQ, {when, f.number(0)}, 1);
            none = none.is_const() ? otherwise : f.cell(Ntype_op::And, {none, otherwise}, 1);
          }
          if (pick(3) != 0) {
            inputs.push_back(word());
          }
          words.push_back(f.cell(Ntype_op::Hotmux, inputs, bits));
          gu::set_proven(words.back().get_master_node(), gu::kFormalOnehot);
          break;
        }
        case 5: words.push_back(f.cell(Ntype_op::Mux, {f.input("j"), word(), word(), word(), word()}, bits)); break;
        case 6: {  // wiring
          const int low = 1 + pick(bits - 1);
          const auto one = word(), two = word();
          switch (pick(4)) {
            case 0: {
              const std::vector<Pin> lanes{f.slice(one, low, bits - low), f.number(bits - low), f.slice(two, 0, low), f.number(low)};
              words.push_back(f.cell(Ntype_op::Concat, lanes, bits));
              break;
            }
            case 1 : words.push_back(f.cell(Ntype_op::SHL, {one, f.number(low)}, bits)); break;
            case 2 : words.push_back(f.cell(Ntype_op::Xor, {one, two}, bits)); break;
            default: words.push_back(f.cell(Ntype_op::Not, {one}, bits)); break;
          }
          break;
        }
        case 7: {
          const auto from = word(), at = position();
          flags.push_back(f.slice(f.read(from, at, stride), pick(stride), 1));
          break;
        }
        default: {  // an entry is read, changed in a field and written back
          const auto from = word();
          const auto number = index(pick(2) == 0 ? "i" : "j"), at = f.times(number, stride, 7);
          const auto entry = bits % stride == 0 && pick(2) == 0 ? f.memory_read(from, number, stride) : f.read(from, at, stride);
          const int low = pick(stride);
          const auto changed = f.with(entry, low, f.slice(f.input("d"), 0, 1 + pick(stride - low)));
          const auto base = pick(4) == 0 ? word() : from, to = pick(4) == 0 ? position() : at;
          words.push_back(f.write(base, to, changed, stride));
          flags.push_back(f.slice(entry, pick(stride), 1));
        }
      }
    }
    f.connect(words.back(), 0);
    f.connect(word(), 1);
    writes += f.split(2, 100, seed).writes;
  }
  EXPECT_GT(writes, 500U);
}

// ---- the position of a write --------------------------------------------------------

TEST(Affine_sum, reads_terms_and_bias) {
  Fixture f(
      {
          {"i", 3},
          {"j", 2},
          {"s", 4, true}
  },
      8);
  const auto i = f.input("i"), j = f.input("j"), s = f.input("s");
  const auto terms = [](const std::optional<Affine_sum>& sum) {
    std::vector<std::pair<Pin, int64_t>> list;
    for (const auto& term : sum->terms) {
      list.emplace_back(term.index, term.scale);
    }
    return list;
  };
  using Terms = std::vector<std::pair<Pin, int64_t>>;
  // (i*5 + j)*4 + 3
  const auto nested = affine_sum(f.plus({f.cell(Ntype_op::SHL, {f.plus({f.times(i, 5, 6), j}, 6), f.number(2)}, 8), f.number(3)}, 9));
  EXPECT_EQ(terms(nested), (Terms{
                               {i, 20},
                               {j,  4}
  }));
  EXPECT_EQ(nested->bias, 3);
  // {i, j} * 3
  EXPECT_EQ(terms(affine_sum(f.times(f.cell(Ntype_op::Concat,
                                            {
                                                i, f.number(3), j, f.number(2)
  },
                                            5),
                                     3, 7))),
            (Terms{{i, 12}, {j, 3}}));
  // 4 - s
  const auto node = gu::create_typed_node(*f.graph, Ntype_op::Sum);
  f.number(4).connect_sink(gu::setup_sink_by_name(node, "as"));
  s.connect_sink(gu::setup_sink_by_name(node, "bs"));
  gu::set_sbits(node.create_driver_pin(0), 6);
  const auto down = affine_sum(node.create_driver_pin(0));
  EXPECT_EQ(terms(down), (Terms{
                             {s, -1}
  }));
  EXPECT_EQ(down->bias, 4);
  // The distance between two such positions.
  const auto apart = gu::create_typed_node(*f.graph, Ntype_op::Sum);
  f.plus({f.times(i, 5, 6), f.number(9)}, 6).connect_sink(gu::setup_sink_by_name(apart, "as"));
  f.times(i, 5, 6).connect_sink(gu::setup_sink_by_name(apart, "bs"));
  gu::set_sbits(apart.create_driver_pin(0), 7);
  const auto size = affine_sum(apart.create_driver_pin(0));
  EXPECT_TRUE(size && size->terms.empty());
  EXPECT_EQ(size->bias, 9);
  // A product that loses its top bits is an index of its own.
  const auto cut = f.times(i, 5, 4);
  EXPECT_EQ(terms(affine_sum(f.plus(
                {
                    cut, f.number(1)
  },
                5))),
            (Terms{{cut, 1}}));
  EXPECT_FALSE(affine_sum(f.number(7)));
}

TEST(Affine_sum, lists_the_indexes_below_a_limit) {
  Fixture f(
      {
          {"i", 3},
          {"s", 4, true},
          {"w", 40}
  },
      8);
  const auto points = [](const Pin& amount, int64_t limit, size_t most = 100) {
    std::vector<std::pair<int64_t, int64_t>> list;
    if (const auto found = affine_points(amount, *affine_sum(amount), limit, most)) {
      for (const auto& point : *found) {
        list.emplace_back(point.amount, point.indexes[0]);
      }
    }
    return list;
  };
  using Points = std::vector<std::pair<int64_t, int64_t>>;
  EXPECT_EQ(points(f.plus(
                       {
                           f.times(f.input("i"), 7, 6), f.number(2)
  },
                       6),
                   20),
            (Points{{2, 0}, {9, 1}, {16, 2}}));
  EXPECT_EQ(points(f.times(f.input("w"), 7, 43), 20), (Points{
                                                          { 0, 0},
                                                          { 7, 1},
                                                          {14, 2}
  }));
  // A negative amount shifts by a large number.
  const auto position = f.cell(Ntype_op::Sum, {f.cell(Ntype_op::Mult, {f.input("s"), f.number(7)}, 7, true), f.number(9)}, 8, true);
  EXPECT_EQ(points(position, 20), (Points{
                                      { 2, -1},
                                      { 9,  0},
                                      {16,  1}
  }));
  EXPECT_EQ(points(position, 200), Points{});  // which 8 bits do not tell from a small one
  EXPECT_EQ(points(f.input("w"), 200), Points{});
  // A sum without an index is one position, inside of the limit or not.
  const Affine_sum sum{.terms = {}, .bias = 25};
  EXPECT_EQ(affine_points(f.input("w"), sum, 26, 100)->size(), 1U);
  EXPECT_TRUE(affine_points(f.input("w"), sum, 25, 100)->empty());
}

}  // namespace
}  // namespace livehd::synth
