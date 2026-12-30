// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// The state sweep against simulation: random machines of registers and memories have the same outputs before and after.
#include <algorithm>
#include <cstdint>
#include <format>
#include <map>
#include <memory>
#include <random>
#include <string_view>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "node_util.hpp"
#include "random_graphs_test.hpp"
#include "sweep.hpp"

namespace {
namespace gu = livehd::graph_util;
using livehd::random_graphs::cut;
using livehd::random_graphs::Values;

constexpr hhds::Port_id kClock = 1, kReset = 2, kData = 3, kSelect = 4, kOut = 5;
constexpr int kDataBits = 8, kSelectBits = 6, kOuts = 3;

hhds::Port_id memory_pin(int port, std::string_view field) {
  return static_cast<hhds::Port_id>(port) * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, field);
}

int64_t field_of(int64_t v, int lo, int bits) { return (v >> lo) & ((int64_t{1} << bits) - 1); }

// What a register or a memory powers on with, where the sweep may still choose: bit i (of every word) is fixed[i], if that is
// not negative.
int64_t with_choice(int64_t v, const std::map<int, int8_t>& fixed) {
  for (const auto& [bit, value] : fixed) {
    v = value == 1 ? v | (int64_t{1} << bit) : v & ~(int64_t{1} << bit);
  }
  return v;
}

struct Memory_shape {
  int bits, size, lanes, writes, reads;
  bool sync, read_all;
  int64_t forward;
};

// A random design. The same seed makes the same one again.
class Design {
public:
  Design(uint32_t seed, hhds::GraphLibrary& library) : random_(seed) {
    auto io = library.create_io("top");
    const auto input = [&](const char* name, hhds::Port_id pid, int bits) {
      io->add_input(name, pid);
      io->set_bits(name, static_cast<uint32_t>(bits));
      io->set_unsign(name, true);
    };
    input("clk", kClock, 1);
    input("rst", kReset, 1);
    input("d", kData, kDataBits);
    input("s", kSelect, kSelectBits);
    for (int i = 0; i < kOuts; ++i) {
      const auto name = std::format("o{}", i);
      io->add_output(name, kOut + static_cast<hhds::Port_id>(i));
      io->set_bits(name, 10);
      io->set_unsign(name, true);
    }
    graph = io->create_graph();
    for (const auto& [name, bits] : {
             std::pair{"clk",           1},
             {"rst",           1},
             {  "d",   kDataBits},
             {  "s", kSelectBits}
    }) {
      gu::set_ubits(graph->get_input_pin(name), bits);
    }
    sources_ = {graph->get_input_pin("d"), graph->get_input_pin("s")};
    for (int i = between(0, 3); i > 0; --i) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Flop);
      const auto q = node.create_driver_pin(0);
      gu::set_bits(q, between(1, 5));
      chance(25) ? gu::set_sign(q) : gu::set_unsign(q);
      registers.push_back(node);
      sources_.push_back(q);
    }
    const auto known_first = sources_.size();  // what no memory output is part of
    for (int i = between(1, 2); i > 0; --i) {
      memory();
    }
    const auto all = sources_;
    for (size_t i = 0; i < memories.size(); ++i) {
      // Data that a read port forwards cannot depend on what it reads.
      sources_.assign(all.begin(), shapes[i].forward != 0 ? all.begin() + static_cast<std::ptrdiff_t>(known_first) : all.end());
      drive_memory(memories[i], shapes[i]);
    }
    sources_ = all;
    for (auto& node : registers) {
      drive_register(node);
    }
    for (int i = 0; i < kOuts; ++i) {
      word(10, 25).connect_sink(graph->get_output_pin(std::format("o{}", i)));
    }
  }

  std::shared_ptr<hhds::Graph> graph;
  std::vector<hhds::Node_class> registers, memories;
  std::vector<Memory_shape> shapes;

