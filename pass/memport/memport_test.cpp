// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "memport.hpp"

#include <format>
#include <string>
#include <vector>

#include "diag.hpp"
#include "gtest/gtest.h"
#include "memory_view.hpp"
#include "node_util.hpp"

namespace gu = livehd::graph_util;
using livehd::memport::Stats;

namespace {

using Pin = hhds::Pin_class;

// A 16-entry memory of 8-bit words. Blocks are added in program order; reads
// take the output pins after the writes.
struct Design {
  hhds::GraphLibrary lib;
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class mem;
  int writes = 0, reads = 0;

  explicit Design(std::string_view name) {
    livehd::diag::sink().clear();
    livehd::diag::sink().set_human_stderr(false);
    livehd::diag::sink().set_jsonl_path("none");
    auto io = lib.create_io(name);
    int pid = 1;
    for (const auto* n : {"clk", "s", "t", "a", "b", "c", "d0", "d1"}) {
      io->add_input(n, pid++);
      io->set_bits(n, std::string_view(n).size() == 1 && *n >= 's' ? 1 : *n == 'c' && n[1] == 'l' ? 1 : *n == 'd' ? 8 : 4);
    }
    for (const auto* n : {"y0", "y1"}) {
      io->add_output(n, pid++);
      io->set_bits(n, 8);
    }
    g = io->create_graph();
    mem = gu::create_typed_node(*g, Ntype_op::Memory);
    mem.attr(hhds::attrs::name).set(std::string{"m"});
    global("bits", 8);
    global("size", 16);
    global("wensize", 1);
    global("type", Ntype::Memory_type_async);
    global("posclk", 1);
    global("fwd", 0);
  }

  Pin number(int64_t v) { return gu::create_const(*g, *Dlop::create_integer(v)); }
  Pin in(std::string_view name) {
    auto p = g->get_input_pin(name);
    gu::set_ubits(p, static_cast<int>(g->get_io()->get_bits(name)));
    return p;
  }
  Pin op(Ntype_op kind, const Pin& a, const Pin& b, int bits) {
    auto n = gu::create_typed_node(*g, kind);
    a.connect_sink(gu::setup_sink_pid(n, 0));
    b.connect_sink(gu::setup_sink_pid(n, 0));
    auto out = n.create_driver_pin(0);
    gu::set_ubits(out, bits);
    return out;
  }
  Pin invert(const Pin& a) { return op(Ntype_op::Xor, a, number(1), 1); }
  Pin flop(const Pin& d, int bits, int stages = 1, bool posclk = true) {
    auto n = gu::create_typed_node(*g, Ntype_op::Flop);
    d.connect_sink(gu::setup_sink_by_name(n, "din"));
    if (stages != 1) {
      number(stages).connect_sink(gu::setup_sink_by_name(n, "pipe_min"));
    }
    if (!posclk) {
      number(0).connect_sink(gu::setup_sink_by_name(n, "posclk"));
    }
    in("clk").connect_sink(gu::setup_sink_by_name(n, "clock_pin"));
    auto q = n.create_driver_pin(0);
    gu::set_ubits(q, bits);
    return q;
  }
  hhds::Pin_class sink(int block, std::string_view name) {
    return mem.create_sink_pin(static_cast<hhds::Port_id>(block * Ntype::Memory_port_stride) + Ntype::get_sink_pid(Ntype_op::Memory, name));
  }
  void global(std::string_view name, int64_t v) {
    auto s = sink(0, name);
    gu::drop_drivers(s);
    number(v).connect_sink(s);
  }
  void write(const Pin& addr, const Pin& din, const Pin& en) {
    const int block = writes++;
    addr.connect_sink(sink(block, "addr"));
    din.connect_sink(sink(block, "din"));
    en.connect_sink(sink(block, "enable"));
    in("clk").connect_sink(sink(block, "clock_pin"));
    number(Ntype::Memory_rdport_write).connect_sink(sink(block, "rdport"));
  }
  Pin read(const Pin& addr, const Pin& en) {  // after every write
    const int block = writes + reads++;
    addr.connect_sink(sink(block, "addr"));
    en.connect_sink(sink(block, "enable"));
    number(Ntype::Memory_rdport_async).connect_sink(sink(block, "rdport"));
    auto out = mem.create_driver_pin(static_cast<hhds::Port_id>(block));
    gu::set_ubits(out, 8);
    return out;
  }
  void out(std::string_view name, const Pin& p) { p.connect_sink(g->get_output_pin(name)); }

