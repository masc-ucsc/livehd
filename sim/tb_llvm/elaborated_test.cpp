// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "elaborated.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "lnast_manager.hpp"
#include "sim_native_rt.hpp"
#include "sim_tb_module.hpp"
#include "tb_abi.hpp"
#include "upass_runner.hpp"

namespace livehd::sim::tb_llvm {
namespace {

TEST(Elaborated_testbench, FoldRuntimeParameterAndRunWithoutSource) {
  auto ln = std::make_shared<Lnast>("source.%test");
  ln->set_lambda_kind("comb");
  ln->set_test_name("argument");
  const auto root = ln->set_root(Lnast_ntype::create_top());
  const auto io = ln->add_child(root, Lnast_ntype::create_io());
  const auto input = ln->add_child(io, Lnast_ntype::create_tuple_add());
  const auto parameter = ln->add_child(input, Lnast_ntype::create_store());
  ln->add_child(parameter, Lnast_node::create_ref("n"));
  ln->add_child(parameter, Lnast_node::create_const("__default"));
  const auto integer = ln->add_child(parameter, Lnast_ntype::create_prim_type_int());
  ln->add_child(integer, Lnast_node::create_const(255));
  ln->add_child(integer, Lnast_node::create_const(0));
  const auto output = ln->add_child(io, Lnast_ntype::create_tuple_add());
  ln->add_child(output, Lnast_node::create_ref("__empty_tuple"));
  ln->io_meta().inputs.push_back({.name = "n", .bits = 8, .is_signed = false, .kind = Io_kind::integer, .has_default = true});

  const auto body = ln->add_child(root, Lnast_ntype::create_stmts());
  const auto parameter_default = ln->add_child(body, Lnast_ntype::create_store());
  ln->add_child(parameter_default, Lnast_node::create_ref("__default_n"));
  ln->add_child(parameter_default, Lnast_node::create_const(5));
  const auto sum = ln->add_child(body, Lnast_ntype::create_plus());
  ln->add_child(sum, Lnast_node::create_ref("%five"));
  ln->add_child(sum, Lnast_node::create_const(2));
  ln->add_child(sum, Lnast_node::create_const(3));
  const auto compare = ln->add_child(body, Lnast_ntype::create_eq());
  ln->add_child(compare, Lnast_node::create_ref("%ok"));
  ln->add_child(compare, Lnast_node::create_ref("n"));
  ln->add_child(compare, Lnast_node::create_ref("%five"));
  const auto bind = ln->add_child(body, Lnast_ntype::create_store());
  ln->add_child(bind, Lnast_node::create_ref("device"));
  ln->add_child(bind, Lnast_node::create_ref("device_model"));
  const auto tick = ln->add_child(body, Lnast_ntype::create_tick());
  ln->add_child(tick, Lnast_node::create_ref("n"));
  const auto tick_body = ln->add_child(tick, Lnast_ntype::create_stmts());
  const auto clock = ln->add_child(tick_body, Lnast_ntype::create_declare());
  ln->add_child(clock, Lnast_node::create_ref("clock"));
  ln->add_child(clock, Lnast_ntype::create_prim_type_none());
  ln->add_child(clock, Lnast_node::create_const("mut"));
  const auto seed = ln->add_child(tick_body, Lnast_ntype::create_store());
  ln->add_child(seed, Lnast_node::create_ref("clock"));
  ln->add_child(seed, Lnast_node::create_const("0sb?"));
  const auto tick_sum = ln->add_child(tick_body, Lnast_ntype::create_plus());
  ln->add_child(tick_sum, Lnast_node::create_ref("%three"));
  ln->add_child(tick_sum, Lnast_node::create_const(1));
  ln->add_child(tick_sum, Lnast_node::create_const(2));
  const auto index_check = ln->add_child(tick_body, Lnast_ntype::create_ne());
  ln->add_child(index_check, Lnast_node::create_ref("%valid_clock"));
  ln->add_child(index_check, Lnast_node::create_ref("clock"));
  ln->add_child(index_check, Lnast_node::create_const(255));
  const auto tick_assert = ln->add_child(tick_body, Lnast_ntype::create_sim_assert());
  ln->add_child(tick_assert, Lnast_node::create_ref("%valid_clock"));
  ln->add_child(tick_assert, Lnast_node::create_const("''"));
  ln->add_child(tick_assert, Lnast_node::create_const("'clock != 255'"));
  const auto check_output = [&](std::string_view label, Lnast_node expected) {
    const auto sensed = std::string("%out_") + std::string(label);
    const auto good = std::string("%good_") + std::string(label);
    const auto sample = ln->add_child(tick_body, Lnast_ntype::create_tuple_get());
    ln->add_child(sample, Lnast_node::create_ref(sensed));
    ln->add_child(sample, Lnast_node::create_ref("device"));
    ln->add_child(sample, Lnast_node::create_const("out"));
    const auto eq = ln->add_child(tick_body, Lnast_ntype::create_eq());
    ln->add_child(eq, Lnast_node::create_ref(good));
    ln->add_child(eq, Lnast_node::create_ref(sensed));
    ln->add_child(eq, expected);
    const auto check = ln->add_child(tick_body, Lnast_ntype::create_sim_assert());
    ln->add_child(check, Lnast_node::create_ref(good));
    ln->add_child(check, Lnast_node::create_const("''"));
    ln->add_child(check, Lnast_node::create_const(Dlop::create_string(label)->to_pyrope()));
  };
  check_output("before", Lnast_node::create_ref("clock"));
  const auto poke = ln->add_child(tick_body, Lnast_ntype::create_store());
  ln->add_child(poke, Lnast_node::create_ref("device"));
  ln->add_child(poke, Lnast_node::create_const("in"));
  ln->add_child(poke, Lnast_node::create_ref("clock"));
  const auto step = ln->add_child(tick_body, Lnast_ntype::create_step());
  ln->add_child(step, Lnast_node::create_ref("%three"));
  const auto add = ln->add_child(tick_body, Lnast_ntype::create_plus());
  ln->add_child(add, Lnast_node::create_ref("%clock_next"));
  ln->add_child(add, Lnast_node::create_ref("clock"));
  ln->add_child(add, Lnast_node::create_const(1));
  check_output("after", Lnast_node::create_ref("%clock_next"));
  const auto assertion = ln->add_child(body, Lnast_ntype::create_sim_assert());
  ln->add_child(assertion, Lnast_node::create_ref("%ok"));
  ln->add_child(assertion, Lnast_node::create_const("'input differs'"));
  ln->add_child(assertion, Lnast_node::create_const("'n == 2 + 3'"));
  const auto message = ln->add_child(body, Lnast_ntype::create_func_call());
  ln->add_child(message, Lnast_node::create_ref("%message"));
  ln->add_child(message, Lnast_node::create_ref("String"));
  ln->add_child(message, Lnast_node::create_const("'number='"));
  ln->add_child(message, Lnast_node::create_ref("n"));
  const auto print = ln->add_child(body, Lnast_ntype::create_sim_print());
  ln->add_child(print, Lnast_node::create_const("puts"));
  ln->add_child(print, Lnast_node::create_ref("%message"));

  auto manager = std::make_shared<upass::Lnast_manager>(ln);
  auto device = std::make_shared<Lnast>("device_model");
  device->set_root(Lnast_ntype::create_top());
  device->set_lambda_kind("mod");
  device->io_meta().inputs.push_back({.name = "in", .bits = 8, .is_signed = false, .kind = Io_kind::integer});
  device->io_meta().outputs.push_back({.name = "out", .bits = 8, .is_signed = false, .kind = Io_kind::integer});
  uPass_function_registry functions;
  functions.function_registry.emplace("device_model", device);
  uPass_runner runner(manager, {"constprop", "bitwidth"});
  runner.set_function_registry(functions);
  runner.set_elaborate_test_ticks(true);
  runner.run();
  const auto staged = runner.take_staging();
  ASSERT_NE(staged, nullptr);
  ln->replace_body(staged);
  const auto& elaborated = ln;

  bool folded = false;
  bool typed_index = false;
  for (auto node : elaborated->depth_preorder(elaborated->get_root())) {
    if (Lnast_ntype::is_plus(elaborated->get_type(node))) {
      EXPECT_EQ(elaborated->get_name(elaborated->get_first_child(node)), "%clock_next");
    }
    folded |= Lnast_ntype::is_const(elaborated->get_type(node)) && elaborated->get_name(node) == "5";
    if (Lnast_ntype::is_sim_cycle(elaborated->get_type(node))) {
      const auto name = elaborated->get_first_child(node);
      EXPECT_EQ(elaborated->get_name(name), "clock");
      const auto bound = Dlop::from_pyrope(elaborated->get_name(elaborated->get_sibling_next(name)));
      ASSERT_TRUE(static_cast<bool>(bound));
      EXPECT_EQ(bound->to_decimal_string(), "254");
      typed_index = true;
    }
  }
  EXPECT_TRUE(folded);
  EXPECT_TRUE(typed_index);
  const auto bindings = test_dut_bindings(*elaborated);
  ASSERT_TRUE(bindings.has_value()) << bindings.error().message;
  ASSERT_EQ(bindings->size(), 1);
  EXPECT_EQ(bindings->front().artifact, "device_model");
  EXPECT_EQ(bindings->front().observed_fields, (std::vector<std::string>{"in", "out"}));

  auto tmp = (std::filesystem::temp_directory_path() / "lhd-tb.XXXXXX").string();
  ASSERT_NE(::mkdtemp(tmp.data()), nullptr);
  const auto remove_tmp = [](const std::string* path) { std::filesystem::remove_all(*path); };
  auto cleanup = std::unique_ptr<const std::string, decltype(remove_tmp)>(&tmp, remove_tmp);

  Dut dut;
  dut.stem = "device";
  dut.module = "device_model";
  dut.words = 3;
  dut.gate_word = 2;
  dut.gate_bits = 1;
  dut.edge = {"test_kernel"};
  Dut_field input_field;
  input_field.name = "in";
  input_field.bits = 8;
  input_field.marks = {0};
  Dut_field output_field;
  output_field.name = "out";
  output_field.bits = 8;
  output_field.word = 1;
  output_field.kind = Dut_field::output;
  dut.fields = {input_field, output_field};

  Module_gen kernel(false);
  auto* type = llvm::FunctionType::get(kernel.void_, {kernel.ptr_, kernel.ptr_}, false);
  auto* fn = llvm::Function::Create(type, llvm::Function::ExternalLinkage, "test_kernel", kernel.mod());
  kernel.b().SetInsertPoint(llvm::BasicBlock::Create(kernel.ctx(), "entry", fn));
  auto* state_ptr = fn->getArg(0);
  auto* out = kernel.b().CreateConstGEP1_64(kernel.i64_, state_ptr, 1);
  auto* in = kernel.b().CreateLoad(kernel.i64_, state_ptr);
  kernel.b().CreateStore(kernel.b().CreateAdd(in, llvm::ConstantInt::get(kernel.i64_, 1)), out);
  kernel.b().CreateRetVoid();
  std::string error;
  ASSERT_TRUE(emit_object(kernel.mod(), tmp + "/kernel.o", error, false, std::nullopt)) << error;

  const std::array roots{elaborated};
  const auto result = emit_elaborated({.roots = roots, .duts = std::span(&dut, 1), .directory = tmp, .cache_salt = std::nullopt, .emit_trace = true});
  ASSERT_TRUE(result.has_value()) << result.error().message;
  ASSERT_TRUE(std::filesystem::exists(std::filesystem::path(tmp) / prp_tb::kManifest));

  Native_objects jit;
  ASSERT_TRUE(jit.load(tmp + "/kernel.o", error)) << error;
  ASSERT_TRUE(jit.load(tmp + "/drv.tb.o", error)) << error;
  const auto symbol = jit.lookup("tb_0", error);
  ASSERT_NE(symbol, nullptr) << error;
  using Test_function = int64_t (*)(prp_tb::Rt*, uint64_t*, const uint64_t*);
  const auto test = reinterpret_cast<Test_function>(reinterpret_cast<void*>(symbol));

  std::array<uint64_t, 4> state{255, 0, 0, 0};
  struct Run {
    unsigned assertions = 0;
    unsigned prints = 0;
    unsigned traces = 0;
    unsigned steps = 0;
    std::array<int64_t, 16> frame{};
    std::array<uint64_t, 4> state{};
    int64_t cycle = -1;
    int64_t statement = -1;
    int64_t period = 0;
    int64_t tick = 0;
  } run;
  std::array<int64_t, 16> frame{};
  prp_tb::Rt rt{};
  rt.user = &run;
  rt.cycle = rt.resume = rt.resume_stmt = -1;
  rt.frame = frame.data();
  rt.loop_budget = 15;
  rt.stop_period = std::numeric_limits<int64_t>::max();
  rt.assert_fail = [](prp_tb::Rt* runtime, uint32_t, int64_t, const uint64_t*, const uint64_t*) { ++static_cast<Run*>(runtime->user)->assertions; };
  rt.str = [](prp_tb::Rt*, uint32_t site, const uint64_t* words) -> int64_t {
    EXPECT_EQ(site, 0);
    return static_cast<int64_t>(words[0] + 1);
  };
  rt.print = [](prp_tb::Rt* runtime, uint32_t site, const uint64_t* words) {
    EXPECT_EQ(site, 0);
    EXPECT_TRUE(words[0] == 6 || words[0] == 1);
    ++static_cast<Run*>(runtime->user)->prints;
  };
  rt.checkpoint = [](prp_tb::Rt* runtime, uint64_t* current, int64_t cycle, int64_t statement) {
    if (cycle == 2) {
      auto& capture = *static_cast<Run*>(runtime->user);
      std::copy_n(runtime->frame, capture.frame.size(), capture.frame.begin());
      std::copy_n(current, capture.state.size(), capture.state.begin());
      capture.cycle = cycle;
      capture.statement = statement;
      capture.period = runtime->period;
      capture.tick = runtime->tick_index;
    }
  };
  rt.step_done = [](prp_tb::Rt* runtime, const uint64_t* current) {
    EXPECT_EQ(current[1], current[0] + 1);
    ++static_cast<Run*>(runtime->user)->steps;
  };
  const std::array<uint64_t, 2> matched{5, 1};
  const std::array<uint64_t, 2> override_value{0, 1};
  EXPECT_EQ(test(&rt, state.data(), matched.data()), 0);
  EXPECT_EQ(rt.period, 15);
  EXPECT_EQ(std::exchange(rt.loop_budget, 15), 0);
  EXPECT_EQ(std::exchange(run.steps, 0U), 15U);
  EXPECT_EQ(state[1], 5);
  ASSERT_EQ(run.cycle, 2);
  auto restarted = rt;
  restarted.resume = run.cycle;
  restarted.resume_stmt = run.statement;
  restarted.period = run.period;
  restarted.tick_index = run.tick;
  restarted.frame = run.frame.data();
  restarted.checkpoint = nullptr;
  auto saved = run.state;
  EXPECT_EQ(test(&restarted, saved.data(), matched.data()), 0);
  EXPECT_EQ(restarted.period, rt.period);
  EXPECT_EQ(std::exchange(run.steps, 0U), 9U);
  EXPECT_EQ(saved, state);
  auto spaced = rt;
  spaced.cycle = -1;
  spaced.period = 0;
  spaced.checkpoint = [](prp_tb::Rt* runtime, uint64_t*, int64_t, int64_t) { runtime->ckpt_left = 2; };
  std::array<uint64_t, 4> again{255, 0, 0, 0};
  EXPECT_EQ(test(&spaced, again.data(), matched.data()), 0);
  EXPECT_EQ(again, state);
  EXPECT_EQ(std::exchange(run.steps, 0U), 6U);
  auto stopped = rt;
  stopped.cycle = -1;
  stopped.period = 0;
  stopped.checkpoint = [](prp_tb::Rt* runtime, uint64_t*, int64_t cycle, int64_t) { runtime->loop_budget = cycle == 2 ? -1 : 15; };
  std::array<uint64_t, 4> partial{255, 0, 0, 0};
  EXPECT_EQ(test(&stopped, partial.data(), matched.data()), 0);
  EXPECT_EQ(stopped.period, 6);
  EXPECT_EQ(partial[1], 2);
  EXPECT_EQ(std::exchange(run.steps, 0U), 6U);
  auto limited = rt;
  limited.cycle = -1;
  limited.period = 0;
  limited.loop_budget = 4;
  std::array<uint64_t, 4> first{255, 0, 0, 0};
  EXPECT_EQ(test(&limited, first.data(), matched.data()), 0);
  EXPECT_EQ(limited.period, 4);
  EXPECT_EQ(std::exchange(run.steps, 0U), 4U);
  auto failed = rt;  // a failure lets the test take three steps in all
  failed.cycle = -1;
  failed.period = 0;
  failed.stop_period = 3;
  std::array<uint64_t, 4> third{255, 0, 0, 0};
  EXPECT_EQ(test(&failed, third.data(), matched.data()), 0);
  EXPECT_EQ(failed.period, 3);
  EXPECT_EQ(failed.stop_period, prp_tb::kStopped);
  EXPECT_EQ(run.steps, 3U);
  rt.step_done = nullptr;
  rt.period = 0;
  state = {};
  EXPECT_EQ(test(&rt, state.data(), override_value.data()), 1);
  EXPECT_EQ(rt.period, 0);
  EXPECT_EQ(run.assertions, 1);
  EXPECT_EQ(run.prints, 4);

  Native_objects tracer;
  ASSERT_TRUE(tracer.load(tmp + "/kernel.o", error)) << error;
  ASSERT_TRUE(tracer.load(tmp + "/drv.tb.trace.o", error)) << error;
  const auto trace_symbol = tracer.lookup("tb_0", error);
  ASSERT_NE(trace_symbol, nullptr) << error;
  const auto trace = reinterpret_cast<Test_function>(reinterpret_cast<void*>(trace_symbol));
  rt.cycle = -1;
  rt.trace = [](prp_tb::Rt* runtime, uint64_t*, uint32_t before) {
    auto& calls = static_cast<Run*>(runtime->user)->traces;
    ++calls;
    if (before && calls == 3) {
      runtime->stop = 1;
    }
  };
  state = {255, 0, 0, 0};
  EXPECT_EQ(trace(&rt, state.data(), matched.data()), 0);
  EXPECT_EQ(rt.period, 1);
  EXPECT_EQ(run.traces, 3);
}

}  // namespace
}  // namespace livehd::sim::tb_llvm
