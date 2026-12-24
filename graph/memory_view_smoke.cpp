// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include <variant>

#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "memory_view.hpp"

namespace gu = livehd::graph_util;

TEST(MemoryView, PortBudgetText) {
  using Budget = gu::Memory_port_budget;
  EXPECT_EQ(Budget::parse("1rw"), (Budget{.read_write = 1}));
  EXPECT_EQ(Budget::parse("2r1w"), (Budget{.read = 2, .write = 1}));
  EXPECT_EQ(Budget::parse("1w12r"), (Budget{.read = 12, .write = 1}));
  EXPECT_EQ(Budget::parse("1w12r")->text(), "12r1w");
  for (const auto* bad : {"", "rw", "1", "0r", "1r1r", "1x", "1r ", "-1r", "1R", "1rww"}) {
    EXPECT_EQ(Budget::parse(bad), std::nullopt) << bad;
  }
}

TEST(MemoryView, SpecAndSourcesRoundTrip) {
  gu::Memory_spec spec;
  EXPECT_TRUE(spec.empty());
  EXPECT_EQ(spec.text(), "");
  spec.ports = gu::Memory_port_budget{.read = 1, .write = 1};
  spec.lat = 2;
  const auto back = gu::Memory_spec::parse(spec.text());
  EXPECT_EQ(back.ports, spec.ports);
  EXPECT_EQ(back.lat, 2);
  EXPECT_FALSE(back.wensize.has_value());
  EXPECT_FALSE(back.checked);
  spec.split_lanes = {
      {"dir/a:b.prp", 12, 5},
      {      "c.prp",  3, 0}
  };
  spec.checked = true;
  const auto full = gu::Memory_spec::parse(spec.text());
  EXPECT_EQ(full.split_lanes, spec.split_lanes);
  EXPECT_TRUE(full.checked);

  gu::Memory_port_sources sources;
  sources.add(1, {"dir/a b.prp", 7, 3});
  sources.add(1, {"dir/a b.prp", 7, 3});  // one access is listed once
  sources.add(4, {"c.prp", 9, 0});
  auto read = gu::Memory_port_sources::parse(sources.text());
  EXPECT_EQ(read.text(), sources.text());
  ASSERT_EQ(read.of(1).size(), 1u);
  EXPECT_EQ(read.of(1)[0].file, "dir/a b.prp");
  EXPECT_EQ(read.of(1)[0].line, 7u);
  EXPECT_TRUE(read.of(0).empty());
  read.merge(1, sources, 4);
  EXPECT_EQ(read.of(1).size(), 2u);
  sources.add(gu::Memory_port_sources::whole_store_block, {"c.prp", 11, 1});
  read.merge_whole(sources);
  EXPECT_EQ(read.of(gu::Memory_port_sources::whole_store_block).size(), 1u);
}

// Blocks 0 (write), 2 (read, no `rdport`), 3 (synchronous read); block 1 is only a clock.
TEST(MemoryView, PortsInBlockOrder) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_view");
  auto io = lib.create_io("top");
  auto graph = io->create_graph();
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const auto drive = [&](int block, std::string_view name, int64_t value) {
    const auto pid = static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, name));
    gu::create_const(*graph, *Dlop::create_integer(value)).connect_sink(mem.create_sink_pin(pid));
  };
  drive(0, "bits", 8);
  drive(0, "size", 16);
  drive(0, "wensize", 2);
  drive(0, "type", Ntype::Memory_type_mixed);
  drive(0, "addr", 1);
  drive(0, "din", 2);
  drive(0, "enable", 3);
  drive(0, "rdport", Ntype::Memory_rdport_write);
  drive(1, "clock_pin", 1);
  drive(2, "addr", 4);
  drive(3, "addr", 5);
  drive(3, "rdport", Ntype::Memory_rdport_sync);
  mem.attr(livehd::attrs::memory_spec).set(std::string{"ports=2r1w;"});

  const auto view = gu::memory_view(mem);
  EXPECT_EQ(view.bits, 8);
  EXPECT_EQ(view.size, 16);
  EXPECT_EQ(view.wensize, 2);
  EXPECT_FALSE(view.is_array());
  EXPECT_FALSE(view.read_all);
  ASSERT_EQ(view.writes.size(), 1u);
  EXPECT_EQ(view.writes[0].block, 0);
  EXPECT_FALSE(view.writes[0].clock.is_invalid()) << "the one clock serves every block";
  ASSERT_EQ(view.reads.size(), 2u);
  EXPECT_EQ(view.reads[0].block, 2);
  EXPECT_FALSE(view.reads[0].sync);
  EXPECT_EQ(view.reads[1].block, 3);
  EXPECT_EQ(view.reads[1].ordinal, 1);
  EXPECT_TRUE(view.reads[1].sync);
  EXPECT_EQ(view.spec.ports, (gu::Memory_port_budget{.read = 2, .write = 1}));
}

