// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_io_meta.hpp"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "certificate_ir.hpp"
#include "design_scan.hpp"
#include "gtest/gtest.h"
#include "lnast.hpp"
#include "node_util.hpp"
#include "pass_lg2lnast.hpp"

// `sim` in `<top>_io.json`: the name `lhd sim` gives each flop and memory. lhd sim's names are
// the ones pass/lg2lnast declares, so the check is against lg2lnast itself, on one graph that
// holds every naming rule (graph/sim_names.hpp): a flop named by its Q pin, one by its node only,
// one whose name starts with `_` (the scan's own `raw_name` skips it), one with no name at all, a
// flop of pipeline depth 3, and a synchronous RAM whose read port comes after an unconnected port
// block (lg2lnast numbers its read register by the blocks that have an address).

namespace lean_export {
namespace {
namespace gu = livehd::graph_util;

auto pid(std::string_view sink) { return Ntype::get_sink_pid(Ntype_op::Flop, sink); }

hhds::Node_class add_flop(hhds::Graph& g, std::string_view pin_name, std::string_view node_name, std::string_view q_output) {
  auto flop = gu::create_typed_node(g, Ntype_op::Flop);
  auto q = flop.create_driver_pin(0);
  gu::set_bits(q, 8);
  if (!pin_name.empty()) {
    gu::set_pin_name(q, pin_name);
  }
  if (!node_name.empty()) {
    flop.attr(hhds::attrs::name).set(std::string(node_name));
  }
  g.get_input_pin("d").connect_sink(flop.create_sink_pin(pid("din")));
  g.get_input_pin("clk").connect_sink(flop.create_sink_pin(pid("clock_pin")));
  q.connect_sink(g.get_output_pin(q_output));
  return flop;
}

std::shared_ptr<hhds::Graph> build_named_state(hhds::GraphLibrary& lib) {
  auto io = lib.create_io("named_state");
  uint32_t port = 1;
  for (auto [name, bits] : std::vector<std::pair<const char*, int>>{{"clk", 1}, {"d", 8}, {"we", 1}, {"wa", 2}, {"wd", 8}, {"re", 1}, {"ra", 2}}) {
    io->add_input(name, port++);
    io->set_bits(name, bits);
  }
  for (const char* name : {"o_acc", "o_node", "o_hid", "o_anon", "o_pipe", "o_rd"}) {
    io->add_output(name, port++);
    io->set_bits(name, 8);
  }
  auto g = io->create_graph();
  add_flop(*g, "acc", "", "o_acc");
  add_flop(*g, "", "nodeflop", "o_node");
  add_flop(*g, "_hid", "", "o_hid");
  add_flop(*g, "", "", "o_anon");
  auto pipe = add_flop(*g, "pipe", "", "o_pipe");
  gu::create_const(*g, *Dlop::create_integer(3)).connect_sink(pipe.create_sink_pin(pid("pipe_min")));

  // A synchronous RAM: block 0 writes, block 1 is unconnected, block 2 reads. pass.bitwidth's
  // address proof is set, as the scan requires it.
  auto mem = gu::create_typed_node(*g, Ntype_op::Memory);
  mem.attr(livehd::attrs::mem_address_proven).set(uint32_t{1});
  mem.attr(hhds::attrs::name).set(std::string("ram"));
  const auto stride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto sink = [&](std::string_view n, uint32_t block) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + block * stride); };
  auto konst = [&](std::string_view n, int64_t v, uint32_t block = 0) { gu::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n, block)); };
  konst("bits", 8);
  konst("size", 4);
  konst("type", Ntype::Memory_type_sync);
  konst("wensize", 1);
  konst("posclk", 1);
  konst("rdport", Ntype::Memory_rdport_write, 0);
  konst("rdport", Ntype::Memory_rdport_sync, 2);
  g->get_input_pin("clk").connect_sink(sink("clock_pin", 0));
  g->get_input_pin("wa").connect_sink(sink("addr", 0));
  g->get_input_pin("wd").connect_sink(sink("din", 0));
  g->get_input_pin("we").connect_sink(sink("enable", 0));
  g->get_input_pin("ra").connect_sink(sink("addr", 2));
  g->get_input_pin("re").connect_sink(sink("enable", 2));
  auto rd = mem.create_driver_pin(1);  // one write port, so read 0's data is driver 1
  gu::set_bits(rd, 8);
  rd.connect_sink(g->get_output_pin("o_rd"));
  return g;
}