  void spec(std::string_view text) { mem.attr(livehd::attrs::memory_spec).set(std::string{text}); }
  void sites() {
    gu::Memory_port_sources src;
    for (int i = 0; i < writes + reads; ++i) {
      src.add(i, {"m.prp", static_cast<uint64_t>(10 + i), 3});
    }
    mem.attr(livehd::attrs::memory_port_src).set(src.text());
  }
  void assume(const Pin& cond) {
    auto io = lib.find_io(gu::fproperty_module_name);
    if (!io) {
      io = lib.create_io(gu::fproperty_module_name);
      io->add_input("cond", 1);
      io->set_bits("cond", 1);
    }
    auto n = gu::create_typed_node(*g, Ntype_op::Sub);
    n.set_subnode(io);
    n.attr(hhds::attrs::name).set(std::string{"assume\x1fm.prp:3\x1f"});
    cond.connect_sink(n.create_sink_pin(1));
  }

  Stats run(bool warn = false) { return livehd::memport::run(g.get(), {.warn = warn}); }

  gu::Memory_view view() {
    hhds::Node_class found;
    for (const auto n : g->body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Memory) {
        EXPECT_TRUE(found.is_invalid());
        found = n;
      }
    }
    return gu::memory_view(found);
  }
  static const livehd::diag::Diagnostic* record() {
    const auto& all = livehd::diag::sink().records();
    return all.empty() ? nullptr : &all.back();
  }
};

TEST(Memport, SameRowLanesAreOneWrite) {
  Design d("memport_lanes");
  d.global("wensize", 2);
  d.write(d.in("a"), d.in("d0"), d.op(Ntype_op::And, d.in("s"), d.number(1), 2));
  d.write(d.in("a"), d.in("d1"), d.number(2));
  d.out("y0", d.read(d.in("b"), d.number(1)));
  d.sites();
  EXPECT_EQ(d.run().merged_writes, 1);
  const auto v = d.view();
  ASSERT_EQ(v.writes.size(), 1);
  ASSERT_EQ(v.reads.size(), 1);
  EXPECT_EQ(v.sources.of(0).size(), 2);
  EXPECT_EQ(v.sources.of(1).front().line, 12);
  // The lanes never meet, so the data is wiring, not a multiplexer.
  EXPECT_EQ(gu::type_op_of(v.writes[0].din.get_master_node()), Ntype_op::Concat);
  EXPECT_EQ(d.g->get_output_pin("y0").get_driver_pin().get_port_id(), 1);
}

TEST(Memport, AWriteInBetweenKeepsItsPriority) {
  Design d("memport_between");
  d.write(d.in("a"), d.in("d0"), d.in("s"));
  d.write(d.in("b"), d.in("d1"), d.in("t"));
  d.write(d.in("a"), d.in("d1"), d.in("t"));
  d.out("y0", d.read(d.in("c"), d.number(1)));
  EXPECT_EQ(d.run().merged_writes, 0);
  EXPECT_EQ(d.view().writes.size(), 3);
}

TEST(Memport, AReadBetweenTheWritesKeepsThemApart) {
  Design d("memport_forward");
  d.write(d.in("a"), d.in("d0"), d.in("s"));
  d.write(d.in("a"), d.in("d1"), d.in("t"));
  d.out("y0", d.read(d.in("b"), d.number(1)));
  d.global("fwd", 1);  // the read sees the first write only
  EXPECT_EQ(d.run().merged_writes, 0);
}