// `rst || x` on constant writes: a reset only when it clears every entry.
TEST(MemoryView, ResetSharedWithAnotherEvent) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_view");
  for (const int64_t entries : {2, 3}) {
    auto io = lib.create_io("shared_reset" + std::to_string(entries));
    io->add_input("rst", 1);
    io->set_bits("rst", 1);
    io->add_input("x", 2);
    io->set_bits("x", 1);
    auto graph = io->create_graph();
    auto rst = graph->get_input_pin("rst");
    auto either = gu::create_typed_node(*graph, Ntype_op::Or);
    rst.connect_sink(gu::setup_sink_pid(either, 0));
    graph->get_input_pin("x").connect_sink(gu::setup_sink_pid(either, 0));
    auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    const auto pin = [&](int block, std::string_view name) {
      return mem.create_sink_pin(static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, name)));
    };
    const auto num
        = [&](int block, std::string_view name, int64_t value) { gu::create_const(*graph, *Dlop::create_integer(value)).connect_sink(pin(block, name)); };
    num(0, "bits", 8);
    num(0, "size", entries);
    for (const int block : {0, 1}) {
      num(block, "addr", block);
      num(block, "din", 0);
      either.create_driver_pin(0).connect_sink(pin(block, "enable"));
    }
    const auto counts = gu::memory_port_counts(gu::memory_view(mem), [&](const hhds::Pin_class& net) { return net == rst; });
    EXPECT_EQ(counts.reset_writes, entries == 2 ? 2u : 0u);
    EXPECT_EQ(counts.writes, entries == 2 ? 0u : 2u);
    EXPECT_EQ(counts.reset, entries == 2);
  }
}

// The enable of a memory with write lanes has a bit per lane.
TEST(MemoryView, ResetOverWriteLanes) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_view");
  auto io = lib.create_io("lane_reset");
  io->add_input("rst", 1);
  io->set_bits("rst", 1);
  io->add_input("x", 2);
  io->set_bits("x", 1);
  auto graph = io->create_graph();
  const auto rst = graph->get_input_pin("rst");
  const auto x = graph->get_input_pin("x");
  const auto is_reset = [&](const hhds::Pin_class& net) { return net == rst; };
  // What the terms of one operation are.
  const auto cell = [&](Ntype_op op, const std::vector<std::pair<hhds::Port_id, std::variant<hhds::Pin_class, int64_t>>>& operands) {
    auto node = gu::create_typed_node(*graph, op);
    for (const auto& [pid, value] : operands) {
      const auto pin = std::holds_alternative<int64_t>(value) ? gu::create_const(*graph, *Dlop::create_integer(std::get<int64_t>(value)))
                                                              : std::get<hhds::Pin_class>(value);
      pin.connect_sink(gu::setup_sink_pid(node, pid));
    }
    return gu::reset_terms(node.create_driver_pin(0), is_reset);
  };
  EXPECT_TRUE(cell(Ntype_op::Mult,
                   {
                       {0,        rst},
                       {0, int64_t{3}}
  })
                  .all);
  EXPECT_TRUE(cell(Ntype_op::Sext,
                   {
                       {0,        rst},
                       {1, int64_t{1}}
  })
                  .all);
  EXPECT_TRUE(cell(Ntype_op::SHL,
                   {
                       {0,        rst},
                       {1, int64_t{1}}
  })
                  .all);
  EXPECT_FALSE(cell(Ntype_op::SHL,
                    {
                        {0, int64_t{1}},
                        {1,        rst}
  })
                   .any)
      << "one lane or the other, reset or not";
  EXPECT_FALSE(cell(Ntype_op::Mult,
                    {
                        {0,          x},
                        {0, int64_t{3}}
  })
                   .any);
  EXPECT_TRUE(cell(Ntype_op::Concat,
                   {
                       {0,        rst},
                       {1, int64_t{1}},
                       {2,        rst},
                       {3, int64_t{1}}
  })
                  .all);
  const auto mixed = cell(Ntype_op::Concat, {
                                                {0,        rst},
                                                {1, int64_t{1}},
                                                {2,          x},
                                                {3, int64_t{1}}
  });
  EXPECT_FALSE(mixed.any || mixed.all) << "a lane has a write of its own";
}