// Every register (and every memory) lg2lnast declares, by name.
struct Declared {
  std::set<std::string> regs, memories;
};
Declared lg2lnast_declares(const std::shared_ptr<hhds::Graph>& g) {
  std::vector<std::shared_ptr<Lnast>> units;
  std::vector<std::pair<std::string, std::string>> skipped;
  EXPECT_TRUE(Pass_lg2lnast::lower({g}, "", units, &skipped, false, true));  // as lhd sim lowers (emit_sim)
  EXPECT_TRUE(skipped.empty()) << (skipped.empty() ? "" : skipped.front().second);
  Declared out;
  if (units.size() != 1) {
    ADD_FAILURE() << "lg2lnast lowered " << units.size() << " units";
    return out;
  }
  const auto& tree = *units.front();
  for (const auto node : tree.depth_preorder()) {
    if (tree.get_type(node) != Lnast_ntype::Lnast_ntype_declare) {
      continue;
    }
    // declare(name, type, mode, ...): a register's or memory's mode is `reg`, a memory's type an array
    std::vector<std::string> names;
    std::vector<Lnast_ntype::Lnast_ntype_int> types;
    for (const auto child : tree.children(node)) {
      names.emplace_back(tree.get_name(child));
      types.push_back(tree.get_type(child));
    }
    if (names.size() < 3 || names[2] != "reg") {
      continue;
    }
    (types[1] == Lnast_ntype::Lnast_ntype_comp_type_array ? out.memories : out.regs).insert(names[0]);
  }
  return out;
}

TEST(DesignIoMetaSim, EveryFlopAndMemoryIsNamedAsLg2lnastNamesIt) {
  hhds::GraphLibrary lib;
  auto g = build_named_state(lib);
  const auto declared = lg2lnast_declares(g);
  // lhd sim's names, as lg2lnast declares them (the unnamed flop gets a counter: __reg<n>)
  for (const char* r : {"acc", "nodeflop", "_hid", "pipe", "pipe__p0", "pipe__p1", "ram__rd1"}) {
    EXPECT_TRUE(declared.regs.contains(r)) << "lg2lnast declared no register " << r;
  }
  EXPECT_EQ(declared.memories, std::set<std::string>{"ram"});
  size_t counted = 0;
  for (const auto& r : declared.regs) {
    counted += r.starts_with("__reg");
  }
  EXPECT_EQ(counted, 1u) << "the unnamed flop is lg2lnast's __reg<n>";
  ASSERT_EQ(declared.regs.size(), 8u);

  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  const auto meta = build_io_meta(design, cert);
  ASSERT_EQ(meta.flops.size(), 8u) << "5 flops, 2 pipeline stages, 1 read register";
  ASSERT_EQ(meta.memories.size(), 1u);
  std::set<std::string> named;
  size_t nulls = 0;
  for (const auto& f : meta.flops) {
    if (!f.sim) {
      ++nulls;
      continue;
    }
    EXPECT_TRUE(declared.regs.contains(*f.sim)) << "flop " << f.ordinal << " (" << f.name << "): sim `" << *f.sim << "` is not a register lg2lnast declares";
    EXPECT_TRUE(named.insert(*f.sim).second) << "two flops claim " << *f.sim;
  }
  EXPECT_EQ(nulls, 1u) << "only the unnamed flop has no sim";
  EXPECT_EQ(named.size(), 7u);
  EXPECT_EQ(meta.memories[0].sim, std::optional<std::string>{"ram"});
  // `name` is unchanged: the scan's own (a wire's name; `flop_<id>` for `_hid`; `.rd<port>`)
  std::map<std::string, std::string> name_of_sim;
  for (const auto& f : meta.flops) {
    if (f.sim) {
      name_of_sim[*f.sim] = f.name;
    }
  }
  EXPECT_TRUE(name_of_sim.at("_hid").starts_with("flop_"));
  EXPECT_EQ(name_of_sim.at("pipe__p0"), "pipe___pipe0_");
  EXPECT_TRUE(name_of_sim.at("ram__rd1").ends_with(".rd2")) << "the certificate names the read register by its port block, 2";

  const auto json = io_meta_json(meta);
  EXPECT_NE(json.find("\"schema_version\": 2,"), std::string::npos);
  EXPECT_NE(json.find("\"sim\": \"_hid\"}"), std::string::npos);
  EXPECT_NE(json.find("\"sim\": \"ram__rd1\"}"), std::string::npos);
  EXPECT_NE(json.find("\"sim\": null}"), std::string::npos);
  EXPECT_NE(json.find(", \"depth\": 4, \"sim\": \"ram\"}"), std::string::npos);
}

// A name two flops would share identifies neither: both are null, and a flop with its own name
// keeps it.
TEST(DesignIoMetaSim, ASharedNameIsNoIdentity) {
  hhds::GraphLibrary lib;
  auto io = lib.create_io("shared_name");
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  io->add_input("d", 2);
  io->set_bits("d", 8);
  uint32_t port = 3;
  for (const char* name : {"o1", "o2", "o3"}) {
    io->add_output(name, port++);
    io->set_bits(name, 8);
  }
  auto g = io->create_graph();
  add_flop(*g, "dup", "", "o1");
  add_flop(*g, "dup", "", "o2");
  add_flop(*g, "solo", "", "o3");
  const auto design = scan_design(*g, {});
  const auto meta = build_io_meta(design, build_certificate(design, {}));
  ASSERT_EQ(meta.flops.size(), 3u);
  std::multiset<std::optional<std::string>> sims;
  for (const auto& f : meta.flops) {
    sims.insert(f.sim);
  }
  EXPECT_EQ(sims, (std::multiset<std::optional<std::string>>{std::nullopt, std::nullopt, std::string("solo")}));
}

}  // namespace
}  // namespace lean_export