private:
  int between(int a, int b) { return std::uniform_int_distribution<int>(a, b)(random_); }
  bool chance(int percent) { return between(1, 100) <= percent; }
  hhds::Pin_class constant(int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); }
  hhds::Pin_class made(hhds::Node_class node, int bits) {
    const auto pin = node.create_driver_pin(0);
    gu::set_ubits(pin, bits);
    return pin;
  }

  // `bits` bits: constants, bits of an input or a state, or a cell over such values.
  hhds::Pin_class piece(int bits, int constants) {
    if (chance(constants)) {
      return constant(chance(70) ? (chance(60) ? 0 : (1 << bits) - 1) : between(0, (1 << bits) - 1));
    }
    if (chance(25)) {
      static constexpr Ntype_op kOps[] = {Ntype_op::And, Ntype_op::Or, Ntype_op::Xor, Ntype_op::Mux};
      const auto op = kOps[between(0, 3)];
      auto node = gu::create_typed_node(*graph, op);
      if (op == Ntype_op::Mux) {
        piece(1, 20).connect_sink(gu::setup_sink_pid(node, 0));
        piece(bits, constants).connect_sink(gu::setup_sink_pid(node, 1));
        piece(bits, constants).connect_sink(gu::setup_sink_pid(node, 2));
      } else {
        piece(bits, constants).connect_sink(gu::setup_sink_by_name(node, "as"));
        piece(bits, constants).connect_sink(gu::setup_sink_by_name(node, "as"));
      }
      return made(node, bits);
    }
    const auto& from = sources_[static_cast<size_t>(between(0, static_cast<int>(sources_.size()) - 1))];
    const int lo = between(0, std::max(0, gu::bits_of(from) - bits));
    return made(gu::create_get_mask(*graph, from, lo, lo + bits), bits);
  }

  // Lanes of pieces.
  hhds::Pin_class word(int bits, int constants) {
    std::vector<int> lanes;
    for (int left = bits; left > 0; left -= lanes.back()) {
      lanes.push_back(between(1, std::min(left, 4)));
    }
    if (lanes.size() == 1) {
      return piece(bits, constants);
    }
    auto node = gu::create_typed_node(*graph, Ntype_op::Concat);
    for (size_t i = 0; i < lanes.size(); ++i) {
      piece(lanes[i], constants).connect_sink(node.create_sink_pin(static_cast<hhds::Port_id>(2 * i)));
      constant(lanes[i]).connect_sink(node.create_sink_pin(static_cast<hhds::Port_id>(2 * i + 1)));
    }
    return made(node, bits);
  }

  void drive_register(hhds::Node_class& node) {
    const int bits = gu::bits_of(node.get_driver_pin(0));
    word(bits, 45).connect_sink(gu::setup_sink_by_name(node, "din"));
    graph->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(node, "clock_pin"));
    if (chance(40)) {
      piece(1, 30).connect_sink(gu::setup_sink_by_name(node, "enable"));
    }
    if (chance(50)) {
      graph->get_input_pin("rst").connect_sink(gu::setup_sink_by_name(node, "reset_pin"));
      constant(chance(50) ? 0 : between(0, (1 << bits) - 1)).connect_sink(gu::setup_sink_by_name(node, "initial"));
    }
  }

  void memory() {
    Memory_shape m;
    m.lanes = between(1, 3);
    m.bits = m.lanes * between(1, m.lanes == 1 ? 6 : 2);
    m.size = 1 << between(0, 2);
    m.writes = between(0, 2);
    m.reads = between(1, 2);
    m.sync = chance(40);
    m.read_all = chance(25);
    m.forward = chance(50) ? 0 : between(0, (1 << (m.reads * m.writes)) - 1);
    auto node = gu::create_typed_node(*graph, Ntype_op::Memory);
    for (int r = 0; r < m.reads; ++r) {
      const auto out = node.create_driver_pin(static_cast<hhds::Port_id>(m.writes + r));
      gu::set_bits(out, m.bits);
      chance(20) ? gu::set_sign(out) : gu::set_unsign(out);
      sources_.push_back(out);
    }
    if (m.read_all) {
      const auto out = node.create_driver_pin(Ntype::Memory_readall_pid);
      gu::set_ubits(out, m.bits * m.size);
      sources_.push_back(out);
    }
    memories.push_back(node);
    shapes.push_back(m);
  }

  void drive_memory(hhds::Node_class& node, const Memory_shape& m) {
    const auto connect
        = [&](int port, std::string_view field, const hhds::Pin_class& value) { value.connect_sink(node.create_sink_pin(memory_pin(port, field))); };
    connect(0, "bits", constant(m.bits));
    connect(0, "size", constant(m.size));
    connect(0, "type", constant(m.sync ? Ntype::Memory_type_sync : Ntype::Memory_type_async));
    connect(0, "wensize", constant(m.lanes));
    connect(0, "fwd", constant(m.forward));
    connect(0, "clock_pin", graph->get_input_pin("clk"));
    for (int port = 0; port < m.writes + m.reads; ++port) {
      const bool write = port < m.writes;
      connect(port, "rdport", constant(write ? Ntype::Memory_rdport_write : m.sync ? Ntype::Memory_rdport_sync : Ntype::Memory_rdport_async));
      const int address = m.size == 4 ? 2 : 1;
      const int lo = between(0, kSelectBits - address);
      connect(port, "addr", m.size == 1 ? constant(0) : made(gu::create_get_mask(*graph, graph->get_input_pin("s"), lo, lo + address), address));
      if (write) {
        connect(port, "din", word(m.bits, 50));
        if (chance(80)) {
          connect(port, "enable", word(m.lanes, 40));
        }
      } else if (m.sync && chance(50)) {
        connect(port, "enable", piece(1, 10));
      }
    }
    if (chance(35)) {
      // Contents that agree in some columns.
      const int64_t common = between(0, (1 << m.bits) - 1), loose = chance(50) ? 0 : between(0, (1 << m.bits) - 1);
      int64_t contents = 0;
      for (int i = 0; i < m.size; ++i) {
        contents |= ((common & ~loose) | (between(0, (1 << m.bits) - 1) & loose)) << (i * m.bits);
      }
      connect(0, "initial", constant(contents));
    }
    if (chance(25)) {
      connect(0, "reset", graph->get_input_pin("rst"));
    }
  }

  std::mt19937 random_;
  std::vector<hhds::Pin_class> sources_;
};

