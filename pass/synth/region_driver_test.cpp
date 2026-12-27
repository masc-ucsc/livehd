// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "region_driver.hpp"

#include <cstdlib>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::synth {
namespace {

namespace gu = livehd::graph_util;

// Writes each output as the logic has it, but picks between two copies of it with the region input `false_input`. That is a
// correct mapping with a false path from the input to every output.
class False_path_backend : public Region_backend {
public:
  explicit False_path_backend(uint32_t false_input) : false_input_(false_input) {
    inv_ = cells_.add({"INV", {"A"}, "Y", 1, Lnet::kNot});
    and2_ = cells_.add({
        "AND2", {"A", "B"},
         "Y", 3, Lnet::kAnd2
    });
    or2_ = cells_.add({
        "OR2", {"A", "B"},
         "Y", 3, Lnet::kOr2
    });
    xor2_ = cells_.add({
        "XOR2", {"A", "B"},
         "Y", 5, Lnet::kXor2
    });
    mux2_ = cells_.add({
        "MUX2", {"A", "B", "S"},
         "Y", 6, 0xCACACACACACACACAULL
    });
    cells_.set_inverter(inv_);
  }
  [[nodiscard]] std::unique_ptr<Region_backend> lane() const override { return std::make_unique<False_path_backend>(false_input_); }
  Start start(const Region_ctx&) override {
    started_ = true;
    return Start::started;
  }
  void stop() override {}
  [[nodiscard]] bool started() const override { return started_; }
  [[nodiscard]] std::shared_ptr<void> region_scope() override { return std::make_shared<int>(0); }
  [[nodiscard]] Region_plan plan(const Region_ctx&) override { return {.resolved_flow = "stub", .recipe = "stub"}; }
  [[nodiscard]] std::optional<Cell_netlist> map(const Region_ctx&, const Region_blast& blast, Region_qor&) override {
    const auto& logic = blast.lnet;
    Cell_netlist net;
    const auto cell = [&](uint32_t type, std::vector<uint32_t> fanins) {
      const auto s = static_cast<uint32_t>(net.signals.size());
      net.signals.push_back({Cell_netlist::Kind::cell, static_cast<uint32_t>(net.cells.size())});
      net.cells.push_back({type, std::move(fanins), s});
      return s;
    };
    std::vector<uint32_t> signal(logic.size(), Cell_netlist::kNone);
    for (uint32_t i = 0; i < logic.inputs().size(); ++i) {
      signal[logic.inputs()[i].node] = i;
      net.signals.push_back({Cell_netlist::Kind::source, i});
      net.sources.push_back(i);
      if (blast.all_pi_order[i].kind == Pi_kind::region_input && blast.pi_order[blast.all_pi_order[i].index].first == false_input_) {
        select_ = i;
      }
    }
    for (Lid n = 0; n < logic.size(); ++n) {
      if (logic.kind(n) == Lnet::Kind::lut) {
        std::vector<uint32_t> fanins;
        for (const auto f : logic.fanins(n)) {
          fanins.push_back(signal[f]);
        }
        const auto fn = logic.fn(n);
        signal[n] = cell(fn == Lnet::kAnd2 ? and2_ : fn == Lnet::kOr2 ? or2_ : fn == Lnet::kXor2 ? xor2_ : inv_, fanins);
      }
    }
    for (const auto& o : logic.outputs()) {
      const auto s = signal[o.node];
      net.outputs.push_back(cell(mux2_, {s, cell(inv_, {cell(inv_, {s})}), select_}));
    }
    return net;
  }
  [[nodiscard]] const Cell_library& cells() const override { return cells_; }
  void end_region() override {}
  [[nodiscard]] uint64_t projected_memory(uint64_t) const override { return 0; }
  uint64_t refine(hhds::GraphLibrary&, std::string_view, const Design_ctx&) override { return 0; }
  Ware_score score(hhds::GraphLibrary&, std::string_view, const Design_ctx&) override { return {}; }

private:
  Cell_library cells_;
  uint32_t false_input_, select_ = 0;
  uint32_t inv_ = 0, and2_ = 0, or2_ = 0, xor2_ = 0, mux2_ = 0;
  bool started_ = false;
};

void inputs_before(const hhds::Pin_class& pin, std::set<std::string>& into) {
  if (gu::is_graph_input_pin(pin)) {
    into.emplace(pin.get_pin_name());
    return;
  }
  if (pin.is_const()) {
    return;
  }
  for (const auto& sink : pin.get_master_node().inp_pins()) {
    inputs_before(sink.get_driver_pin(), into);
  }
}

// y = a ^ b and z = b & c. Another region may compute c from y, so a path from c to y would close a loop there.
TEST(Region_driver, AMappedOutputHasNoPathFromAnInputThatItsLogicDoesNotRead) {
  const auto root = std::string(std::getenv("TEST_TMPDIR")) + "/false_path";
  auto& source_lib = livehd::Hhds_graph_library::instance(root + "/source");
  auto& output_lib = livehd::Hhds_graph_library::instance(root + "/mapped");
  const auto ports = [](auto& io) {
    hhds::Port_id pid = 1;
    for (const auto* name : {"a", "b", "c"}) {
      io->add_input(name, pid++);
      io->set_bits(name, 1);
    }
    for (const auto* name : {"y", "z"}) {
      io->add_output(name, pid++);
      io->set_bits(name, 1);
    }
  };
  auto source_io = source_lib.create_io("source");
  auto mapped_io = output_lib.create_io("mapped");
  ports(source_io);
  ports(mapped_io);
  auto source = source_io->create_graph();
  auto mapped = mapped_io->create_graph();
  std::vector<hhds::Pin_class> in;
  for (const auto* name : {"a", "b", "c"}) {
    in.push_back(source->get_input_pin(name));
    gu::set_ubits(in.back(), 1);
  }
  std::vector<hhds::Node_class> nodes;
  const auto gate = [&](Ntype_op op, const hhds::Pin_class& l, const hhds::Pin_class& r, const char* output) {
    nodes.push_back(gu::create_typed_node(*source, op));
    l.connect_sink(gu::setup_sink_pid(nodes.back(), 0));
    r.connect_sink(gu::setup_sink_pid(nodes.back(), 0));
    auto out = nodes.back().create_driver_pin(0);
    gu::set_ubits(out, 1);
    out.connect_sink(source->get_output_pin(output));
    return out;
  };
  const auto y = gate(Ntype_op::Xor, in[0], in[1], "y");
  const auto z = gate(Ntype_op::And, in[1], in[2], "z");

  livehd::partition::Region_body rb;
  rb.src = source.get();
  rb.body = mapped.get();
  rb.module_name = "mapped";
  rb.color = 1;
  rb.nodes = nodes;
  rb.inputs = {
      {.name = "a", .src_driver = in[0], .bits = 1, .sign = false},
      {.name = "b", .src_driver = in[1], .bits = 1, .sign = false},
      {.name = "c", .src_driver = in[2], .bits = 1, .sign = false}
  };
  rb.outputs = {
      {.name = "y", .src_driver = y, .bits = 1, .sign = false},
      {.name = "z", .src_driver = z, .bits = 1, .sign = false}
  };
  Driver_options options;
  options.library = "inou/prp/tests/abc/test.lib";
  options.map_register = false;
  Region_driver driver(options, std::make_unique<False_path_backend>(2));
  driver.set_outlib(&output_lib);
  driver.map_region(rb);
  ASSERT_EQ(driver.qor().size(), 1u);

  std::set<std::string> of_y, of_z;
  inputs_before(mapped->get_output_pin("y").get_driver_pin(), of_y);
  inputs_before(mapped->get_output_pin("z").get_driver_pin(), of_z);
  EXPECT_EQ(of_y, (std::set<std::string>{"a", "b"}));
  EXPECT_EQ(of_z, (std::set<std::string>{"b", "c"}));  // a real path stays
}

}  // namespace
}  // namespace livehd::synth