// Two writes with a reset net on one of them, two reads, matrices with an unknown cell.
TEST(MemoryView, CountsAndShape) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_memory_view");
  auto io = lib.create_io("counts");
  io->add_input("rst", 1);
  io->set_bits("rst", 1);
  auto graph = io->create_graph();
  auto rst = graph->get_input_pin("rst");
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const auto pin = [&](int block, std::string_view name) {
    return mem.create_sink_pin(static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride + Ntype::get_sink_pid(Ntype_op::Memory, name)));
  };
  const auto drive = [&](int block, std::string_view name, const Dlop& value) { gu::create_const(*graph, value).connect_sink(pin(block, name)); };
  const auto num = [&](int block, std::string_view name, int64_t value) { drive(block, name, *Dlop::create_integer(value)); };
  num(0, "bits", 8);
  num(0, "size", 16);
  num(0, "type", Ntype::Memory_type_mixed);
  num(0, "posclk", 0);
  drive(0, "fwd", *Dlop::from_pyrope("0ub10?1"));
  // Block 0 clears entry 3 at reset; block 1 is an access.
  num(0, "addr", 3);
  num(0, "din", 0);
  rst.connect_sink(pin(0, "enable"));
  num(1, "addr", 3);
  num(1, "din", 0);
  num(1, "enable", 1);
  num(2, "addr", 5);
  num(2, "rdport", Ntype::Memory_rdport_sync);
  num(3, "addr", 6);
  num(3, "rdport", Ntype::Memory_rdport_async);

  const auto view = gu::memory_view(mem);
  const auto counts = gu::memory_port_counts(view, [&](const hhds::Pin_class& net) { return net == rst; });
  EXPECT_EQ(counts.reset_writes, 1u);
  EXPECT_TRUE(counts.reset);
  EXPECT_EQ(counts.writes, 1u);
  EXPECT_EQ(counts.fixed_writes, 1u);
  EXPECT_EQ(counts.reads, 2u);
  EXPECT_EQ(counts.fixed_reads, 2u);
  EXPECT_EQ(gu::Memory_view::matrix_bit(view.fwd, 0), true);
  EXPECT_EQ(gu::Memory_view::matrix_bit(view.fwd, 1), std::nullopt);
  EXPECT_EQ(gu::Memory_view::matrix_bit(view.fwd, 2), false);
  EXPECT_EQ(gu::Memory_view::matrix_bit(view.undef, 0), false) << "no matrix: every cell is 0";

  const gu::Memory_shape shape{view};
  const auto back = gu::Memory_shape::parse(shape.text());
  EXPECT_EQ(back.text(), shape.text());
  EXPECT_EQ(back.bits, 8);
  EXPECT_EQ(back.size, 16);
  EXPECT_EQ(back.posclk, 0);
  EXPECT_EQ(back.sync_reads, 1);
  EXPECT_TRUE(Dlop::from_pyrope(back.fwd)->unknown_bit_test(1));
}
