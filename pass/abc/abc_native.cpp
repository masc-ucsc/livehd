// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "abc_native.hpp"

#include <format>
#include <vector>

#include "abc_backend.hpp"
#include "abc_lnet.hpp"
#include "diag.hpp"
#include "tmap_backend.hpp"
#include "tmap_salt.hpp"

// clang-format off
extern "C" {
#include "base/abc/abc.h"
#include "base/main/main.h"
#include "base/cmd/cmd.h"
}
// clang-format on

namespace livehd::abc {
namespace {
// One frame per cache miss. These AIG transformations preserve the CI and CO
// order, including every register. No ABC Liberty reader or cell mapper runs.
struct Frame {
  Abc_Frame_t* previous = Abc_FrameReadGlobalFrame();
  Abc_Frame_t* frame = Abc_FrameCreate();
  ~Frame() {
    if (frame) {
      Abc_FrameLeave(previous);
      Abc_FrameDestroy(frame);
    }
  }
};

synth::Region_rewrite rewrite(const synth::Lnet& raw, const synth::Region_ctx& ctx, const std::string& pre) {
  using synth::Lnet;
  const auto reject = [&](const char* why) {
    livehd::diag::err("pass.abc", "abc-native", "unsupported").msg("ABC to native mapping of '{}': {}", ctx.rb.module_name, why).fatal();
    synth::Region_rewrite result;
    result.map = synth::Region_rewrite::Map::refused;
    return result;
  };
  if (ctx.flow && !ctx.flow->empty()) {
    return reject("custom ABC command sequences require pass.abc.tmap=abc");
  }
  Frame scope;
  if (!scope.frame) {
    return reject("cannot allocate an ABC frame");
  }
  Abc_FrameEnter(scope.frame);
  auto* ntk = static_cast<Abc_Ntk_t*>(lnet_to_abc(raw, ctx.rb.module_name));
  Abc_NtkFinalizeRead(ntk);
  auto* logic = Abc_NtkCheck(ntk) ? Abc_NtkToLogic(ntk) : nullptr;
  Abc_NtkDelete(ntk);
  if (!logic) {
    return reject("invalid input network");
  }
  Abc_FrameReplaceCurrentNetwork(scope.frame, logic);
  const auto& steps = ctx.pre ? *ctx.pre : pre;
  if (!steps.empty()) {
    install_abc_aliases(scope.frame);
  }
  const auto flow = with_abc_pre(steps.find('&') == std::string::npos ? "strash; balance; rewrite; balance; rewrite -z; balance; strash"
                                                                    : "strash; &get -n; &put; strash; balance; rewrite; balance; rewrite -z; balance; strash",
                                 steps);
  if (Cmd_CommandExecute(scope.frame, flow.c_str())) {
    return reject("AIG optimization failed");
  }
  auto* aig = Abc_FrameReadNtk(scope.frame);
  if (!aig || !Abc_NtkIsStrash(aig) || static_cast<size_t>(Abc_NtkPiNum(aig)) != raw.inputs().size()
      || static_cast<size_t>(Abc_NtkPoNum(aig)) != raw.outputs().size() || static_cast<size_t>(Abc_NtkLatchNum(aig)) != raw.latches().size()) {
    return reject("ABC changed the region boundary");
  }

  synth::Region_rewrite result;
  result.map = synth::Region_rewrite::Map::tmap;
  auto& net = result.logic;
  std::vector<synth::Lid> ids(Abc_NtkObjNumMax(aig), Lnet::kNone);
  ids[Abc_ObjId(Abc_AigConst1(aig))] = net.add_constant(true);
  int ci = 0;
  for (const auto& input : raw.inputs()) {
    ids[Abc_ObjId(Abc_NtkCi(aig, ci++))] = net.add_input(input.name);
  }
  for (const auto& latch : raw.latches()) {
    ids[Abc_ObjId(Abc_NtkCi(aig, ci++))] = net.latch(net.add_latch(latch.name, latch.init)).q;
  }
  // The final strash rebuilds in topological order. Fold complemented input
  // edges into the two-variable truth table. Share inverted CO drivers.
  Abc_Obj_t* node;
  int i;
  Abc_NtkForEachNode(aig, node, i) {
    const auto a = ids[Abc_ObjFaninId0(node)], b = ids[Abc_ObjFaninId1(node)];
    if (a == Lnet::kNone || b == Lnet::kNone) {
      return reject("AIG fanin missing");
    }
    const auto bit = (Abc_ObjFaninC0(node) ? 0 : 1) | (Abc_ObjFaninC1(node) ? 0 : 2);
    ids[Abc_ObjId(node)] = net.add_lut({a, b}, 0x1111111111111111ULL << bit);
  }
  std::vector<synth::Lid> inverted(ids.size(), Lnet::kNone);
  Abc_NtkForEachCo(aig, node, i) {
    const auto id = Abc_ObjFaninId0(node);
    auto driver = ids[id];
    if (driver == Lnet::kNone) {
      return reject("AIG output missing");
    }
    if (Abc_ObjFaninC0(node)) {
      if (inverted[id] == Lnet::kNone) {
        inverted[id] = net.add_lut({driver}, Lnet::kNot);
      }
      driver = inverted[id];
    }
    if (static_cast<size_t>(i) < raw.outputs().size()) {
      net.add_output(driver, raw.outputs()[i].name);
    } else {
      net.set_latch_input(static_cast<uint32_t>(i - raw.outputs().size()), driver);
    }
  }
  return result;
}
}  // namespace

std::unique_ptr<synth::Region_backend> native_cover(Map_options& options, unsigned wire_cost, bool peephole) {
  tmap::Backend_options native;
  static_cast<synth::Driver_options&>(native) = options;
  native.max_fanout = options.max_fanout;
  native.wire_cost = wire_cost;
  native.peephole = peephole;
  options.region_hook = [pre = options.pre](const auto& net, const auto& ctx) { return rewrite(net, ctx, pre); };
  options.region_hook_recipe = std::format("abc-aig/native-{:016x}/{}/pre={}", tmap::kTmapSrcSalt, tmap::Tmap_backend::recipe(native), options.pre);
  return std::make_unique<tmap::Tmap_backend>(native);
}
}  // namespace livehd::abc