// Two writes of one entry of a register file: no port is saved, and a merge puts
// a data mux before the entry.
TEST(Memport, WritesOfOneEntryStayApart) {
  for (const auto* spec : {"", "ports=1r1w;"}) {
    Design d(std::string("memport_entry") + (*spec == 0 ? "" : "_ports"));
    d.write(d.number(2), d.in("d0"), d.in("s"));
    d.write(d.number(2), d.number(0), d.in("t"));  // a flush
    d.out("y0", d.read(d.in("b"), d.number(1)));
    if (*spec != 0) {
      d.spec(spec);
    }
    EXPECT_EQ(d.run().merged_writes, *spec == 0 ? 0 : 1) << spec;
    EXPECT_EQ(d.view().writes.size(), *spec == 0 ? 2 : 1) << spec;
  }
}

TEST(Memport, IfElseOfOneEntryNeedsNoEnable) {
  Design d("memport_entry_else");
  d.write(d.number(2), d.number(0), d.op(Ntype_op::EQ, d.in("s"), d.number(0), 1));
  d.write(d.number(2), d.in("d0"), d.in("s"));
  d.out("y0", d.read(d.in("b"), d.number(1)));
  EXPECT_EQ(d.run().merged_writes, 1);
  const auto v = d.view();
  ASSERT_EQ(v.writes.size(), 1);
  ASSERT_TRUE(v.writes[0].enable.is_const());
  EXPECT_FALSE(gu::const_of(v.writes[0].enable).is_known_zero());
}

TEST(Memport, IfElseFitsOneReadWritePort) {
  Design d("memport_rw");
  d.write(d.in("a"), d.in("d0"), d.in("s"));
  d.out("y0", d.read(d.in("b"), d.invert(d.in("s"))));
  d.spec("ports=1rw;");
  const auto stats = d.run();
  EXPECT_EQ(stats.checked, 1);
  EXPECT_EQ(stats.shared, 1);
  const auto v = d.view();
  EXPECT_TRUE(v.spec.checked);
  EXPECT_EQ(v.reads.at(0).addr, v.writes.at(0).addr);
  EXPECT_EQ(d.run().shared, 0);  // the ports are already there
}

TEST(Memport, ReadAndWriteTogetherNeedTwoPorts) {
  for (const auto* ports : {"ports=1rw;", "ports=1r1w;"}) {
    Design d("memport_1r1w");
    d.write(d.in("a"), d.in("d0"), d.in("s"));
    d.out("y0", d.read(d.in("b"), d.number(1)));
    d.sites();
    d.spec(ports);
    const bool fits = std::string_view(ports) == "ports=1r1w;";
    EXPECT_EQ(d.run().broken, fits ? 0 : 1);
    if (!fits) {
      const auto* r = Design::record();
      ASSERT_NE(r, nullptr);
      EXPECT_EQ(r->code, "memory-port-limit");
      EXPECT_EQ(r->severity, livehd::diag::Severity::error);
      ASSERT_EQ(r->notes.size(), 2);
      EXPECT_EQ(r->notes[0].span.start_line, 11);
      EXPECT_EQ(r->notes[1].span.start_line, 10);
      EXPECT_NE(r->message.find("needs ports=\"1r1w\""), std::string::npos);
    }
  }
}

TEST(Memport, WarnKeepsThePorts) {
  Design d("memport_warn");
  d.write(d.in("a"), d.in("d0"), d.in("s"));
  d.write(d.in("b"), d.in("d1"), d.in("t"));
  d.out("y0", d.read(d.in("c"), d.number(1)));
  d.spec("ports=1r1w;");
  EXPECT_EQ(d.run(true).broken, 1);
  EXPECT_EQ(Design::record()->severity, livehd::diag::Severity::warning);
  EXPECT_EQ(d.view().writes.size(), 2);
  EXPECT_FALSE(d.view().spec.checked);
}