struct Register_state {
  hhds::Node_class node;
  int64_t q;
};
struct Memory_state {
  hhds::Node_class node;
  Memory_shape shape;
  std::vector<int64_t> words, read;  // `read`: what the registered read ports hold
};

// The outputs of one cycle, and the state after it.
class Machine {
public:
  Machine(std::shared_ptr<hhds::Graph> graph, std::vector<Register_state> registers, std::vector<Memory_state> memories)
      : graph_(std::move(graph)), registers_(std::move(registers)), memories_(std::move(memories)) {}

  std::vector<int64_t> step(const std::map<hhds::Port_id, int64_t>& inputs) {
    Values v(inputs);
    for (const auto& r : registers_) {
      v.set(r.node.get_driver_pin(0), r.q);
    }
    for (const auto& m : memories_) {
      for (int r = 0; r < m.shape.reads; ++r) {
        if (const auto out = m.node.get_driver_pin(static_cast<hhds::Port_id>(m.shape.writes + r)); !out.is_invalid()) {
          v.set(out, m.shape.sync ? m.read[static_cast<size_t>(r)] : read(v, m, r));
        }
      }
      if (const auto out = m.shape.read_all ? m.node.get_driver_pin(Ntype::Memory_readall_pid) : hhds::Pin_class{}; !out.is_invalid()) {
        int64_t all = 0;
        for (size_t i = 0; i < m.words.size(); ++i) {
          all |= m.words[i] << (i * static_cast<size_t>(m.shape.bits));
        }
        v.set(out, all);
      }
    }
    std::vector<int64_t> outputs;
    for (int i = 0; i < kOuts; ++i) {
      outputs.push_back(v.of(graph_->get_output_pin(std::format("o{}", i)).get_driver_pin()));
    }
    const bool reset = inputs.at(kReset) != 0;
    auto registers = registers_;
    for (auto& r : registers) {
      const auto at = [&](std::string_view name) { return gu::get_driver_of_sink_name(r.node, name); };
      if (reset && !at("reset_pin").is_invalid()) {
        r.q = v.of(at("initial"));
      } else if (at("enable").is_invalid() || v.of(at("enable")) != 0) {
        r.q = v.of(at("din"));
      }
    }
    auto memories = memories_;
    for (auto& m : memories) {
      for (int r = 0; m.shape.sync && r < m.shape.reads; ++r) {
        if (const auto en = pin(m, m.shape.writes + r, "enable"); en.is_invalid() || v.of(en) != 0) {
          m.read[static_cast<size_t>(r)] = read(v, m, r);
        }
      }
      for (int w = 0; w < m.shape.writes; ++w) {
        auto& word = m.words[static_cast<size_t>(v.of(pin(m, w, "addr")))];
        word = written(v, m, w, word);
      }
      if (reset && !pin(m, 0, "reset").is_invalid()) {
        const auto initial = pin(m, 0, "initial");
        for (int i = 0; i < m.shape.size; ++i) {
          m.words[static_cast<size_t>(i)] = initial.is_invalid() ? 0 : field_of(v.of(initial), i * m.shape.bits, m.shape.bits);
        }
      }
    }
    registers_ = std::move(registers);
    memories_ = std::move(memories);
    return outputs;
  }

private:
  static hhds::Pin_class pin(const Memory_state& m, int port, std::string_view field) {
    const auto sink = m.node.get_sink_pin(memory_pin(port, field));
    return sink.is_invalid() ? hhds::Pin_class{} : sink.get_driver_pin();
  }

