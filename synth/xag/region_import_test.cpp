// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "region_import.hpp"

#include <algorithm>
#include <optional>

#include "gtest/gtest.h"

namespace livehd::xag {
namespace {
using synth::Lnet;
using synth::State_role;

class RegionImport : public ::testing::Test {
protected:
  Lnet net;
  synth::Source_state_table table;

  void SetUp() override {
    diag::sink().clear();
    diag::sink().set_jsonl_path("off");
    diag::sink().set_human_stderr(false);
    table.source_graph = "source_module";
  }
  void TearDown() override { diag::sink().clear(); }

  uint32_t state(std::string name, synth::Lid d, State_role role = State_role::register_candidate, bool inverted = false) {
    const auto k = net.add_latch("encoded_" + name, 'x');
    net.set_latch_input(k, inverted ? net.add_lut({d}, Lnet::kNot) : d);
    synth::Source_state s;
    s.node = table.sources.size() + 10;
    s.name = name;
    s.role = role;
    s.bits = 1;
    s.stages = 1;
    s.translated_bits = 1;
    const auto index = static_cast<uint32_t>(table.sources.size());
    table.sources.push_back(std::move(s));
    table.bits.push_back({
        index, 0, 0, k, std::move(name), {net.latch(k).q,    false},
             {net.latch(k).d, inverted}
    });
    return k;
  }
};

std::vector<bool> evaluate(const Xag_region& region, uint32_t assignment) {
  std::vector<bool> values(region.graph.size());
  const auto read = [&](Xsignal signal) { return values[signal.id] != signal.inverted; };
  for (Id id = 1; id < region.graph.size(); ++id) {
    const auto& n = region.graph.node(id);
    switch (n.kind) {
      case Xag::Kind::constant: break;
      case Xag::Kind::source  : values[id] = (assignment >> n.source_index) & 1; break;
      case Xag::Kind::and_gate: values[id] = read(n.inputs[0]) && read(n.inputs[1]); break;
      case Xag::Kind::xor_gate: values[id] = read(n.inputs[0]) != read(n.inputs[1]); break;
    }
  }
  std::vector<bool> outputs;
  for (const auto& s : region.state) {
    outputs.push_back(read(s.d));
  }
  for (const auto& po : region.outputs) {
    outputs.push_back(read(po.signal));
  }
  return outputs;
}

TEST_F(RegionImport, SemanticDAndNamesIgnoreBackendEncodingAndMetadataOrder) {
  const auto a = net.add_input("a"), b = net.add_input("b");
  const auto d = net.add_lut({a, b}, Lnet::kXor2);
  state("pipe.r[0]", d, State_role::register_candidate, true);
  state("pipe.r[1]", a);
  net.add_output(net.latch(0).q, "q");
  std::reverse(table.bits.begin(), table.bits.end());
  Budget work{1000000};
  auto result = import_region(net, table, work);
  ASSERT_TRUE(result.region) << result.reason;
  EXPECT_EQ(result.region->state_bits, (std::vector<uint32_t>{1, 0}));
  EXPECT_EQ(result.region->logic.state[0].name, "pipe.r[0]");
  EXPECT_EQ(result.region->logic.state[1].name, "pipe.r[1]");
  for (uint32_t x = 0; x < 16; ++x) {
    EXPECT_EQ(evaluate(result.region->logic, x), (std::vector<bool>{bool((x ^ (x >> 1)) & 1), bool(x & 1), bool(x & 4)}));
  }
  table.sources[0].name = "changed_after_import";
  EXPECT_EQ(result.region->source.sources[0].name, "pipe.r[0]");
  EXPECT_EQ(net.latch(0).name, "encoded_pipe.r[0]");
}

TEST_F(RegionImport, RejectsMalformedAndDuplicateCorrespondenceAtomically) {
  const auto a = net.add_input("a");
  state("r0", a);
  state("r1", a);
  const auto original = table;
  for (int mutation = 0; mutation < 9; ++mutation) {
    table = original;
    switch (mutation) {
      case 0: table.bits.pop_back(); break;
      case 1: table.bits[1].latch = 0; break;
      case 2: table.bits[0].source = 99; break;
      case 3: table.bits[0].q.inverted = true; break;
      case 4: table.bits[0].d.node = net.latch(0).q; break;
      case 5: table.sources[0].translated_bits = 0; break;
      case 6: table.sources[1].node = table.sources[0].node; break;
      case 7: table.sources[0].stages = 2; break;
      case 8: table.bits[1].source = 0; break;
    }
    Budget work{1000000};
    auto result = import_region(net, table, work);
    EXPECT_EQ(result.status, Status::invalid) << mutation;
    EXPECT_FALSE(result.region) << mutation;
  }
}

TEST_F(RegionImport, BudgetRefusalDoesNotPublishMetadataOrPartialState) {
  const auto a = net.add_input("a");
  state("r", a);
  for (uint64_t limit : {0, 1, 3, 5}) {
    Budget work{limit};
    auto result = import_region(net, table, work);
    EXPECT_EQ(result.status, Status::search_exhausted) << limit;
    EXPECT_FALSE(result.region) << limit;
  }
  Budget work{1000000};
  auto result = import_region(net, table, work, 1);
  EXPECT_EQ(result.status, Status::search_exhausted);
  EXPECT_FALSE(result.region);
}

TEST_F(RegionImport, CollisionsPreserveSourceNamesAndUseStateIdentity) {
  const auto a = net.add_input("r");
  state("r", a);
  state("r", a);
  state("r__state10_s0_b0", a);  // reserve a source spelling like the generated suffix
  Budget work{1000000};
  auto first = import_region(net, table, work);
  ASSERT_TRUE(first.region) << first.reason;
  const auto& states = first.region->logic.state;
  EXPECT_EQ(states[0].name, "r__state10_s0_b0_1");
  EXPECT_EQ(states[1].name, "r__state11_s0_b0");
  EXPECT_EQ(states[2].name, "r__state10_s0_b0");
  EXPECT_EQ(first.region->source.bits[0].name, "r");
  std::reverse(table.bits.begin(), table.bits.end());
  auto second = import_region(net, table, work);
  ASSERT_TRUE(second.region) << second.reason;
  for (size_t i = 0; i < states.size(); ++i) {
    EXPECT_EQ(states[i].name, second.region->logic.state[i].name);
  }
}

TEST_F(RegionImport, PowerOnStateAndOutputOnlyLogicSurvive) {
  const auto a = net.add_input("a");
  net.add_output(a, "out");
  Budget work{10000000};
  auto combinational = import_region(net, table, work);
  ASSERT_TRUE(combinational.region) << combinational.reason;
  EXPECT_EQ(evaluate(combinational.region->logic, 0), std::vector<bool>{false});
  EXPECT_EQ(evaluate(combinational.region->logic, 1), std::vector<bool>{true});
  const auto k = net.add_latch("encoded", '1');
  net.set_latch_input(k, a);
  synth::Source_state source;
  source.node = 12;
  source.name = "initialized";
  source.role = State_role::register_candidate;
  source.bits = source.stages = 1;
  source.translated_bits = 1;
  source.power_on = true;
  source.initial.present = source.initial.constant = true;
  source.initial.value = *Dlop::create_integer(1);
  table.sources.push_back(source);
  table.bits.push_back({
      0, 0, 0, k, "initialized", {net.latch(k).q, false},
           {             a, false}
  });
  auto sequential = import_region(net, table, work);
  ASSERT_TRUE(sequential.region) << sequential.reason;
  const auto& r = *sequential.region;
  EXPECT_EQ(r.logic.state[0].init, '1');
  EXPECT_TRUE(r.source.sources[0].power_on);
  EXPECT_TRUE(r.source.sources[0].initial.value.bit_test(0));
}

}  // namespace
}  // namespace livehd::xag