TEST(Memport, AnAssumeIsAHypothesis) {
  Design d("memport_assume");
  d.write(d.in("a"), d.in("d0"), d.in("s"));
  d.write(d.in("b"), d.in("d1"), d.in("t"));
  d.out("y0", d.read(d.in("c"), d.number(1)));
  d.spec("ports=1r1w;");
  d.assume(d.invert(d.op(Ntype_op::And, d.in("s"), d.in("t"), 1)));
  EXPECT_EQ(d.run().checked, 1);
  EXPECT_EQ(d.view().writes.size(), 1);
}

TEST(Memport, ReadsOfTwoPortsStayTwoReads) {
  Design d("memport_2r");
  d.out("y0", d.read(d.in("a"), d.in("s")));
  d.out("y1", d.read(d.in("b"), d.invert(d.in("s"))));
  d.spec("ports=1r;");
  EXPECT_EQ(d.run().shared, 1);
  EXPECT_EQ(d.view().reads.size(), 1);
  EXPECT_EQ(d.g->get_output_pin("y0").get_driver_pin(), d.g->get_output_pin("y1").get_driver_pin());
}

TEST(Memport, DataThatChoosesTheNextAddressCannotShare) {
  Design d("memport_chain");
  const auto first = d.read(d.in("a"), d.in("s"));
  d.out("y0", d.read(d.op(Ntype_op::And, first, d.number(15), 4), d.invert(d.in("s"))));
  d.spec("ports=1r;");
  EXPECT_EQ(d.run().broken, 1);
  EXPECT_NE(Design::record()->message.find("would choose the address"), std::string::npos);
}

TEST(Memport, LatencyCountsBothSides) {
  for (const int64_t lat : {1, 2, 3}) {
    Design d("memport_lat");
    d.write(d.in("b"), d.in("d0"), d.in("s"));
    d.out("y0", d.flop(d.read(d.flop(d.in("a"), 4), d.number(1)), 8));
    d.spec(std::format("lat={};", lat));
    const auto stats = d.run();
    EXPECT_EQ(stats.broken, lat == 3 ? 1 : 0) << lat;
    if (lat == 3) {
      EXPECT_EQ(Design::record()->code, "memory-port-lat");
    }
  }
}

TEST(Memport, LatencyCountsOnlyTheEdgeOfTheMemory) {
  for (const bool before : {false, true}) {
    Design d("memport_edge");
    const auto addr = d.flop(d.in("a"), 4, 1, !before);
    d.write(d.in("b"), d.in("d0"), d.in("s"));
    d.out("y0", d.flop(d.read(addr, d.number(1)), 8, 1, before));
    d.spec("lat=2;");
    EXPECT_EQ(d.run().broken, 1) << before;
    if (!before) {
      EXPECT_NE(Design::record()->message.find("a negedge register uses the data"), std::string::npos) << Design::record()->message;
    }
  }
}

TEST(Memport, LatencyCountsEveryStageOfAPipelineRegister) {
  for (const int64_t lat : {1, 2, 3, 4, 5}) {
    for (const auto& [before, after] : {
             std::pair{3, 1},
             {1, 3},
             {2, 2}
    }) {
      Design d("memport_stages");
      d.write(d.in("b"), d.in("d0"), d.in("s"));
      d.out("y0", d.flop(d.read(d.flop(d.in("a"), 4, before), d.number(1)), 8, after));
      d.spec(std::format("lat={};", lat));
      EXPECT_EQ(d.run().broken, lat == 5 ? 1 : 0) << lat << " " << before << " " << after;
      if (lat == 5) {
        EXPECT_NE(Design::record()->message.find("4 cycles after its address"), std::string::npos) << Design::record()->message;
      }
    }
  }
}

}  // namespace