  // `word` after write port w: the lanes that it enables.
  static int64_t written(Values& v, const Memory_state& m, int w, int64_t word) {
    const auto en = pin(m, w, "enable");
    const int lane = m.shape.bits / m.shape.lanes;
    for (int i = 0; i < m.shape.lanes; ++i) {
      if (en.is_invalid() || field_of(v.of(en), i, 1) != 0) {
        const int64_t mask = ((int64_t{1} << lane) - 1) << (i * lane);
        word = (word & ~mask) | (v.of(pin(m, w, "din")) & mask);
      }
    }
    return word;
  }

  // The word at the address of read port r, with the writes of this cycle that the port sees.
  static int64_t read(Values& v, const Memory_state& m, int r) {
    const auto address = v.of(pin(m, m.shape.writes + r, "addr"));
    auto word = m.words[static_cast<size_t>(address)];
    for (int w = 0; w < m.shape.writes; ++w) {
      if (field_of(m.shape.forward, r * m.shape.writes + w, 1) != 0 && v.of(pin(m, w, "addr")) == address) {
        word = written(v, m, w, word);
      }
    }
    return word;
  }

  std::shared_ptr<hhds::Graph> graph_;
  std::vector<Register_state> registers_;
  std::vector<Memory_state> memories_;
};

TEST(StateSweep, RandomRegistersAndMemoriesKeepTheirOutputs) {
  size_t columns = 0, ones = 0, register_bits = 0, dead = 0;
  for (uint32_t seed = 1; seed <= 1500 && !HasFailure(); ++seed) {
    hhds::GraphLibrary library, same;
    const Design source(seed, library), swept(seed, same);

    // Which bits the sweep cut, by register or memory of the design, and where the narrower registers come from.
    std::map<int, std::map<int, int8_t>> of_register, of_memory;
    std::vector<std::pair<hhds::Node_class, std::pair<int, int>>> origin;  // register -> (register of the design, its bit 0 there)
    for (size_t i = 0; i < swept.registers.size(); ++i) {
      origin.push_back({
          swept.registers[i], {static_cast<int>(i), 0}
      });
    }
    const auto from = [&](const hhds::Node_class& node) { return std::ranges::find_if(origin, [&](const auto& o) { return o.first == node; })->second; };
    livehd::sweep::State_options options{.fold_memories = true};
    options.on_fold = [&](const hhds::Node_class& node, int bit, int8_t value) {
      if (const auto m = std::ranges::find(swept.memories, node); m != swept.memories.end()) {
        ones += value == 1 ? 1 : 0;
        of_memory[static_cast<int>(m - swept.memories.begin())].emplace(bit, value);
      } else if (const auto [index, lo] = from(node); value < 2) {
        of_register[index].emplace(lo + bit, value);
      }
    };
    options.on_run = [&](const hhds::Node_class& node, int lo, int, const hhds::Node_class& run) {
      const auto [index, base] = from(node);
      origin.push_back({
          run, {index, base + lo}
      });
    };
    int rounds = 0;
    for (;; ++rounds) {
      ASSERT_LT(rounds, 10) << "seed " << seed << " does not settle";
      const auto stats = livehd::sweep::sweep_state(*swept.graph, options);
      if (!stats.changed()) {
        break;
      }
      columns += stats.const_columns;
      register_bits += stats.const_bits;
      dead += stats.dead_memories;
    }

    std::mt19937 random(seed);
    const auto any = [&](int bits) { return std::uniform_int_distribution<int64_t>(0, (int64_t{1} << bits) - 1)(random); };
    for (int run = 0; run < 4 && !HasFailure(); ++run) {
      std::vector<Register_state> registers, narrowed;
      std::vector<Memory_state> memories, left;
      std::vector<int64_t> start;
      for (size_t i = 0; i < source.registers.size(); ++i) {
        const auto& node = source.registers[i];
        const auto initial = gu::get_driver_of_sink_name(node, "initial");
        const int bits = gu::bits_of(node.get_driver_pin(0));
        start.push_back(initial.is_invalid() ? with_choice(any(bits), of_register[static_cast<int>(i)]) : gu::const_of(initial).to_just_i64());
        registers.push_back({node, start.back()});
      }
      for (size_t i = 0; i < source.memories.size(); ++i) {
        const auto& shape = source.shapes[i];
        const auto& chosen = of_memory[static_cast<int>(i)];
        Memory_state m{source.memories[i], shape, {}, {}};
        const auto initial = m.node.get_sink_pin(memory_pin(0, "initial"));
        const bool given = !initial.is_invalid(), cleared = !m.node.get_sink_pin(memory_pin(0, "reset")).is_invalid();
        for (int w = 0; w < shape.size; ++w) {
          m.words.push_back(given     ? field_of(gu::const_of(initial.get_driver_pin()).to_just_i64(), w * shape.bits, shape.bits)
                            : cleared ? 0
                                      : with_choice(any(shape.bits), chosen));
        }
        for (int r = 0; r < shape.reads; ++r) {
          m.read.push_back(with_choice(any(shape.bits), chosen));
        }
        memories.push_back(m);
      }
      for (auto node : swept.graph->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Flop) {
          const auto [index, lo] = from(node);
          narrowed.push_back({node, field_of(start[static_cast<size_t>(index)], lo, gu::bits_of(node.get_driver_pin(0)))});
        } else if (gu::type_op_of(node) == Ntype_op::Memory) {
          auto m = memories[static_cast<size_t>(std::ranges::find(swept.memories, node) - swept.memories.begin())];
          m.node = node;
          left.push_back(m);
        }
      }
      Machine before(source.graph, registers, memories), after(swept.graph, narrowed, left);
      for (int cycle = 0; cycle < 24; ++cycle) {
        const std::map<hhds::Port_id, int64_t> inputs{
            { kClock,                   0},
            { kReset, any(3) == 0 ? 1 : 0},
            {  kData,      any(kDataBits)},
            {kSelect,    any(kSelectBits)}
        };
        ASSERT_EQ(before.step(inputs), after.step(inputs)) << "seed " << seed << " run " << run << " cycle " << cycle;
      }
    }
  }
  EXPECT_GT(columns, 1000U);
  EXPECT_GT(ones, 200U);
  EXPECT_GT(register_bits, 1000U);
  EXPECT_GT(dead, 200U);
}

}  // namespace
