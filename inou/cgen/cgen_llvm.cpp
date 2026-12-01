// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cgen_llvm.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "cgen_salt.hpp"
#include "debug_env.hpp"
#include "file_output.hpp"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassInstrumentation.h"
#include "llvm/IR/PassTimingInfo.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/Pass.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/Transforms/IPO/AlwaysInliner.h"
#include "llvm/Transforms/IPO/GlobalDCE.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/Sink.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/LowerMemIntrinsics.h"
#include "sim_llvm_target.hpp"

namespace {

// LHD_LLVM_TIME_PASSES enables pass/analysis timers for the embedded LLVM.
// LHD_LLVM_TIME_PASSES_DIR optionally saves one report per kernel or host
// module; this survives lhd discarding successful host-build stderr.
class Llvm_pass_profile {
  bool                                  enabled_ = livehd::debug::env<"LHD_LLVM_TIME_PASSES">() != nullptr;
  std::string_view                      stage_;
  std::string_view                      path_;
  llvm::PassInstrumentationCallbacks    callbacks_;
  llvm::TimePassesHandler               timers_{enabled_};
  std::unique_ptr<llvm::raw_fd_ostream> report_;
  using Clock = std::chrono::steady_clock;
  Clock::time_point                                started_;
  Clock::time_point                                marked_;
  std::vector<std::pair<std::string_view, double>> phases_;

public:
  Llvm_pass_profile(std::string_view stage, std::string_view path) : stage_(stage), path_(path) {
    if (enabled_) {
      started_ = marked_        = Clock::now();
      llvm::TimePassesIsEnabled = true;
      llvm::EnableStatistics();
      if (const char* directory = livehd::debug::env<"LHD_LLVM_TIME_PASSES_DIR">()) {
        const auto      filename = std::filesystem::path(directory)
                                   / (std::filesystem::path(path).filename().string() + "." + std::string(stage) + ".log");
        std::error_code ec;
        report_ = std::make_unique<llvm::raw_fd_ostream>(filename.string(), ec);
        if (ec) {
          llvm::errs() << "LLVM timing report: " << ec.message() << '\n';
          report_.reset();
        }
      }
      timers_.setOutStream(report_ ? *report_ : llvm::errs());
      timers_.registerCallbacks(callbacks_);
    }
  }

  ~Llvm_pass_profile() {
    if (enabled_) {
      auto& out = report_ ? *report_ : llvm::errs();
      out << "LHD LLVM TIMING " << stage_ << " " << path_ << '\n';
      out << "LHD LLVM ELAPSED " << std::chrono::duration<double>(Clock::now() - started_).count() << '\n';
      for (const auto& [name, seconds] : phases_) {
        out << "LHD LLVM PHASE " << name << " " << seconds << '\n';
      }
      timers_.print();
      llvm::reportAndResetTimings(&out);
    }
  }

  llvm::PassInstrumentationCallbacks* callbacks() { return enabled_ ? &callbacks_ : nullptr; }

  void mark(std::string_view name) {
    if (enabled_) {
      const auto now = Clock::now();
      phases_.emplace_back(name, std::chrono::duration<double>(now - marked_).count());
      marked_ = now;
    }
  }
};

// Recover a slice only through operations that preserve every requested bit.
// The same representation lets concat join adjacent lanes and lets scalar mux
// instances share one word select after hierarchy has been expanded.
struct Integer_slice {
  llvm::Value* source;
  uint32_t     lo;
  uint32_t     width;
};

Integer_slice integer_slice(llvm::Value* source, uint32_t width) {
  uint32_t lo = 0;
  // Only peel operations that preserve the requested bits. In particular,
  // do not turn an extension's high zero/sign bits into bits of its source.
  while (true) {
    // Shift lowering retains an explicit oversized-count select until the
    // optimization pipeline, even when its predicate is already constant.
    if (auto* select = llvm::dyn_cast<llvm::SelectInst>(source)) {
      if (auto* condition = llvm::dyn_cast<llvm::ConstantInt>(select->getCondition())) {
        source = condition->isZero() ? select->getFalseValue() : select->getTrueValue();
        continue;
      }
    }
    if (auto* cast = llvm::dyn_cast<llvm::CastInst>(source)) {
      if ((cast->getOpcode() == llvm::Instruction::Trunc || cast->getOpcode() == llvm::Instruction::ZExt
           || cast->getOpcode() == llvm::Instruction::SExt)
          && uint64_t{lo} + width <= cast->getOperand(0)->getType()->getIntegerBitWidth()) {
        source = cast->getOperand(0);
        continue;
      }
    }
    if (auto* shift = llvm::dyn_cast<llvm::BinaryOperator>(source); shift && shift->getOpcode() == llvm::Instruction::LShr) {
      if (auto* amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1))) {
        const auto bits = amount->getValue().getLimitedValue();
        if (bits < source->getType()->getIntegerBitWidth()
            && uint64_t{lo} + width + bits <= source->getType()->getIntegerBitWidth()) {
          lo     += static_cast<uint32_t>(bits);
          source  = shift->getOperand(0);
          continue;
        }
      }
    }
    break;
  }
  return {source, lo, width};
}

constexpr size_t word_count(uint32_t width) { return (static_cast<size_t>(width) + 63) / 64; }

std::vector<uint32_t> widths_of(const std::vector<std::pair<uint32_t, bool>>& types) {
  std::vector<uint32_t> widths;
  widths.reserve(types.size());
  for (const auto& [width, unsign] : types) {
    (void)unsign;
    widths.push_back(width);
  }
  return widths;
}

// Native full unroll of an embedded rolled loop (Cgen_llvm::inline_loop).
// Loops stay rolled (user ruling 2026-11-07): unrolling wins on small tests,
// but on large ones the replicated code saturates the instruction cache and
// the branch predictors. Only an INNERMOST loop (its body embeds no loop) may
// unroll, and only while the replicated body stays within this many compute
// instructions (see unroll_cost): a short per-bit loop whose lane index folds
// to fixed positions. An outer loop never unrolls, whatever its size.
constexpr uint64_t            kUnrollBudget       = 1024;
constexpr uint64_t            kUnrollMaxTrips     = 64;
// All unrolls of one kernel together add at most this many compute
// instructions, so a color holding many loop sites cannot grow into one
// enormous function.
constexpr uint64_t            kUnrollKernelBudget = 4096;
// Instructions that the full unrolls pending in a function still add: a
// sealed body carries it in its bitcode, so an enclosing loop sizes its own
// unroll with the inner loops already expanded.
constexpr llvm::StringLiteral kUnrolledExtra      = "lhd-unrolled-extra";

// The instructions a trip of `function` costs once inlined into a loop: its
// arithmetic, compares, selects and control. Loads, stores and address
// arithmetic are the sealed body's packed-word ABI, which inlining and SROA
// remove (a 512-bit operand alone is a dozen of them), and casts are free.
uint64_t unroll_cost(const llvm::Function& function) {
  uint64_t cost = 0;
  for (const auto& block : function) {
    for (const auto& instruction : block) {
      if (!llvm::isa<llvm::LoadInst>(instruction) && !llvm::isa<llvm::StoreInst>(instruction)
          && !llvm::isa<llvm::GetElementPtrInst>(instruction) && !llvm::isa<llvm::CastInst>(instruction)
          && !llvm::isa<llvm::FreezeInst>(instruction)) {
        ++cost;
      }
    }
  }
  return cost;
}

// A loop backedge anywhere in `function` (a rolled inner loop, or one the
// sealed body embeds): `function` is then the body of an OUTER loop.
bool has_loop(const llvm::Function& function) {
  for (const auto& block : function) {
    if (const auto* terminator = block.getTerminator(); terminator && terminator->getMetadata(llvm::LLVMContext::MD_loop)) {
      return true;
    }
  }
  return false;
}

uint64_t unrolled_extra(const llvm::Function& function) {
  uint64_t   extra = 0;
  const auto attr  = function.getFnAttribute(kUnrolledExtra);
  if (!attr.isStringAttribute() || attr.getValueAsString().getAsInteger(10, extra)) {
    return 0;
  }
  return extra;
}

llvm::Value* cast_integer(llvm::IRBuilder<>& builder, llvm::Value* value, unsigned width, bool source_unsigned) {
  const unsigned source_width = value->getType()->getIntegerBitWidth();
  if (source_width == width) {
    return value;
  }
  auto* type = builder.getIntNTy(width);
  if (source_width > width) {
    return builder.CreateTrunc(value, type);
  }
  // LLVM's DAGCombiner::CombineZExtLogicopShiftLoad rewrites zext(and/or(shift(load, c), k)) by
  // reusing the narrow shift's amount operand, which is i8 on x86. A destination wider than 256
  // bits needs a 9+ bit amount, so assertion-enabled LLVM (-c dbg) aborts with "Invalid use of
  // small shift amount with oversized value". Freezing the non-constant operand hides the
  // logic-op/shift/load shape from that combine; the value is a defined memory word, so freeze
  // is an identity here.
  if (width > 256 && !llvm::isa<llvm::Constant>(value)) {
    value = builder.CreateFreeze(value);
  }
  return source_unsigned ? builder.CreateZExt(value, type) : builder.CreateSExt(value, type);
}

// Conditional regions (README "Conditional regions in LLVM kernels"). A color
// kernel is fully if-converted: every Mux is a `select`, so both arms of every
// `if`/`case` in the design are computed every cycle (picorv32's largest
// kernel: 841 selects, no branch; Verilator runs only the taken path). This
// rebuilds the branches after optimization:
//
//  * an instruction belongs to arm (group, side) when every user is a select
//    of that group with the instruction on that side, or another instruction
//    of the same arm -- its whole value is dead when the other side is taken;
//  * a group is selects on the SAME condition value (GVN already merged
//    equal conditions), so several outputs updated under one `if` share ONE
//    branch (fusion), as long as no user of an earlier select of the group
//    precedes its last select;
//  * a group whose arms hold at least `min_cost` instructions of real work
//    (selects, casts and freezes are free) becomes if/else blocks holding
//    the arms, and its selects become phis.
//
// Only side-effect-free, non-memory instructions move: a load or call stays
// where it is (sinking a load past a store could change the value it reads).
// The new blocks are processed again, so an `elif` chain becomes nested
// branches. Returns the number of regions made.
// Opt-in (LHD_SIM_LLVM_SHRINK=1): measured neutral on AArch64, whose Hybrid
// DAG scheduler and pressure-tracking machine scheduler reorder each block
// anyway (picorv32: 2160 vs 2156 spill accesses, same time).
// Rematerialization distance (instructions); 0 disables. Opt-in:
// LHD_SIM_LLVM_REMAT_DIST=<n> (32 is a good value). Measured neutral on
// picorv32: it traded spill reloads (928 -> 569) for owner-table reloads
// (97 -> 454) at the same time.
unsigned remat_distance() {
  const char* dist = livehd::debug::env<"LHD_SIM_LLVM_REMAT_DIST">();
  return dist == nullptr ? 0u : static_cast<unsigned>(std::strtoul(dist, nullptr, 0));
}

// Rematerialize instead of spill (README "Live ranges in LLVM kernels"). A
// value computed only from invariant loads (an object this kernel never
// writes, the owner table, the packed inputs) through a few cheap operations
// can be recomputed anywhere; keeping one copy live across a large kernel is
// what spilled (picorv32: 306 stack slots). A use more than `distance`
// instructions after the definition (or in another block) gets its own copy
// of the chain right before it; nearby uses share that copy.
unsigned rematerialize_invariant(llvm::Function& function, unsigned distance) {
  constexpr unsigned                               kMaxChain = 8;
  std::unordered_map<const llvm::Value*, unsigned> chain;  // instructions to rebuild; absent = not rematerializable
  const auto                                       cheap = [](const llvm::Instruction& inst) {
    if (llvm::isa<llvm::CastInst>(inst) || llvm::isa<llvm::GetElementPtrInst>(inst) || llvm::isa<llvm::FreezeInst>(inst)) {
      return true;
    }
    if (const auto* bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      switch (bin->getOpcode()) {
        case llvm::Instruction::And :
        case llvm::Instruction::Or  :
        case llvm::Instruction::Xor :
        case llvm::Instruction::Shl :
        case llvm::Instruction::LShr:
        case llvm::Instruction::AShr:
        case llvm::Instruction::Add :
        case llvm::Instruction::Sub : return true;
        default                     : return false;
      }
    }
    return llvm::isa<llvm::ICmpInst>(inst);
  };
  const auto remat_cost = [&](const llvm::Value* value) -> std::optional<unsigned> {
    if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::Argument>(value)) {
      return 0u;
    }
    const auto it = chain.find(value);
    return it == chain.end() ? std::nullopt : std::optional<unsigned>(it->second);
  };
  // Classify in program order (definitions precede uses within a block, and
  // blocks are visited in layout order, which dominance follows here).
  for (auto& block : function) {
    for (auto& inst : block) {
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      const bool  root = load != nullptr && load->hasMetadata(llvm::LLVMContext::MD_invariant_load) && !load->isVolatile();
      if (!root && !cheap(inst)) {
        continue;
      }
      unsigned total = 1;
      bool     ok    = true;
      for (const auto& operand : inst.operands()) {
        const auto cost  = remat_cost(operand.get());
        ok               = ok && cost.has_value();
        total           += cost.value_or(0);
      }
      if (ok && total <= kMaxChain) {
        chain[&inst] = total;
      }
    }
  }
  unsigned cloned = 0;
  for (auto& block : function) {
    std::unordered_map<const llvm::Instruction*, size_t> position;
    size_t                                               pos = 0;
    for (auto& inst : block) {
      position[&inst] = pos++;
    }
    // Per original value: the latest copy made in this block, and where.
    std::unordered_map<const llvm::Value*, std::pair<llvm::Value*, size_t>> copies;
    std::function<llvm::Value*(llvm::Value*, llvm::Instruction*, size_t)>   rebuild
        = [&](llvm::Value* value, llvm::Instruction* before, size_t at) -> llvm::Value* {
      auto* inst = llvm::dyn_cast<llvm::Instruction>(value);
      if (inst == nullptr || !chain.contains(inst)) {
        return value;
      }
      if (inst->getParent() == &block && at >= position[inst] && at - position[inst] <= distance) {
        return value;  // the original is close enough
      }
      if (const auto it = copies.find(inst); it != copies.end() && at - it->second.second <= distance) {
        return it->second.first;
      }
      auto* copy = inst->clone();
      for (unsigned i = 0; i < copy->getNumOperands(); ++i) {
        copy->setOperand(i, rebuild(copy->getOperand(i), before, at));
      }
      copy->insertBefore(before->getIterator());
      copies[inst] = {copy, at};
      ++cloned;
      return copy;
    };
    std::vector<llvm::Instruction*> users;
    for (auto& inst : block) {
      users.push_back(&inst);
    }
    for (auto* user : users) {
      if (llvm::isa<llvm::PHINode>(user)) {
        continue;
      }
      const size_t at = position[user];
      for (unsigned i = 0; i < user->getNumOperands(); ++i) {
        auto* operand = llvm::dyn_cast<llvm::Instruction>(user->getOperand(i));
        if (operand == nullptr || !chain.contains(operand) || chain.contains(user)) {
          continue;  // rebuild chains at their consumers, not inside other chains
        }
        if (operand->getParent() == &block && at - position[operand] <= distance) {
          continue;
        }
        user->setOperand(i, rebuild(operand, user, at));
      }
    }
  }
  // Originals whose every use moved to a copy.
  for (bool changed = true; changed;) {
    changed = false;
    for (auto& block : function) {
      for (auto it = block.begin(); it != block.end();) {
        auto& inst = *it++;
        if (chain.contains(&inst) && inst.use_empty() && !inst.isVolatile()) {
          chain.erase(&inst);
          inst.eraseFromParent();
          changed = true;
        }
      }
    }
  }
  return cloned;
}

bool shrink_enabled() { return livehd::debug::env<"LHD_SIM_LLVM_SHRINK">() != nullptr; }

// Debug only: LHD_SIM_LLVM_ARGS="-opt1 -opt2" reaches LLVM's command-line
// options once per process (scheduler/register-allocation experiments).
std::string llvm_debug_args() {
  const char*           args = livehd::debug::env<"LHD_SIM_LLVM_ARGS">();
  static std::once_flag once;
  std::call_once(once, [args] {
    if (args == nullptr) {
      return;
    }
    std::vector<std::string> words{"lhd"};
    std::istringstream       in(args);
    for (std::string word; in >> word;) {
      words.push_back(word);
    }
    std::vector<const char*> argv;
    for (const auto& word : words) {
      argv.push_back(word.c_str());
    }
    llvm::cl::ParseCommandLineOptions(static_cast<int>(argv.size()), argv.data(), "lhd sim LLVM debug options\n");
  });
  return args == nullptr ? std::string{} : std::string{args};
}

// Instruction selection schedules each IR block as one SelectionDAG, and the
// pre-RA list scheduler (ScheduleDAGRRList, source order) scans its ready
// queue per pick: superlinear in the block. A kernel is mostly straight-line
// code, so one block can hold thousands of instructions; when a few select
// conditions are shared across the whole block (CSE'd compares, e.g. after the
// tree aegraph), scheduling it took seconds (boom e1: 9.1 s for one 8.3k
// instruction block, 0.07 s once split; a 2.8k block took 0.19 s). So a block
// longer than kIselBlock * 3/2 is split into fall-through chunks of kIselBlock.
// A chunk boundary has a cost (values crossing it go through registers, not
// one DAG: a 1.6k block cut once grew matched_filter's kernel by 17%), so only
// a block well past where scheduling turns superlinear is cut. Each new
// chunk is address-taken (a private table of blockaddresses), which keeps
// CodeGenPrepare's eliminateFallThrough from merging it back; nothing else in
// the pipeline changes, and a kernel without such a block compiles exactly as
// before. Fall-through edges emit no jump.
constexpr size_t kIselBlock = 4096;
void             split_oversized_blocks(llvm::Module& module) {
  std::vector<llvm::Constant*> anchors;
  for (auto& function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::vector<llvm::BasicBlock*> blocks;
    for (auto& block : function) {
      blocks.push_back(&block);
    }
    for (auto* block : blocks) {
      // BasicBlock::size() walks the list: count once, then track the tail.
      size_t size = block->size();
      while (size > kIselBlock + kIselBlock / 2) {
        auto   at    = block->getFirstNonPHIIt();
        size_t index = static_cast<size_t>(std::distance(block->begin(), at));
        for (; index < kIselBlock && at != block->end(); ++index) {
          ++at;
        }
        if (at == block->end() || at->isTerminator() || at->isEHPad()) {
          break;
        }
        block = llvm::SplitBlock(block, at);  // the tail: every instruction from `at` on
        anchors.push_back(llvm::BlockAddress::get(&function, block));
        size -= index;
      }
    }
  }
  if (!anchors.empty()) {
    auto* type = llvm::ArrayType::get(llvm::PointerType::getUnqual(module.getContext()), anchors.size());
    new llvm::GlobalVariable(module,
                             type,
                             true,
                             llvm::GlobalValue::PrivateLinkage,
                             llvm::ConstantArray::get(type, anchors),
                             "lhd.isel_split");
  }
}

// 0 = disabled.
unsigned branch_min_cost() {
  if (livehd::debug::env<"LHD_SIM_LLVM_NO_BRANCH">() != nullptr) {
    return 0;
  }
  const char* min = livehd::debug::env<"LHD_SIM_LLVM_BRANCH_MIN">();
  return min == nullptr ? 4u : static_cast<unsigned>(std::strtoul(min, nullptr, 0));
}

// The storage object a load/store touches (Impl::scope_storage tags every access of one object with the
// same TBAA node); null for anything else, which the passes below treat as "may be any object".
const llvm::MDNode* storage_object_of(const llvm::Instruction* inst) { return inst->getMetadata(llvm::LLVMContext::MD_tbaa); }

// `select c, load A, load B` (each load used only here, same type) reads both
// objects to keep one. Select the address instead: one load, no branch, no
// merge (a branch around each load left a PHI whose extension no longer folds
// into the load: matched_filter +18%). Each load may move down to the select
// only if nothing between may write its object (one storage tag per object).
unsigned select_load_addresses(llvm::Function& function) {
  unsigned merged = 0;
  for (auto& block : function) {
    std::vector<llvm::SelectInst*> selects;
    for (auto& inst : block) {
      if (auto* select = llvm::dyn_cast<llvm::SelectInst>(&inst);
          select != nullptr && select->getCondition()->getType()->isIntegerTy(1)) {
        selects.push_back(select);
      }
    }
    for (auto* select : selects) {
      auto* a = llvm::dyn_cast<llvm::LoadInst>(select->getTrueValue());
      auto* b = llvm::dyn_cast<llvm::LoadInst>(select->getFalseValue());
      if (a == nullptr || b == nullptr || a == b || !a->isSimple() || !b->isSimple() || !a->hasOneUse() || !b->hasOneUse()
          || a->getParent() != &block || b->getParent() != &block || a->getType() != b->getType()
          || a->getPointerOperandType() != b->getPointerOperandType()) {
        continue;
      }
      const auto safe_to_select = [&](llvm::LoadInst* load) {
        const auto* scope = storage_object_of(load);
        for (auto it = std::next(load->getIterator()); &*it != select; ++it) {
          if (!it->mayWriteToMemory()) {
            continue;
          }
          const auto* other = storage_object_of(&*it);
          if (!llvm::isa<llvm::StoreInst>(&*it) || scope == nullptr || other == nullptr || other == scope) {
            return false;
          }
        }
        return true;
      };
      if (!safe_to_select(a) || !safe_to_select(b)) {
        continue;
      }
      llvm::IRBuilder<> builder(select);
      auto* address = builder.CreateSelect(select->getCondition(), a->getPointerOperand(), b->getPointerOperand(), "addr.sel");
      auto* load    = builder.CreateAlignedLoad(a->getType(), address, std::min(a->getAlign(), b->getAlign()), "load.sel");
      // Either object: keep only what holds for both (a range union).
      if (const auto* ra = a->getMetadata(llvm::LLVMContext::MD_range)) {
        if (const auto* rb = b->getMetadata(llvm::LLVMContext::MD_range)) {
          load->setMetadata(llvm::LLVMContext::MD_range,
                            llvm::MDNode::getMostGenericRange(const_cast<llvm::MDNode*>(ra), const_cast<llvm::MDNode*>(rb)));
        }
      }
      select->replaceAllUsesWith(load);
      select->eraseFromParent();
      a->eraseFromParent();
      b->eraseFromParent();
      ++merged;
    }
  }
  return merged;
}

// Scope-aware sinking after region formation. Splitting a block (an if/else
// region) strands values defined above the branch whose every use is below
// it: a load and its extension then sit in different blocks, so instruction
// selection (per block) cannot fold them, and the value stays live across the
// arms. Move such an instruction to just before its first use when all its uses
// are in one block it dominates. A load moves only if no write that may alias
// it (a call, an untagged write, or a store to its storage object) lies on any
// path between; LLVM's Sink refuses any load followed by any store.
unsigned sink_into_use_blocks(llvm::Function& function) {
  llvm::DominatorTree dom(function);
  // Never into a deeper loop: a value defined before a rolled loop and used in
  // its body is loop-invariant there, and sinking it re-executes it every trip
  // (gemmini's Mesh: the 16-register `aCur` pack, about half of each trip).
  llvm::LoopInfo      loops(dom);
  unsigned            moved        = 0;
  const auto          writes_scope = [](const llvm::Instruction& inst, const llvm::MDNode* scope) {
    if (!inst.mayWriteToMemory()) {
      return false;
    }
    const auto* other = storage_object_of(&inst);
    return !llvm::isa<llvm::StoreInst>(&inst) || scope == nullptr || other == nullptr || other == scope;
  };
  for (bool changed = true; changed;) {
    changed = false;
    for (auto& block : function) {
      for (auto it = block.rbegin(); it != block.rend();) {
        auto& inst = *it++;
        if (inst.isTerminator() || llvm::isa<llvm::PHINode>(inst) || inst.use_empty() || inst.mayHaveSideEffects()) {
          continue;
        }
        const auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst);
        if (inst.mayReadOrWriteMemory() && (load == nullptr || !load->isSimple())) {
          continue;
        }
        llvm::BasicBlock* target = nullptr;
        bool              ok     = true;
        for (const auto* user : inst.users()) {
          const auto* user_inst = llvm::dyn_cast<llvm::Instruction>(user);
          if (user_inst == nullptr || llvm::isa<llvm::PHINode>(user_inst)) {
            ok = false;
            break;
          }
          auto* ub = const_cast<llvm::BasicBlock*>(user_inst->getParent());
          if (target != nullptr && target != ub) {
            ok = false;
            break;
          }
          target = ub;
        }
        if (!ok || target == nullptr || target == &block || !dom.dominates(&block, target)
            || loops.getLoopDepth(target) > loops.getLoopDepth(&block)) {
          continue;
        }
        if (load != nullptr) {
          const auto* scope = storage_object_of(load);
          for (auto rest = std::next(inst.getIterator()); rest != block.end() && ok; ++rest) {
            ok = !writes_scope(*rest, scope);
          }
          // Every block on a path from `block` to `target` (exclusive).
          std::vector<llvm::BasicBlock*>              work(llvm::succ_begin(&block), llvm::succ_end(&block));
          std::unordered_set<const llvm::BasicBlock*> seen;
          while (ok && !work.empty()) {
            auto* bb = work.back();
            work.pop_back();
            if (bb == target || !seen.insert(bb).second) {
              continue;
            }
            if (!dom.dominates(&block, bb)) {
              ok = false;  // a path escapes the region: keep it simple
              break;
            }
            for (const auto& other : *bb) {
              if (writes_scope(other, scope)) {
                ok = false;
                break;
              }
            }
            work.insert(work.end(), llvm::succ_begin(bb), llvm::succ_end(bb));
          }
          // The target's own prefix up to the first use.
          for (auto& other : *target) {
            if (!ok) {
              break;
            }
            if (std::ranges::any_of(inst.users(), [&](const llvm::User* u) { return u == &other; })) {
              break;
            }
            ok = !writes_scope(other, scope);
          }
          if (!ok) {
            continue;
          }
        }
        llvm::Instruction* first = nullptr;
        for (auto& other : *target) {
          if (std::ranges::any_of(inst.users(), [&](const llvm::User* u) { return u == &other; })) {
            first = &other;
            break;
          }
        }
        if (first == nullptr) {
          continue;
        }
        inst.moveBefore(first->getIterator());
        ++moved;
        changed = true;
      }
    }
  }
  return moved;
}

unsigned conditionalize_selects(llvm::Function& function, unsigned min_cost) {
  unsigned regions = 0;
  if (livehd::debug::env<"LHD_SIM_LLVM_NO_ADDR_SELECT">() == nullptr) {
    select_load_addresses(function);
  }
  std::vector<llvm::BasicBlock*> work;
  for (auto& block : function) {
    work.push_back(&block);
  }
  // A simple load is a candidate too: it moves into its arm (later in the
  // block) only if no store or call that may write its object lies between it
  // and the branch (next_write, checked per region below). Kernel storage
  // carries one storage tag per object, so a store to another object does
  // not block it.
  static const bool arm_loads = livehd::debug::env<"LHD_SIM_LLVM_NO_ARM_LOADS">() == nullptr;
  const auto        movable   = [](const llvm::Instruction& inst) {
    if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      return arm_loads && load->isSimple();
    }
    return !inst.isTerminator() && !llvm::isa<llvm::PHINode>(inst) && !llvm::isa<llvm::AllocaInst>(inst)
           && !inst.mayHaveSideEffects() && !inst.mayReadOrWriteMemory();
  };
  const auto scope_of      = [](const llvm::Instruction* inst) { return storage_object_of(inst); };
  const auto scalar_select = [](const llvm::Instruction* inst) -> const llvm::SelectInst* {
    const auto* select = llvm::dyn_cast<llvm::SelectInst>(inst);
    return select != nullptr && select->getCondition()->getType()->isIntegerTy(1) ? select : nullptr;
  };
  while (!work.empty()) {
    auto* block = work.back();
    work.pop_back();
    std::vector<llvm::Instruction*>                      order;
    std::unordered_map<const llvm::Instruction*, size_t> position;
    for (auto& inst : *block) {
      position[&inst] = order.size();
      order.push_back(&inst);
    }
    // Per load: the block position of the first later instruction that may
    // write its object (a call, an unscoped write, or a store of its scope).
    std::unordered_map<const llvm::Instruction*, size_t> next_write;
    {
      std::unordered_map<const llvm::MDNode*, size_t> next_store_of_scope;
      size_t                                          next_barrier = std::numeric_limits<size_t>::max();
      for (size_t k = order.size(); k-- > 0;) {
        auto* inst = order[k];
        if (llvm::isa<llvm::LoadInst>(inst)) {
          const auto* scope = scope_of(inst);
          size_t      limit = next_barrier;
          if (scope == nullptr) {
            for (const auto& [other, at] : next_store_of_scope) {
              limit = std::min(limit, at);
            }
          } else if (const auto it = next_store_of_scope.find(scope); it != next_store_of_scope.end()) {
            limit = std::min(limit, it->second);
          }
          next_write[inst] = limit;
        } else if (inst->mayWriteToMemory()) {
          const auto* scope = scope_of(inst);
          if (llvm::isa<llvm::StoreInst>(inst) && scope != nullptr) {
            next_store_of_scope[scope] = k;
          } else {
            next_barrier = k;
          }
        }
      }
    }
    // 1. Which instructions already sit inside another condition's arm (an
    //    inner select of an elif chain): those are handled after the outer
    //    region moves them into its block.
    using Arm = std::pair<const llvm::Value*, bool>;  // condition, side (true arm)
    std::unordered_map<const llvm::Instruction*, Arm> arm_of_condition;
    const auto                                        user_arm
        = [&](const llvm::Instruction* inst, const llvm::User* user, const auto& arms, const auto& key_of) -> std::optional<Arm> {
      const auto* inst_user = llvm::dyn_cast<llvm::Instruction>(user);
      if (inst_user == nullptr || inst_user->getParent() != block) {
        return std::nullopt;
      }
      if (const auto* select = scalar_select(inst_user); select != nullptr && key_of(select).first != nullptr) {
        const bool on_true  = select->getTrueValue() == inst;
        const bool on_false = select->getFalseValue() == inst;
        if (select->getCondition() == inst || on_true == on_false) {
          return std::nullopt;
        }
        return Arm{key_of(select).first, on_true};
      }
      const auto it = arms.find(inst_user);
      return it == arms.end() ? std::nullopt : std::optional<Arm>(it->second);
    };
    const auto propagate = [&](std::unordered_map<const llvm::Instruction*, Arm>& arms, const auto& key_of) {
      for (auto it = order.rbegin(); it != order.rend(); ++it) {
        auto* inst = *it;
        if (!movable(*inst) || inst->use_empty()) {
          continue;
        }
        std::optional<Arm> agreed;
        bool               ok = true;
        for (const auto* user : inst->users()) {
          const auto arm = user_arm(inst, user, arms, key_of);
          if (!arm || (agreed && *agreed != *arm)) {
            ok = false;
            break;
          }
          agreed = arm;
        }
        if (ok && agreed) {
          arms[inst] = *agreed;
        }
      }
    };
    propagate(arm_of_condition, [](const llvm::SelectInst* select) { return Arm{select->getCondition(), true}; });
    // 2. Groups: top-level selects on one condition, in order, cut where a
    //    user of an earlier member would precede the group's last member.
    struct Group {
      std::vector<llvm::SelectInst*> selects;
      size_t                         first_user = std::numeric_limits<size_t>::max();
    };
    std::vector<Group>                                  groups;
    std::unordered_map<const llvm::Value*, size_t>      open_group;
    std::unordered_map<const llvm::SelectInst*, size_t> group_of;
    for (auto* inst : order) {
      auto* select = llvm::dyn_cast<llvm::SelectInst>(inst);
      if (select == nullptr || scalar_select(select) == nullptr || arm_of_condition.contains(select)) {
        continue;
      }
      size_t first_user = std::numeric_limits<size_t>::max();
      for (const auto* user : select->users()) {
        const auto* user_inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (user_inst != nullptr && user_inst->getParent() == block) {
          first_user = std::min(first_user, position[user_inst]);
        }
      }
      auto it = open_group.find(select->getCondition());
      if (it == open_group.end() || groups[it->second].first_user <= position[select]) {
        open_group[select->getCondition()] = groups.size();
        groups.push_back({});
        it = open_group.find(select->getCondition());
      }
      auto& group      = groups[it->second];
      group.first_user = std::min(group.first_user, first_user);
      group.selects.push_back(select);
      group_of[select] = it->second;
    }
    // 3. Arms per group (an instruction feeding two groups of one condition
    //    stays outside both). The arm key is the group index.
    std::unordered_map<const llvm::Instruction*, Arm> arm_of_group;
    std::vector<const llvm::Value*>                   group_key(groups.size());
    for (size_t g = 0; g < groups.size(); ++g) {
      group_key[g] = groups[g].selects.front();  // a unique, stable identity per group
    }
    propagate(arm_of_group, [&](const llvm::SelectInst* select) {
      const auto it = group_of.find(select);
      return it == group_of.end() ? Arm{nullptr, true} : Arm{group_key[it->second], true};
    });
    // 4. Make the first profitable group a region; its blocks are revisited.
    for (size_t g = 0; g < groups.size(); ++g) {
      std::vector<llvm::Instruction*>              then_arm, else_arm;
      // A load may join the arm only if nothing writes its object before the
      // branch; whatever then feeds an instruction left outside stays too.
      const size_t                                 at = position[groups[g].selects.back()];
      std::unordered_set<const llvm::Instruction*> in_arm;
      for (auto* inst : order) {
        const auto it = arm_of_group.find(inst);
        if (it != arm_of_group.end() && it->second.first == group_key[g]) {
          const auto nw = next_write.find(inst);
          if (nw == next_write.end() || nw->second > at) {
            in_arm.insert(inst);
          }
        }
      }
      for (bool changed = true; changed;) {
        changed = false;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
          auto* inst = *it;
          if (!in_arm.contains(inst)) {
            continue;
          }
          const bool fed_outside = std::ranges::any_of(inst->users(), [&](const llvm::User* user) {
            const auto* user_inst = llvm::dyn_cast<llvm::Instruction>(user);
            if (user_inst == nullptr || in_arm.contains(user_inst)) {
              return false;
            }
            const auto* select = llvm::dyn_cast<llvm::SelectInst>(user_inst);
            return select == nullptr || !group_of.contains(select) || group_of.at(select) != g;
          });
          if (fed_outside) {
            in_arm.erase(inst);
            changed = true;
          }
        }
      }
      for (auto* inst : order) {
        if (in_arm.contains(inst)) {
          (arm_of_group.at(inst).second ? then_arm : else_arm).push_back(inst);
        }
      }
      // Cost = real work in the arms. Selects (a mux tree only routes values),
      // casts and freezes are free: branching over pure routing buys nothing
      // and costs a branch.
      const auto work_in = [](const std::vector<llvm::Instruction*>& arm) {
        return std::ranges::count_if(arm, [](const llvm::Instruction* inst) {
          return !llvm::isa<llvm::SelectInst>(inst) && !llvm::isa<llvm::CastInst>(inst) && !llvm::isa<llvm::FreezeInst>(inst);
        });
      };
      // A region pays when its arms hold at least `min_cost` real operations
      // (a load counts as one; a lone load pair became one load above).
      if (static_cast<size_t>(work_in(then_arm) + work_in(else_arm)) < min_cost) {
        continue;
      }
      // Splitting the block costs: every value defined above the branch and
      // used below it crosses blocks (instruction selection is per block: a
      // load no longer folds its extension, and the value stays live across
      // the arms). Count them.
      size_t crossing = 0;
      {
        const size_t split = position[groups[g].selects.back()];
        for (size_t k = 0; k < split; ++k) {
          auto* inst = order[k];
          if (in_arm.contains(inst) || inst->getType()->isVoidTy()) {
            continue;
          }
          crossing += std::ranges::any_of(inst->users(), [&](const llvm::User* user) {
            const auto* ui = llvm::dyn_cast<llvm::Instruction>(user);
            return ui != nullptr && ui->getParent() == block && position[ui] > split && !in_arm.contains(ui);
          });
        }
      }
      // One operation of required work per `cross_per_op` crossing values
      // (matched_filter: a 4-op region crossing 254 values cost +12%).
      static const size_t cross_per_op = [] {
        const char* v = livehd::debug::env<"LHD_SIM_LLVM_BRANCH_CROSS">();
        return v == nullptr ? size_t{8} : std::max<size_t>(1, std::strtoul(v, nullptr, 0));
      }();
      const auto arm_work = static_cast<size_t>(work_in(then_arm) + work_in(else_arm));
      if (livehd::debug::env<"LHD_SIM_LLVM_BRANCH_DEBUG">() != nullptr) {
        std::fprintf(stderr, "[region] work=%zu crossing=%zu block=%zu\n", arm_work, crossing, order.size());
      }
      if (arm_work < min_cost + crossing / cross_per_op) {
        continue;
      }
      auto&              group     = groups[g];
      llvm::Instruction* last      = group.selects.back();
      llvm::Instruction* then_term = nullptr;
      llvm::Instruction* else_term = nullptr;
      llvm::SplitBlockAndInsertIfThenElse(group.selects.front()->getCondition(), last->getIterator(), &then_term, &else_term);
      for (auto* inst : then_arm) {
        inst->moveBefore(then_term->getIterator());
      }
      for (auto* inst : else_arm) {
        inst->moveBefore(else_term->getIterator());
      }
      auto*             tail = last->getParent();
      llvm::IRBuilder<> phis(tail, tail->begin());
      for (auto* select : group.selects) {
        // A narrow value whose only use extends it: extend in each arm and
        // merge the wide value, so the extension still folds into a load
        // (a PHI of i8 then sxtb in the join block cost matched_filter +18%).
        auto* ext = select->hasOneUse() ? llvm::dyn_cast<llvm::CastInst>(*select->user_begin()) : nullptr;
        if (ext != nullptr && (llvm::isa<llvm::SExtInst>(ext) || llvm::isa<llvm::ZExtInst>(ext))) {
          llvm::IRBuilder<> on_true(then_term);
          llvm::IRBuilder<> on_false(else_term);
          auto*             t   = on_true.CreateCast(ext->getOpcode(), select->getTrueValue(), ext->getType());
          auto*             f   = on_false.CreateCast(ext->getOpcode(), select->getFalseValue(), ext->getType());
          auto*             phi = phis.CreatePHI(ext->getType(), 2, select->getName() + ".arm");
          phi->addIncoming(t, then_term->getParent());
          phi->addIncoming(f, else_term->getParent());
          ext->replaceAllUsesWith(phi);
          ext->eraseFromParent();
          select->eraseFromParent();
          continue;
        }
        auto* phi = phis.CreatePHI(select->getType(), 2, select->getName() + ".arm");
        phi->addIncoming(select->getTrueValue(), then_term->getParent());
        phi->addIncoming(select->getFalseValue(), else_term->getParent());
        select->replaceAllUsesWith(phi);
        select->eraseFromParent();
      }
      ++regions;
      work.push_back(block);
      work.push_back(then_term->getParent());
      work.push_back(else_term->getParent());
      work.push_back(tail);
      break;
    }
  }
  return regions;
}

// Register-pressure-aware reordering of each block (README "Live ranges in
// LLVM kernels"). A kernel's IR follows the color plan's topological member
// order, which defines many values long before their first use; AArch64's
// DAG/machine schedulers mostly keep the order they are given, and LLVM's
// LiveRangeShrink is an X86-only pass that only hoists an instruction to its
// operands. This list-schedules a block bottom-up to shorten live ranges (the
// sum of live interval lengths, Shobaki et al.'s SLIL cost, greedily): among
// the ready instructions -- every user already placed -- take the one that
// makes the fewest new values live, crediting the value its result stops
// keeping live; ties keep the original order, so a definition sinks to just
// before its first use. Dependences: data uses, and memory order (a load
// stays after the previous store/call, a store/call after every earlier
// memory access). PHIs, allocas and the terminator stay put.
unsigned shrink_live_ranges(llvm::Function& function) {
  unsigned moved = 0;
  for (auto& block : function) {
    std::vector<llvm::Instruction*> body;
    for (auto& inst : block) {
      if (!llvm::isa<llvm::PHINode>(inst) && !llvm::isa<llvm::AllocaInst>(inst) && !inst.isTerminator()) {
        body.push_back(&inst);
      }
    }
    if (body.size() < 8) {
      continue;
    }
    const size_t                                         n = body.size();
    std::unordered_map<const llvm::Instruction*, size_t> index;
    for (size_t i = 0; i < n; ++i) {
      index[body[i]] = i;
    }
    // successors[i]: instructions that must stay AFTER i.
    std::vector<std::vector<size_t>> successors(n);
    std::vector<size_t>              pending(n, 0);  // successors not yet placed (bottom-up readiness)
    const auto                       edge = [&](size_t before, size_t after) {
      successors[before].push_back(after);
      ++pending[before];
    };
    size_t              last_write = n;  // n: none
    std::vector<size_t> reads_since_write;
    for (size_t i = 0; i < n; ++i) {
      auto* inst = body[i];
      for (const auto& operand : inst->operands()) {
        if (const auto* def = llvm::dyn_cast<llvm::Instruction>(operand.get()); def != nullptr && def->getParent() == &block) {
          if (const auto it = index.find(def); it != index.end()) {
            edge(it->second, i);
          }
        }
      }
      const bool writes = inst->mayWriteToMemory() || inst->mayHaveSideEffects();
      const bool reads  = inst->mayReadFromMemory();
      if (writes) {
        if (last_write != n) {
          edge(last_write, i);
        }
        for (const size_t read : reads_since_write) {
          edge(read, i);
        }
        reads_since_write.clear();
        last_write = i;
      } else if (reads) {
        if (last_write != n) {
          edge(last_write, i);
        }
        reads_since_write.push_back(i);
      }
    }
    // Values live below the block's body: used by the terminator, a PHI, or
    // another block.
    std::vector<bool> live(n, false);
    std::vector<int>  users_left(n, 0);  // in-body users not yet placed
    for (size_t i = 0; i < n; ++i) {
      for (const auto* user : body[i]->users()) {
        const auto* user_inst = llvm::dyn_cast<llvm::Instruction>(user);
        const auto  it        = user_inst == nullptr ? index.end() : index.find(user_inst);
        if (it == index.end()) {
          live[i] = true;
        } else {
          ++users_left[i];
        }
      }
    }
    std::vector<size_t> ready;
    for (size_t i = 0; i < n; ++i) {
      if (pending[i] == 0) {
        ready.push_back(i);
      }
    }
    std::vector<std::vector<size_t>> predecessors(n);
    for (size_t i = 0; i < n; ++i) {
      for (const size_t after : successors[i]) {
        predecessors[after].push_back(i);
      }
    }
    std::vector<size_t> bottom_up;
    bottom_up.reserve(n);
    while (!ready.empty()) {
      size_t best       = 0;
      int    best_score = std::numeric_limits<int>::max();
      for (size_t r = 0; r < ready.size(); ++r) {
        const size_t i     = ready[r];
        int          score = live[i] ? -1 : 0;  // placing its definition ends its live range above
        for (const auto& operand : body[i]->operands()) {
          const auto* def = llvm::dyn_cast<llvm::Instruction>(operand.get());
          const auto  it  = def == nullptr ? index.end() : index.find(def);
          if (it != index.end() && !live[it->second]) {
            ++score;  // a new value becomes live from its definition down to here
          }
        }
        if (score < best_score || (score == best_score && i > ready[best])) {
          best       = r;
          best_score = score;
        }
      }
      const size_t i = ready[best];
      ready[best]    = ready.back();
      ready.pop_back();
      bottom_up.push_back(i);
      live[i] = false;
      for (const auto& operand : body[i]->operands()) {
        const auto* def = llvm::dyn_cast<llvm::Instruction>(operand.get());
        if (const auto it = def == nullptr ? index.end() : index.find(def); it != index.end()) {
          live[it->second] = true;
        }
      }
      for (const size_t before : predecessors[i]) {
        if (--pending[before] == 0) {
          ready.push_back(before);
        }
      }
    }
    if (bottom_up.size() != n) {
      continue;  // not a DAG (cannot happen for SSA in one block); keep the order
    }
    auto* anchor = block.getTerminator();
    for (auto it = bottom_up.rbegin(); it != bottom_up.rend(); ++it) {
      body[*it]->moveBefore(anchor->getIterator());  // appended in schedule order, top to bottom
    }
    for (size_t pos = 0; pos < n; ++pos) {
      moved += bottom_up[n - 1 - pos] != pos;
    }
  }
  return moved;
}

// Loop-carried arrays in place. A rolled loop whose body owns a local array
// (Cgen_llvm::array_create) round-trips it through the carry every trip: store
// the whole carry into the array, read/write one entry, load the whole array
// back as the next carry (gemmini's Mesh: 4 x 512-bit plus a dozen narrower
// arrays per trip, each a wide store and a wide reload right after a narrow
// store). When that store is the trip's first access and that load its last,
// memory already holds the carry between trips: store the initial value once
// in the preheader and load the result once at the exit. Likewise a whole
// store of a loop-invariant value (a read-only array view) is hoisted. Only
// arrays that never escape qualify; their lifetime markers are dropped.
unsigned carry_arrays_in_place(llvm::Function& function) {
  if (function.isDeclaration()) {
    return 0;
  }
  llvm::DominatorTree     dom(function);
  llvm::PostDominatorTree pdom(function);
  llvm::LoopInfo          loops(dom);
  if (loops.empty()) {
    return 0;
  }
  const auto&                    layout = function.getParent()->getDataLayout();
  std::vector<llvm::AllocaInst*> allocas;
  for (auto& inst : function.getEntryBlock()) {
    if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst); alloca && alloca->isStaticAlloca()) {
      allocas.push_back(alloca);
    }
  }
  unsigned changed = 0;
  for (auto* alloca : allocas) {
    const auto size = alloca->getAllocationSize(layout);
    if (!size || size->isScalable()) {
      continue;
    }
    std::vector<llvm::Instruction*>   accesses;  // loads and stores of the array
    std::vector<llvm::IntrinsicInst*> lifetimes;
    std::vector<llvm::Value*>         work{alloca};
    bool                              simple = true;
    while (simple && !work.empty()) {
      auto* pointer = work.back();
      work.pop_back();
      for (auto* user : pointer->users()) {
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user); load && load->isSimple()) {
          accesses.push_back(load);
        } else if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user);
                   store && store->isSimple() && store->getValueOperand() != pointer) {
          accesses.push_back(store);
        } else if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
          work.push_back(gep);
        } else if (auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user); intrinsic && intrinsic->isLifetimeStartOrEnd()) {
          lifetimes.push_back(intrinsic);
        } else {
          simple = false;  // escapes (a call, a stored pointer, a select of pointers)
          break;
        }
      }
    }
    if (!simple || accesses.empty()) {
      continue;
    }
    // The smallest loop holding every access (after an inner loop is done,
    // its preheader store and exit load are the enclosing loop's round trip).
    auto* loop = loops.getLoopFor(accesses.front()->getParent());
    while (loop != nullptr && !std::ranges::all_of(accesses, [&](const llvm::Instruction* a) { return loop->contains(a); })) {
      loop = loop->getParentLoop();
    }
    if (loop == nullptr) {
      continue;
    }
    auto* preheader = loop->getLoopPreheader();
    if (preheader == nullptr) {
      continue;
    }
    const auto whole = [&](const llvm::Instruction* inst) {
      const llvm::Value* pointer = nullptr;
      llvm::Type*        type    = nullptr;
      if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        pointer = load->getPointerOperand();
        type    = load->getType();
      } else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        pointer = store->getPointerOperand();
        type    = store->getValueOperand()->getType();
      }
      return pointer == alloca && layout.getTypeStoreSize(type) == size->getFixedValue();
    };
    // The trip's first access: a whole store dominating every other access.
    llvm::StoreInst* first = nullptr;
    for (auto* access : accesses) {
      auto* store = llvm::dyn_cast<llvm::StoreInst>(access);
      if (store != nullptr && whole(store)
          && std::ranges::all_of(accesses, [&](const llvm::Instruction* a) { return a == store || dom.dominates(store, a); })) {
        first = store;
        break;
      }
    }
    if (first == nullptr) {
      continue;
    }
    auto* seed = first->getValueOperand();
    if (loop->isLoopInvariant(seed)) {
      // Read-only view: nothing else writes the array inside the loop.
      if (!std::ranges::all_of(accesses, [&](const llvm::Instruction* a) { return a == first || llvm::isa<llvm::LoadInst>(a); })) {
        continue;
      }
      first->moveBefore(preheader->getTerminator()->getIterator());
    } else {
      // Carried: the seed is a header phi used only here, and its back edge
      // value is a whole load that post-dominates every store (reads may
      // follow it: nothing changes the array after it within the trip).
      auto* phi   = llvm::dyn_cast<llvm::PHINode>(seed);
      auto* latch = loop->getLoopLatch();
      if (phi == nullptr || phi->getParent() != loop->getHeader() || !phi->hasOneUse() || latch == nullptr) {
        continue;
      }
      auto* last = llvm::dyn_cast<llvm::LoadInst>(phi->getIncomingValueForBlock(latch));
      if (last == nullptr || !whole(last) || !loop->contains(last) || !dom.dominates(last->getParent(), latch)
          || !std::ranges::all_of(accesses, [&](const llvm::Instruction* a) {
               return a == last || llvm::isa<llvm::LoadInst>(a) || pdom.dominates(last, a);
             })) {
        continue;
      }
      // Uses past the loop read the array once at the (unique) exit.
      std::vector<llvm::Use*> outside;
      for (auto& use : last->uses()) {
        if (use.getUser() == phi) {
          continue;
        }
        auto* user = llvm::cast<llvm::Instruction>(use.getUser());
        if (!loop->contains(user)) {
          outside.push_back(&use);
        }
      }
      auto* exit = loop->getExitBlock();
      if (!outside.empty()) {
        if (exit == nullptr || exit->getSinglePredecessor() == nullptr) {
          continue;
        }
        const bool dominated = std::ranges::all_of(outside, [&](const llvm::Use* use) {
          const auto* user  = llvm::cast<llvm::Instruction>(use->getUser());
          const auto* where = user->getParent();
          if (const auto* user_phi = llvm::dyn_cast<llvm::PHINode>(user)) {
            where = user_phi->getIncomingBlock(*use);
          }
          return dom.dominates(exit, where);
        });
        if (!dominated) {
          continue;
        }
      }
      llvm::IRBuilder<> before_loop(preheader->getTerminator());
      before_loop.CreateAlignedStore(phi->getIncomingValueForBlock(preheader), alloca, first->getAlign());
      first->eraseFromParent();
      phi->replaceAllUsesWith(llvm::PoisonValue::get(phi->getType()));
      phi->eraseFromParent();
      if (!outside.empty()) {
        llvm::IRBuilder<> at_exit(exit, exit->getFirstInsertionPt());
        auto*             result = at_exit.CreateAlignedLoad(last->getType(), alloca, last->getAlign(), "array.result");
        for (auto* use : outside) {
          use->set(result);
        }
      }
      if (last->use_empty()) {
        last->eraseFromParent();
      }
    }
    for (auto* lifetime : lifetimes) {
      lifetime->eraseFromParent();
    }
    ++changed;
  }
  return changed;
}

// Preserve short-circuit evaluation for absorbing Boolean loop carries. After
// AND reaches false (or OR reaches true), the expensive operand cannot change
// that carry again. Slop exposes this control flow through C++ &&/||, while
// eagerly computed LLVM bitwise operands otherwise keep doing indexed reads.
// This only guards the operand: other outputs and every loop iteration remain.
void short_circuit_loop_carries(llvm::Function& function) {
  std::vector<llvm::BinaryOperator*> candidates;
  for (auto& block : function) {
    for (auto& instruction : block) {
      auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
      if (binary && binary->getType()->isIntegerTy(1)
          && (binary->getOpcode() == llvm::Instruction::And || binary->getOpcode() == llvm::Instruction::Or)) {
        candidates.push_back(binary);
      }
    }
  }
  for (auto* binary : candidates) {
    llvm::PHINode* carry   = nullptr;
    llvm::Value*   operand = nullptr;
    for (unsigned side = 0; side < 2; ++side) {
      auto* phi = llvm::dyn_cast<llvm::PHINode>(binary->getOperand(side));
      if (phi && phi->getNumIncomingValues() == 2 && (phi->getIncomingValue(0) == binary || phi->getIncomingValue(1) == binary)) {
        carry   = phi;
        operand = binary->getOperand(1 - side);
        break;
      }
    }
    if (!carry) {
      continue;
    }
    // Sink only an exclusive, same-block dependence slice. A skipped load must
    // not cross a write; rejecting all intervening writes avoids an alias query.
    std::vector<llvm::Instruction*>     slice;
    llvm::SmallVector<llvm::Value*, 64> work{operand};
    while (!work.empty() && slice.size() < 256) {
      auto* inst = llvm::dyn_cast<llvm::Instruction>(work.pop_back_val());
      if (!inst || !inst->hasOneUse() || inst->getParent() != binary->getParent() || inst->isTerminator()
          || inst->mayHaveSideEffects() || llvm::isa<llvm::PHINode>(inst) || llvm::isa<llvm::AllocaInst>(inst)) {
        continue;
      }
      if (inst->mayReadFromMemory()) {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(inst);
        if (!load || !load->isSimple()) {
          continue;
        }
        bool intervening_write = false;
        for (auto it = std::next(inst->getIterator()); &*it != binary; ++it) {
          intervening_write |= it->mayWriteToMemory();
        }
        if (intervening_write) {
          continue;
        }
      }
      slice.push_back(inst);
      for (auto& input : inst->operands()) {
        work.push_back(input);
      }
    }
    // Keep small operations branchless and bound analysis of very large DAGs.
    if (slice.size() < 8 || !work.empty()) {
      continue;
    }
    std::sort(slice.begin(), slice.end(), [](const auto* a, const auto* b) { return a->comesBefore(b); });
    auto* predecessor = binary->getParent();
    auto* merge       = predecessor->splitBasicBlock(binary->getIterator(), "carry.join");
    auto* evaluate    = llvm::BasicBlock::Create(function.getContext(), "carry.eval", &function, merge);
    auto* branch      = llvm::UncondBrInst::Create(merge, evaluate);
    for (auto* inst : slice) {
      inst->moveBefore(branch->getIterator());
    }
    const bool conjunction = binary->getOpcode() == llvm::Instruction::And;
    predecessor->getTerminator()->eraseFromParent();
    llvm::CondBrInst::Create(carry, conjunction ? evaluate : merge, conjunction ? merge : evaluate, predecessor);
    auto* result = llvm::PHINode::Create(binary->getType(), 2, "carry.result", binary->getIterator());
    result->addIncoming(llvm::ConstantInt::get(binary->getType(), !conjunction), predecessor);
    result->addIncoming(operand, evaluate);
    binary->replaceAllUsesWith(result);
    binary->eraseFromParent();
  }
}

}  // namespace

class Cgen_llvm::Impl {
public:
  struct Output {
    size_t                     index = 0;
    Value                      value;
    llvm::Instruction*         anchor = nullptr;
    // A direct-storage output (add_storage_output): no packed field.
    std::optional<Storage>     dest;
    std::optional<Storage>     compare;
    bool                       report_changed = true;
    std::vector<Change_effect> effects;
    std::optional<Value>       guard;  // publish only while set (add_storage_output)
  };
  struct State_output {
    size_t                  word;
    size_t                  previous_word;
    int                     byte;
    Value                   value;
    std::vector<Dirty_mask> dirty;
  };

  llvm::LLVMContext                                                                               context;
  std::unique_ptr<llvm::Module>                                                                   module;
  llvm::IRBuilder<>                                                                               builder;
  llvm::Function*                                                                                 function      = nullptr;
  llvm::Function*                                                                                 loop_function = nullptr;
  llvm::Value*                                                                                    inputs        = nullptr;
  llvm::Value*                                                                                    outputs       = nullptr;
  llvm::Value*                                                                                    changed       = nullptr;
  llvm::Value*                                                                                    owner         = nullptr;
  std::vector<llvm::Value*>                                                                       values;
  // Values are shared only within the current block: cached selections must
  // dominate every extracted lane, including kernels that contain loop blocks.
  std::map<std::tuple<llvm::BasicBlock*, llvm::Value*, llvm::Value*, llvm::Value*>, llvm::Value*> word_muxes;
  std::map<std::tuple<llvm::BasicBlock*, llvm::Value*, uint32_t, uint32_t>, llvm::Value*>         mux_words;
  std::map<std::tuple<llvm::BasicBlock*, llvm::Value*, uint32_t>, llvm::Value*>                   mux_rotations;
  std::vector<size_t>                                                                             input_word_offsets;
  std::vector<uint32_t>                                                                           input_bits;
  std::vector<bool>                                                                               load_whole_state_word;
  // The packed ABI layout of the inputs (Cgen_llvm::packed_layout); empty for the state ABI.
  std::vector<Packed_field>                                                                       input_fields;
  size_t                                                                                          input_words = 0;
  // Storage-bound inputs (bind_storage_input) have no packed field: the packed
  // layout is computed over the others on first use, after every binding.
  std::vector<std::optional<Storage>>                                                             input_storage;
  bool                                                                                            input_layout_ready = false;
  // Every load/store of a storage object, by owner-table resource: seal()
  // gives each object its own TBAA type, so it aliases no other one.
  std::vector<std::pair<llvm::Instruction*, std::pair<size_t, size_t>>>                           storage_accesses;
  std::vector<std::optional<Value>>                                                               deferred_casts;
  std::vector<uint64_t>                                                                           bound_constants;
  // Every resize() still waiting for its first use: a native loop materializes them ahead of its header
  // so no cast first emitted inside a body is reused where the body does not dominate.
  std::vector<Value>                                                                              pending_resizes;
  struct Loop_frame {
    llvm::BasicBlock*           header  = nullptr;
    llvm::BasicBlock*           done    = nullptr;
    llvm::PHINode*              ordinal = nullptr;
    std::vector<llvm::PHINode*> phis;
    std::vector<Value>          values;  // the carry phis as Values
    uint64_t                    count     = 0;
    bool                        has_inner = false;
  };
  std::vector<Loop_frame> loop_frames;

  // The low bits of `v` known to be zero, for choosing an aligned lane access. A loop that is still
  // being emitted has phis holding only their entry value (the back edge is added by loop_end), so
  // computeKnownBits would call `ordinal * 34` all zeros and an unaligned lane one word wide, losing
  // every bit past the first word (a 34-bit lane at bit 102 of a 170-bit value read 26 bits). A
  // value whose operands reach such a phi is not trusted: nothing is known about it.
  unsigned known_trailing_zeros(llvm::Value* v) const {
    if (!loop_frames.empty()) {
      llvm::SmallPtrSet<const llvm::Value*, 8> open;
      for (const auto& f : loop_frames) {
        open.insert(f.ordinal);
        for (const auto* phi : f.phis) {
          open.insert(phi);
        }
      }
      llvm::SmallPtrSet<const llvm::Value*, 32> seen;
      std::vector<const llvm::Value*>           work{v};
      while (!work.empty()) {
        const auto* cur = work.back();
        work.pop_back();
        if (open.contains(cur)) {
          return 0;
        }
        const auto* inst = llvm::dyn_cast<llvm::Instruction>(cur);
        if (inst == nullptr || !seen.insert(cur).second) {
          continue;
        }
        if (seen.size() > 256 || llvm::isa<llvm::PHINode>(inst)) {
          return 0;  // too deep to tell, or a phi of a loop closed earlier that may still lead to one
        }
        for (const auto& op : inst->operands()) {
          work.push_back(op.get());
        }
      }
    }
    return llvm::computeKnownBits(v, module->getDataLayout()).countMinTrailingZeros();
  }
  std::map<size_t, uint64_t>             speculations;   // input id -> inactive value (speculate_input)
  std::map<size_t, llvm::WeakTrackingVH> input_handles;  // materialized inputs (null once erased)
  std::vector<std::pair<uint32_t, bool>> input_types;
  std::vector<Output>                    output_values;
  std::string                            error;
  std::string                            binding_digest;  // cache key available before rebuilding a bound module
  std::string                            cache_path;
  bool*                                  cache_reused = nullptr;
  std::optional<bool>                    sealed_changed;
  bool                                   scalar_abi   = false;
  bool                                   state_abi    = false;
  size_t                                 state_words  = 0;
  uint64_t                               unroll_extra = 0;  // see kUnrolledExtra
  std::vector<State_output>              state_outputs;
  struct Guarded_output {
    Value                   guard;
    bool                    when_zero = false;
    size_t                  word      = 0;
    Value                   value;
    std::vector<Dirty_mask> dirty;
  };
  // OR `mask` into state word `word`, right here (inside whatever block the builder is in).
  void or_state_word(size_t word, llvm::Value* mask) {
    auto* ptr = word_ptr(outputs, word);
    auto* old = builder.CreateLoad(builder.getInt64Ty(), ptr);
    builder.CreateStore(builder.CreateOr(old, mask), ptr);
  }
  // Change detection for a set of state stores that set dirty bits. Stores that wake the SAME kernels
  // share one accumulator: `acc |= old ^ new` per store (no compare, no flags), then one test per
  // group. A compare and a select per store was a third more code on a register-heavy design, and
  // hundreds of selects in one block is the instruction scheduler's quadratic case (boom: 1.6 s of
  // LLVM became 4.0 s, 34k cycles/s became 23k).
  // Per dirty-mask group, the change terms of every store in it. They are OR-reduced as a balanced tree
  // (or_tree): a running `acc | diff` per store made a left-deep chain as long as the stores sharing a
  // group (tens of thousands in mixed_soc), and the `icmp ne acc, 0` on it sent LLVM's
  // AggressiveInstCombine (optimizeShiftInOrChain recurses once per chained Or) past the 8 MB stack.
  struct Changes {
    std::map<std::vector<std::pair<size_t, uint64_t>>, std::vector<llvm::Value*>> groups;
  };
  // OR of `terms` (non-empty) as a balanced pairwise tree: depth log2(n), not n.
  llvm::Value* or_tree(std::vector<llvm::Value*> terms) {
    while (terms.size() > 1) {
      std::vector<llvm::Value*> next;
      next.reserve((terms.size() + 1) / 2);
      for (size_t i = 0; i + 1 < terms.size(); i += 2) {
        next.push_back(builder.CreateOr(terms[i], terms[i + 1]));
      }
      if (terms.size() % 2 != 0) {
        next.push_back(terms.back());
      }
      terms = std::move(next);
    }
    return terms.front();
  }
  llvm::Value* spill_ptr(size_t word, int byte) {
    return builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), inputs, word * sizeof(uint64_t) + static_cast<unsigned>(byte));
  }
  // A store made before the kernel ends (an immediate state store) into the `bits` bits of state from bit `bit` of
  // word `word`: every kernel input that reads any of them is loaded first, right here. An input is loaded where it is
  // first used, and a use can come later than the store although the op that reads it came first (a resize or a
  // folded mux is a deferred cast, loaded when its own first user needs it); every later read then sees the value
  // the input had before the store. Its memory no longer holds that value (input_clobbered).
  std::vector<uint8_t>                              input_clobbered;
  std::unordered_map<size_t, std::vector<uint32_t>> inputs_by_word;
  bool                                              inputs_by_word_ready = false;
  void                                              pin_state_inputs(size_t word, unsigned bit, uint64_t bits) {
    if (!state_abi || bits == 0) {
      return;
    }
    if (!inputs_by_word_ready) {
      inputs_by_word_ready = true;
      input_clobbered.assign(input_types.size(), 0);
      for (size_t i = 0; i < input_types.size(); ++i) {
        const size_t first = input_word_offsets[i];
        for (size_t w = first; w < first + word_count(input_types[i].first + input_bits[i]); ++w) {
          inputs_by_word[w].push_back(static_cast<uint32_t>(i));
        }
      }
    }
    const uint64_t begin = uint64_t{word} * 64 + bit;
    const uint64_t end   = begin + bits;
    for (uint64_t w = begin / 64; w < (end + 63) / 64; ++w) {
      const auto it = inputs_by_word.find(static_cast<size_t>(w));
      if (it == inputs_by_word.end()) {
        continue;
      }
      for (const auto i : it->second) {
        const uint64_t in_begin = uint64_t{input_word_offsets[i]} * 64 + input_bits[i];
        if (in_begin < end && begin < in_begin + input_types[i].first) {
          if (values[i] == nullptr) {
            (void)get(Value{i, input_types[i].first, input_types[i].second});
          }
          input_clobbered[i] = 1;
        }
      }
    }
  }
  // Records whether storing `value` will change the `width` bits of state at `word` (the bits past
  // them in the last word are not the value's: whoever wrote them may have sign-extended). Call for
  // every store of the set BEFORE any of them is made.
  void note_change(Changes& changes, size_t word, llvm::Value* value, uint32_t width, const std::vector<Dirty_mask>& dirty,
                   int byte = -1) {
    std::map<size_t, uint64_t> by_word;
    for (const auto& d : dirty) {
      by_word[d.word] |= d.mask;
    }
    auto* old = byte < 0 ? load_packed(inputs, word, width, "state.old")
                         : builder.CreateTruncOrBitCast(
                               builder.CreateLoad(builder.getIntNTy(std::bit_ceil(std::max(8u, width))), spill_ptr(word, byte)),
                               builder.getIntNTy(width));
    llvm::Value* diff = width <= 64 ? builder.CreateXor(old, value) : builder.CreateICmpNE(old, value);
    diff              = builder.CreateZExt(diff, builder.getInt64Ty());
    changes.groups[std::vector<std::pair<size_t, uint64_t>>(by_word.begin(), by_word.end())].push_back(diff);
  }
  // Sets the dirty bits of every group that saw a change. Call after the stores.
  void mark_changes(const Changes& changes) {
    std::map<size_t, std::vector<llvm::Value*>> bits;  // dirty word -> what to OR in
    for (const auto& [masks, terms] : changes.groups) {
      auto* different = builder.CreateICmpNE(or_tree(terms), builder.getInt64(0));
      for (const auto& [word, mask] : masks) {
        bits[word].push_back(builder.CreateSelect(different, builder.getInt64(mask), builder.getInt64(0)));
      }
    }
    for (const auto& [word, sets] : bits) {
      or_state_word(word, or_tree(sets));
    }
  }
  // OR the masks in while `different` (an i1) holds.
  void or_dirty_if(llvm::Value* different, const std::vector<Dirty_mask>& dirty) {
    std::map<size_t, uint64_t> by_word;
    for (const auto& d : dirty) {
      by_word[d.word] |= d.mask;
    }
    for (const auto& [word, mask] : by_word) {
      or_state_word(word, builder.CreateSelect(different, builder.getInt64(mask), builder.getInt64(0)));
    }
  }
  void or_dirty(const std::vector<Dirty_mask>& dirty) {
    std::map<size_t, uint64_t> by_word;
    for (const auto& d : dirty) {
      by_word[d.word] |= d.mask;
    }
    for (const auto& [word, mask] : by_word) {
      or_state_word(word, builder.getInt64(mask));
    }
  }
  std::vector<Guarded_output>             guarded_outputs;
  std::unordered_map<std::string, Memory> memories;

  Impl() : builder(context), state_abi(true) {}

  Impl(std::string_view function_name, const std::vector<std::pair<uint32_t, bool>>& input_desc, bool use_scalar_abi,
       const State_layout* layout = nullptr)
      : module(std::make_unique<llvm::Module>("livehd.sim.color", context))
      , builder(context)
      , input_types(input_desc)
      , scalar_abi(use_scalar_abi)
      , state_abi(layout != nullptr)
      , state_words(layout == nullptr ? 0 : layout->words) {
    auto*                          i64_ptr = llvm::PointerType::getUnqual(context);
    llvm::SmallVector<llvm::Type*> argument_types;
    if (scalar_abi) {
      argument_types.assign(input_types.size(), builder.getInt64Ty());
      argument_types.push_back(i64_ptr);
    } else if (state_abi) {
      argument_types.assign(2, i64_ptr);
    } else {
      argument_types.assign(4, i64_ptr);
    }
    auto* fn_type = llvm::FunctionType::get(scalar_abi ? builder.getInt64Ty() : builder.getVoidTy(), argument_types, false);
    function      = llvm::Function::Create(fn_type, llvm::Function::ExternalLinkage, llvm::StringRef(function_name), *module);
    function->addFnAttr(llvm::Attribute::AlwaysInline);
    auto argument = function->arg_begin();
    if (state_abi) {
      inputs = outputs = &*argument++;
      inputs->setName("state");
    } else if (!scalar_abi) {
      inputs  = &*argument++;
      outputs = &*argument++;
      changed = &*argument++;
      inputs->setName("inputs");
      outputs->setName("outputs");
      changed->setName("changed");
      // The generated caller uses three disjoint packed buffers. Owner points
      // at module storage, not into any of those local buffers.
      for (unsigned index = 0; index < 4; ++index) {
        function->addParamAttr(index, llvm::Attribute::NoAlias);
      }
      function->addParamAttr(0, llvm::Attribute::ReadOnly);
    }
    auto* entry = llvm::BasicBlock::Create(context, "entry", function);
    builder.SetInsertPoint(entry);

    if (layout && layout->combine_lane_loads) {
      // Several lanes of the same state word can share one load. Leave the shifts and masks in IR
      // so LLVM can combine their reads wherever no intervening write changes the underlying word.
      load_whole_state_word.resize(input_types.size());
      std::unordered_map<size_t, size_t> first;
      for (size_t i = 0; i < layout->inputs.size(); ++i) {
        auto [it, added] = first.try_emplace(layout->inputs[i].word, i);
        if (!added) {
          load_whole_state_word[i] = load_whole_state_word[it->second] = true;
        }
      }
    }
    values.reserve(input_types.size());
    deferred_casts.resize(input_types.size());
    input_storage.resize(input_types.size());
    for (size_t i = 0; i < input_types.size(); ++i) {
      const auto [width, unused_unsigned] = input_types[i];
      (void)unused_unsigned;
      if (width == 0) {
        error = "LLVM color inputs must have a non-zero width";
        return;
      }
      // The packed ABI's offsets come later (ensure_input_layout), once the
      // storage bindings are known; the state ABI's are fixed here.
      const auto offset = layout == nullptr ? 0 : layout->inputs[i].word;
      const auto bit    = layout == nullptr ? 0u : layout->inputs[i].bit;
      if (state_abi
          && (bit >= 64 || width > std::numeric_limits<uint32_t>::max() - bit || offset > state_words
              || word_count(width + bit) > state_words - offset)) {
        error = "LLVM state input is outside its allocation";
        return;
      }
      input_word_offsets.push_back(offset);
      input_bits.push_back(bit);
      if (scalar_abi) {
        auto* value = &*argument++;
        value->setName("in");
        values.push_back(cast_integer(builder, value, width, true));
      } else {
        values.push_back(nullptr);  // Materialize at first use, not at kernel entry.
      }
    }
    owner = &*argument;
    owner->setName("owner");
  }

  llvm::Value* load_packed(llvm::Value* base, size_t offset, uint32_t width, llvm::StringRef name) {
    // Packed words are least-significant first. A native little-endian wide
    // load reads that layout directly and keeps packed arrays out of the
    // optimizer's word-by-word shift/OR reconstruction.
    if constexpr (std::endian::native == std::endian::little) {
      if (width > 64) {
        // Load the WHOLE words, then truncate. A `load i70` is undefined LLVM
        // when the bits past bit 69 of its last byte were not written by an
        // i70 store, and packed words of a signed Slop are sign-extended: the
        // garbage reached a later zext (`zext i70 -> i72` set bits 70-71) and a
        // wide `x % d` divided by the wrong divisor (random Verilog sim fuzz vs
        // Icarus/Verilator/slop, 2026-10-09).
        // (A whole-byte width has no padding bits, so it keeps its exact load.)
        auto*      ptr   = builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, offset);
        const auto words = width % 8 == 0 ? width : static_cast<unsigned>(word_count(width) * 64);
        auto* whole = builder.CreateAlignedLoad(builder.getIntNTy(words), ptr, llvm::Align(alignof(uint64_t)), name + ".words");
        return words == width ? whole : builder.CreateTrunc(whole, builder.getIntNTy(width), name + ".bits");
      }
    }
    auto*        type   = builder.getIntNTy(width);
    llvm::Value* result = llvm::ConstantInt::get(type, 0);
    auto*        i64    = builder.getInt64Ty();
    for (size_t word = 0; word < word_count(width); ++word) {
      auto* ptr   = builder.CreateConstInBoundsGEP1_64(i64, base, offset + word);
      auto* chunk = builder.CreateLoad(i64, ptr, name + ".word");
      auto* lane  = cast_integer(builder, chunk, width, true);
      if (word != 0) {
        lane = builder.CreateShl(lane, llvm::ConstantInt::get(type, word * 64));
      }
      result = builder.CreateOr(result, lane, name + ".bits");
    }
    return result;
  }

  void store_packed(llvm::Value* value, llvm::Value* base, size_t offset, uint32_t width) {
    auto* i64 = builder.getInt64Ty();
    if constexpr (std::endian::native == std::endian::little) {
      if (width > 64) {
        auto* ptr    = builder.CreateConstInBoundsGEP1_64(i64, base, offset);
        auto* padded = cast_integer(builder, value, static_cast<unsigned>(word_count(width) * 64), true);
        auto* store  = builder.CreateStore(padded, ptr);
        store->setAlignment(llvm::Align(alignof(uint64_t)));
        return;
      }
    }
    for (size_t word = 0; word < word_count(width); ++word) {
      auto* lane = value;
      if (word != 0) {
        lane = builder.CreateLShr(lane, llvm::ConstantInt::get(value->getType(), word * 64));
      }
      lane      = cast_integer(builder, lane, 64, true);
      auto* ptr = builder.CreateConstInBoundsGEP1_64(i64, base, offset + word);
      builder.CreateStore(lane, ptr);
    }
  }

  // The packed input layout over the inputs that are not storage-bound. Fixed
  // at the first packed access; bind_storage_input refuses after that.
  void ensure_input_layout() {
    if (input_layout_ready || state_abi) {
      input_layout_ready = true;
      return;
    }
    input_layout_ready = true;
    std::vector<uint32_t> widths;
    for (size_t i = 0; i < input_types.size(); ++i) {
      if (!input_storage[i]) {
        widths.push_back(input_types[i].first);
      }
    }
    const auto packed = packed_layout(widths, &input_words);
    input_fields.assign(input_types.size(), Packed_field{});
    size_t next = 0;
    for (size_t i = 0; i < input_types.size(); ++i) {
      if (!input_storage[i]) {
        input_fields[i]       = packed[next++];
        input_word_offsets[i] = input_fields[i].word;
        input_bits[i]         = input_fields[i].bit;
      }
    }
  }
  // Direct storage (Cgen_llvm::Storage): tag word, then value words; native
  // storage is the value alone at its natural width.
  static size_t   storage_words(const Storage& s) { return word_count(s.canonical ? s.width + 1 : s.width); }
  static unsigned native_bits(const Storage& s) {
    return s.width <= 8 ? 8 : s.width <= 16 ? 16 : s.width <= 32 ? 32 : static_cast<unsigned>(64 * word_count(s.width));
  }
  static size_t   storage_bytes(const Storage& s) { return s.native ? native_bits(s) / 8 : 8 * (1 + storage_words(s)); }
  // The integer image a load or store moves.
  static unsigned image_bits(const Storage& s) { return s.native ? native_bits(s) : static_cast<unsigned>(storage_words(s) * 64); }
  static uint64_t image_align(const Storage& s) { return s.native ? std::min<uint64_t>(8, native_bits(s) / 8) : 8; }
  // Accesses are keyed by (resource, byte offset): one object, or one array element.
  static std::pair<size_t, size_t> storage_key(const Storage& s) { return {s.resource, s.offset + s.element * storage_bytes(s)}; }
  llvm::Value*                     storage_base(const Storage& s) {
    auto* slot = builder.CreateConstInBoundsGEP1_64(builder.getPtrTy(), owner, s.resource);
    auto* load = builder.CreateLoad(builder.getPtrTy(), slot, "storage");
    // No !invariant.load: it let LLVM hoist every table load to the entry,
    // and hundreds of live object pointers spilled (picorv32: 4 KB frame).
    // Reloading a pointer next to its use is one L1 hit.
    load->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(context, {}));
    const size_t bytes = s.offset + s.element * storage_bytes(s);
    if (bytes == 0) {
      return load;
    }
    return builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), load, bytes);
  }
  llvm::Value* storage_words_ptr(llvm::Value* base) { return builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, 1); }
  llvm::Value* storage_value_ptr(const Storage& s, llvm::Value* base) { return s.native ? base : storage_words_ptr(base); }
  llvm::Value* load_storage(const Storage& s, uint32_t width, llvm::StringRef name) {
    // The whole word image (always in bounds), then the low `width` bits.
    auto* image = builder.CreateAlignedLoad(builder.getIntNTy(image_bits(s)),
                                            storage_value_ptr(s, storage_base(s)),
                                            llvm::Align(image_align(s)),
                                            name);
    storage_accesses.emplace_back(image, storage_key(s));
    // A native value is stored extended from its width (zero when canonical,
    // else sign): say so, so a 1-bit flag held in a byte needs no mask or test
    // beyond the byte itself.
    if (s.native && s.width < image_bits(s) && s.width < 64) {
      const auto  bits = image_bits(s);
      llvm::APInt lo   = s.canonical ? llvm::APInt(bits, 0) : llvm::APInt::getSignedMinValue(s.width).sext(bits);
      llvm::APInt hi
          = s.canonical ? llvm::APInt::getOneBitSet(bits, s.width) : llvm::APInt::getSignedMaxValue(s.width).sext(bits) + 1;
      llvm::MDBuilder md(context);
      image->setMetadata(llvm::LLVMContext::MD_range, md.createRange(lo, hi));
    }
    return cast_integer(builder, image, width, true);
  }
  // The whole word image a store of `value` leaves (and identical() compares).
  llvm::Value* storage_image(const Storage& s, llvm::Value* value) {
    const auto bits = image_bits(s);
    auto*      v    = cast_integer(builder, value, s.width, true);
    return s.canonical ? builder.CreateZExt(v, builder.getIntNTy(bits)) : builder.CreateSExt(v, builder.getIntNTy(bits));
  }
  // Whether the stored words differ from `value`'s image. Slop::identical
  // would also call a non-Integer tag different; that only re-settles a
  // value whose bits did not move (every consumer reads the bits), and the
  // store below makes the tag Integer, so the tag is not loaded here.
  llvm::Value* storage_differs(const Storage& s, llvm::Value* value) {
    auto* base = storage_base(s);
    auto* old  = builder.CreateAlignedLoad(builder.getIntNTy(image_bits(s)),
                                           storage_value_ptr(s, base),
                                           llvm::Align(image_align(s)),
                                           "storage.old");
    storage_accesses.emplace_back(llvm::cast<llvm::Instruction>(old), storage_key(s));
    return builder.CreateICmpNE(old, storage_image(s, value));
  }
  void store_storage(const Storage& s, llvm::Value* value) {
    auto* base  = storage_base(s);
    auto* store = builder.CreateStore(storage_image(s, value), storage_value_ptr(s, base));
    store->setAlignment(llvm::Align(image_align(s)));
    storage_accesses.emplace_back(store, storage_key(s));
    if (!s.native) {
      auto* tag = builder.CreateStore(builder.getInt64(0), base);  // Type::Integer
      storage_accesses.emplace_back(tag, storage_key(s));
    }
  }
  // Distinct storage objects never overlap (each resource is one Slop
  // object), so their accesses may be reordered freely: without this every
  // input load stayed above every earlier output store and its value lived
  // in a register (and spilled) until its use. One object's load and store
  // share a tag, so an in-place register keeps its order.
  //
  // Spelled as TBAA: one scalar type per object under a private root, so two
  // different objects never alias and the metadata is O(objects). It used to
  // be scoped-noalias metadata, where every access lists every OTHER object's
  // scope: O(objects^2) operands, which the inliner re-uniques per changed
  // operand when it clones the scopes into the reset-split dispatcher (boom:
  // one 51k-instruction kernel spent 42 s in AlwaysInliner) and which every
  // alias query walks. The custom passes below identify an access's object by
  // this tag (storage_object_of).
  void scope_storage() {
    if (storage_accesses.empty()) {
      return;
    }
    llvm::MDBuilder                                    md(context);
    auto*                                              root = md.createTBAARoot("lhd.storage");
    std::map<std::pair<size_t, size_t>, llvm::MDNode*> tags;
    for (const auto& [instruction, resource] : storage_accesses) {
      auto [it, inserted] = tags.try_emplace(resource, nullptr);
      if (inserted) {
        auto* type = md.createTBAAScalarTypeNode(("o" + llvm::Twine(tags.size())).str(), root);
        it->second = md.createTBAAStructTagNode(type, type, 0);
      }
      instruction->setMetadata(llvm::LLVMContext::MD_tbaa, it->second);
    }
  }
  // Loads that read one value for the whole call -- an object this kernel
  // never writes, the owner table, the packed inputs -- become
  // `!invariant.load` so rematerialize_invariant may repeat them near each
  // use. Only at write_module, on this kernel's own function: a native loop
  // or an inlined body has already copied the body by then, and there the
  // transport buffer it reads changes every iteration.
  void mark_invariant_loads() {
    // A body still called from another function (a loop, an inlined
    // caller) runs more than once per call of that function: keep it plain.
    if (remat_distance() == 0 || state_abi || function == nullptr || !function->use_empty()) {
      return;
    }
    std::set<std::pair<size_t, size_t>> written;
    for (const auto& [instruction, resource] : storage_accesses) {
      if (llvm::isa<llvm::StoreInst>(instruction)) {
        written.insert(resource);
      }
    }
    for (const auto& [instruction, resource] : storage_accesses) {
      if (llvm::isa<llvm::LoadInst>(instruction) && instruction->getFunction() == function && !written.contains(resource)) {
        instruction->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(context, {}));
      }
    }
    for (auto& block : *function) {
      for (auto& inst : block) {
        auto* load = llvm::dyn_cast<llvm::LoadInst>(&inst);
        if (load == nullptr) {
          continue;
        }
        const auto* base = llvm::getUnderlyingObject(load->getPointerOperand());
        if ((inputs != nullptr && base == inputs) || (owner != nullptr && base == owner)) {
          load->setMetadata(llvm::LLVMContext::MD_invariant_load, llvm::MDNode::get(context, {}));
        }
      }
    }
  }

  // Reset-free fast path (speculate_input): the exported function becomes a
  // dispatcher that reads the speculated inputs and calls `<name>.fast`, a copy
  // with them folded to their inactive constants, when all of them hold it, and
  // `<name>.slow` (the kernel as built) otherwise. Returns the bodies.
  std::vector<llvm::Function*> split_speculation() {
    if (speculations.empty() || state_abi || scalar_abi || loop_function != nullptr || function == nullptr || !function->use_empty()
        || livehd::debug::env<"LHD_SIM_LLVM_NO_RESET_SPLIT">() != nullptr) {
      return {function};
    }
    // A speculated value must be computable on entry: loads, casts and
    // arithmetic over the arguments only (the kernel stores nothing before).
    std::function<bool(const llvm::Value*, unsigned)> entry_computable = [&](const llvm::Value* v, unsigned depth) {
      if (llvm::isa<llvm::Argument>(v) || llvm::isa<llvm::Constant>(v)) {
        return true;
      }
      const auto* inst = llvm::dyn_cast<llvm::Instruction>(v);
      if (inst == nullptr || depth > 16 || llvm::isa<llvm::PHINode>(inst) || llvm::isa<llvm::CallBase>(inst)
          || (inst->mayHaveSideEffects() && !llvm::isa<llvm::LoadInst>(inst))) {
        return false;
      }
      return std::ranges::all_of(inst->operands(), [&](const llvm::Use& op) { return entry_computable(op.get(), depth + 1); });
    };
    std::vector<std::pair<llvm::Instruction*, uint64_t>> specs;
    for (const auto& [id, inactive] : speculations) {
      const auto handle = input_handles.find(id);
      auto*      inst   = handle == input_handles.end() ? nullptr : llvm::dyn_cast_or_null<llvm::Instruction>(handle->second);
      if (inst != nullptr && inst->getFunction() == function && inst->getType()->isIntegerTy() && entry_computable(inst, 0)) {
        specs.emplace_back(inst, inactive);
      }
    }
    if (specs.empty()) {
      return {function};
    }
    const std::string       name = function->getName().str();
    llvm::ValueToValueMapTy fast_map;
    auto*                   fast = llvm::CloneFunction(function, fast_map);
    auto*                   slow = function;
    slow->setName(name + ".slow");
    fast->setName(name + ".fast");
    // Inlined into the dispatcher by O2 (one function, two regions, no call on
    // the hot path). LHD_SIM_LLVM_RESET_CALLS=1 keeps them calls (debug).
    const bool calls = livehd::debug::env<"LHD_SIM_LLVM_RESET_CALLS">() != nullptr;
    for (auto* body : {slow, fast}) {
      body->setLinkage(llvm::GlobalValue::InternalLinkage);
      body->removeFnAttr(calls ? llvm::Attribute::AlwaysInline : llvm::Attribute::NoInline);
      body->addFnAttr(calls ? llvm::Attribute::NoInline : llvm::Attribute::AlwaysInline);
    }
    for (const auto& [inst, inactive] : specs) {
      auto* copy = llvm::cast<llvm::Instruction>(fast_map[inst]);
      copy->replaceAllUsesWith(llvm::ConstantInt::get(copy->getType(), inactive));
    }
    auto* dispatch = llvm::Function::Create(slow->getFunctionType(), llvm::GlobalValue::ExternalLinkage, name, *module);
    dispatch->setAttributes(slow->getAttributes());
    dispatch->removeFnAttr(llvm::Attribute::NoInline);
    dispatch->addFnAttr(llvm::Attribute::AlwaysInline);  // as the kernel it replaces
    auto*                   entry = llvm::BasicBlock::Create(context, "entry", dispatch);
    llvm::IRBuilder<>       at(entry);
    llvm::ValueToValueMapTy entry_map;
    for (auto [from, to] = std::pair{slow->arg_begin(), dispatch->arg_begin()}; from != slow->arg_end(); ++from, ++to) {
      to->setName(from->getName());
      entry_map[&*from] = &*to;
    }
    std::function<llvm::Value*(llvm::Value*)> copy_to_entry = [&](llvm::Value* v) -> llvm::Value* {
      if (llvm::isa<llvm::Constant>(v)) {
        return v;
      }
      if (auto it = entry_map.find(v); it != entry_map.end()) {
        return it->second;
      }
      auto* inst  = llvm::cast<llvm::Instruction>(v);
      auto* clone = inst->clone();
      for (auto& op : clone->operands()) {
        op.set(copy_to_entry(op.get()));
      }
      at.Insert(clone);
      entry_map[v] = clone;
      return clone;
    };
    llvm::Value* quiet = at.getTrue();
    for (const auto& [inst, inactive] : specs) {
      auto* value = copy_to_entry(inst);
      quiet       = at.CreateAnd(quiet, at.CreateICmpEQ(value, llvm::ConstantInt::get(value->getType(), inactive)));
    }
    auto* fast_block = llvm::BasicBlock::Create(context, "reset.free", dispatch);
    auto* slow_block = llvm::BasicBlock::Create(context, "reset", dispatch);
    at.CreateCondBr(quiet, fast_block, slow_block, llvm::MDBuilder(context).createLikelyBranchWeights());
    std::vector<llvm::Value*> args;
    for (auto& arg : dispatch->args()) {
      args.push_back(&arg);
    }
    for (auto [block, callee] : {
             std::pair{fast_block, fast},
             std::pair{slow_block, slow}
    }) {
      llvm::IRBuilder<> call_at(block);
      auto*             call = call_at.CreateCall(callee, args);
      call->setTailCallKind(llvm::CallInst::TCK_Tail);
      call_at.CreateRetVoid();
    }
    function = dispatch;
    return {fast, slow};
  }

  // One value of a packed buffer (Cgen_llvm::packed_layout).
  llvm::Value* load_field(llvm::Value* base, const Packed_field& field, uint32_t width, llvm::StringRef name) {
    if (field.bit == 0) {
      return load_packed(base, field.word, width, name);
    }
    auto* raw = load_packed(base, field.word, width + field.bit, name);
    return cast_integer(builder, builder.CreateLShr(raw, field.bit), width, true);
  }
  // A shared word is read-modify-written: its other bits belong to other
  // values. Transport buffers holding shared words are zeroed before use.
  void store_field(llvm::Value* value, llvm::Value* base, const Packed_field& field, uint32_t width) {
    if (field.alone) {
      store_packed(value, base, field.word, width);
      return;
    }
    auto*          i64  = builder.getInt64Ty();
    auto*          ptr  = builder.CreateConstInBoundsGEP1_64(i64, base, field.word);
    const uint64_t mask = (width >= 64 ? ~uint64_t{0} : (uint64_t{1} << width) - 1) << field.bit;
    auto*          bits = builder.CreateShl(cast_integer(builder, value, 64, true), field.bit);
    auto*          old  = builder.CreateLoad(i64, ptr, "field.word");
    builder.CreateStore(
        builder.CreateOr(builder.CreateAnd(old, builder.getInt64(~mask)), builder.CreateAnd(bits, builder.getInt64(mask))),
        ptr);
  }
  // Zero a transport buffer in the SHAPE its fields are accessed in: a value
  // owning whole words takes one store of its own width, and only words
  // shared by narrow values are zeroed word by word. Per-word zeroing of a
  // 512-bit value made SROA split it into eight i64 pieces, rebuilt with
  // zext/shl/or wherever the value is used whole (every loop trip).
  // `widths[i]` is field i's width, 0 for a field that is not in the buffer.
  void zero_fields(llvm::Value* base, size_t words, const std::vector<Packed_field>& fields, const std::vector<uint32_t>& widths) {
    std::vector<bool> zeroed(words, false);
    for (size_t i = 0; i < fields.size() && i < widths.size(); ++i) {
      if (widths[i] == 0 || !fields[i].alone) {
        continue;
      }
      store_packed(llvm::ConstantInt::get(builder.getIntNTy(widths[i]), 0), base, fields[i].word, widths[i]);
      for (size_t w = fields[i].word; w < std::min(words, fields[i].word + word_count(widths[i])); ++w) {
        zeroed[w] = true;
      }
    }
    for (size_t w = 0; w < words; ++w) {
      if (!zeroed[w]) {
        builder.CreateStore(builder.getInt64(0), builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, w));
      }
    }
  }
  void zero_words(llvm::Value* base, size_t words) {
    for (size_t i = 0; i < words; ++i) {
      builder.CreateStore(builder.getInt64(0), builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, i));
    }
  }
  // Over output_values in index order; a storage output gets an unused field.
  std::vector<Packed_field> output_fields(size_t* words) const {
    std::vector<uint32_t> widths;
    for (const auto& output : output_values) {
      if (!output.dest) {
        widths.push_back(output.value.width);
      }
    }
    const auto                packed = packed_layout(widths, words);
    std::vector<Packed_field> fields(output_values.size());
    size_t                    next = 0;
    for (size_t i = 0; i < output_values.size(); ++i) {
      if (!output_values[i].dest) {
        fields[i] = packed[next++];
      }
    }
    return fields;
  }

  llvm::Value* resource(size_t index) {
    auto* slot = builder.CreateConstInBoundsGEP1_64(builder.getPtrTy(), owner, index);
    return builder.CreateLoad(builder.getPtrTy(), slot, "resource");
  }
  llvm::Value* word_ptr(llvm::Value* base, uint64_t offset) {
    return builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, offset);
  }
  llvm::Value* pending_ptr(const Memory& m, uint32_t port) {
    return word_ptr(resource(m.pending), uint64_t(port) * (3 * word_count(m.bits) + 2));
  }
  llvm::Value* fired_ptr(const Memory& m, llvm::Value* pending) { return word_ptr(pending, 3 * word_count(m.bits) + 1); }
  llvm::Value* valid_address(Value address, uint64_t size) {
    auto*      a     = get(address);
    const auto width = std::max(64u, address.width);
    a                = cast_integer(builder, a, width, address.unsign);
    return builder.CreateICmpULT(a, llvm::ConstantInt::get(builder.getIntNTy(width), size));
  }
  // A native color has no external symbols, so it cannot call the reporter:
  // it sets the site's `hit` byte (after its two string pointers) and the
  // caller polls it (kUndefinedWarnHelper's __lhd_undef_poll).
  void undefined_if(llvm::Value* hit, size_t site) {
    auto* yes  = llvm::BasicBlock::Create(context, "undefined.hit", function);
    auto* done = llvm::BasicBlock::Create(context, "undefined.done", function);
    builder.CreateCondBr(hit, yes, done, llvm::MDBuilder(context).createUnlikelyBranchWeights());
    builder.SetInsertPoint(yes);
    builder.CreateStore(builder.getInt8(1),
                        builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), resource(site), 2 * sizeof(void*)));
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }
  template <class Fn>
  void when(llvm::Value* condition, Fn emit) {
    auto* yes  = llvm::BasicBlock::Create(context, "memory.active", function);
    auto* done = llvm::BasicBlock::Create(context, "memory.done", function);
    builder.CreateCondBr(condition, yes, done);
    builder.SetInsertPoint(yes);
    emit();
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
  }
  llvm::Value* random_value(const Memory& m) {
    auto*        state  = resource(m.random);
    auto*        draws  = resource(m.draws);
    llvm::Value* result = llvm::ConstantInt::get(builder.getIntNTy(m.bits), 0);
    for (size_t word = 0; word < word_count(m.bits); ++word) {
      auto* next = builder.CreateAdd(builder.CreateLoad(builder.getInt64Ty(), state), builder.getInt64(0x9e3779b97f4a7c15ULL));
      builder.CreateStore(next, state);
      builder.CreateStore(builder.CreateAdd(builder.CreateLoad(builder.getInt64Ty(), draws), builder.getInt64(1)), draws);
      auto* z = builder.CreateMul(builder.CreateXor(next, builder.CreateLShr(next, 30)), builder.getInt64(0xbf58476d1ce4e5b9ULL));
      z       = builder.CreateMul(builder.CreateXor(z, builder.CreateLShr(z, 27)), builder.getInt64(0x94d049bb133111ebULL));
      z       = builder.CreateXor(z, builder.CreateLShr(z, 31));
      z       = cast_integer(builder, z, m.bits, true);
      result  = builder.CreateOr(result, builder.CreateShl(z, llvm::ConstantInt::get(z->getType(), word * 64)));
    }
    return result;
  }

  void commit_memory(const Memory& m) {
    for (uint32_t port = 0; port < m.writes; ++port) {
      auto* pending = pending_ptr(m, port);
      auto* fired   = fired_ptr(m, pending);
      auto* active  = builder.CreateICmpNE(builder.CreateLoad(builder.getInt8Ty(), fired), builder.getInt8(0));
      when(active, [&] {
        auto* address = builder.CreateLoad(builder.getInt64Ty(), word_ptr(pending, 3 * word_count(m.bits)));
        auto* ptr     = builder.CreateInBoundsGEP(builder.getInt64Ty(),
                                                  resource(m.data),
                                                  builder.CreateMul(address, builder.getInt64(word_count(m.bits))));
        auto* old     = load_packed(ptr, 0, m.bits, "memory.old");
        auto* data    = load_packed(pending, 0, m.bits, "memory.new");
        auto* mask    = load_packed(pending, word_count(m.bits), m.bits, "memory.mask");
        store_packed(builder.CreateOr(builder.CreateAnd(old, builder.CreateNot(mask)), builder.CreateAnd(data, mask)),
                     ptr,
                     0,
                     m.bits);
        builder.CreateStore(builder.getInt8(0), fired);
      });
    }
  }

  llvm::AllocaInst* local_words(size_t words, llvm::StringRef name) {
    // One fixed allocation per invocation, even when the use follows a branch
    // or packed-word loop. Inlining must not introduce per-iteration stack
    // save/restore, and the array extent must be visible to SROA.
    auto&             entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
    llvm::IRBuilder<> allocations(&entry, entry.getFirstInsertionPt());
    auto* buffer = allocations.CreateAlloca(llvm::ArrayType::get(builder.getInt64Ty(), std::max<size_t>(1, words)), nullptr, name);
    buffer->setAlignment(llvm::Align(alignof(uint64_t)));
    return buffer;
  }

  struct Array_local {
    uint32_t          bits       = 0;  // entry width
    uint32_t          store_bits = 0;  // natural storage width of one entry
    uint64_t          size       = 0;
    bool              packed     = false;  // one packed integer (small odd-width entries)
    bool              in_state   = false;  // lives in the state allocation (array_create_in_state)
    llvm::AllocaInst* storage    = nullptr;
    llvm::Value*      ptr        = nullptr;  // the storage: the alloca, or a region of the state allocation
    llvm::Type*       ty         = nullptr;  // pointee type of `ptr`
  };
  std::vector<Array_local> arrays;

  struct Lane_buffer {
    llvm::Value* words = nullptr;
    uint32_t     width = 0;
  };
  std::vector<Lane_buffer> lane_buffers;

  llvm::Value* packed_alloca(llvm::Value* value, uint32_t width, llvm::StringRef name) {
    auto* words = local_words(word_count(width), name);
    store_packed(value, words, 0, width);
    return words;
  }

  void add_unroll_extra(uint64_t extra) {
    if (extra == 0) {
      return;
    }
    constexpr uint64_t cap = uint64_t{1} << 48;  // saturate: only compared against small budgets
    unroll_extra           = std::min(cap, unroll_extra + std::min(cap, extra));
    function->addFnAttr(kUnrolledExtra, std::to_string(unroll_extra));
  }

  Value remember(llvm::Value* value, uint32_t width, bool unsign) {
    const size_t id = values.size();
    values.push_back(value);
    deferred_casts.emplace_back();
    return Value{id, width, unsign};
  }

  llvm::Value* get(Value value) {
    if (value.id < input_types.size() && value.id < values.size() && values[value.id] == nullptr && value.width != 0 && !state_abi
        && input_storage[value.id]) {
      const auto width        = input_types[value.id].first;
      values[value.id]        = cast_integer(builder, load_storage(*input_storage[value.id], width, "in.storage"), width, true);
      input_handles[value.id] = values[value.id];
    }
    if (value.id < input_types.size() && value.id < values.size() && values[value.id] == nullptr && value.width != 0) {
      ensure_input_layout();
      const auto   width = input_types[value.id].first;
      const auto   bit   = input_bits[value.id];
      const auto   word  = input_word_offsets[value.id];
      llvm::Value* loaded;
      if (state_abi && (load_whole_state_word.empty() || !load_whole_state_word[value.id])
          && std::endian::native == std::endian::little && width <= 32 && bit % 8 == 0 && bit + width <= 64) {
        // Address the byte lane directly so the same kernel can read it at a different offset in each instance.
        // An arbitrary state slice can be unaligned or end at the last byte of the word.
        auto* type = builder.getIntNTy(8 * ((width + 7) / 8));
        loaded     = builder.CreateAlignedLoad(type, spill_ptr(word, bit / 8), llvm::Align(1), "in.lane");
      } else {
        loaded = load_packed(inputs, word, width + bit, "in");
        if (bit != 0) {
          loaded = builder.CreateLShr(loaded, bit);
        }
      }
      values[value.id]        = cast_integer(builder, loaded, width, true);
      input_handles[value.id] = values[value.id];
    }
    if (value.id < values.size() && values[value.id] == nullptr && deferred_casts[value.id]) {
      const auto source  = *deferred_casts[value.id];
      auto*      operand = get(source);
      if (operand != nullptr) {
        values[value.id] = cast_integer(builder, operand, value.width, source.unsign);
      }
    }
    if (value.id >= values.size() || values[value.id] == nullptr || value.width == 0) {
      if (error.empty()) {
        error = "invalid LLVM color value";
      }
      return nullptr;
    }
    return values[value.id];
  }

  void trap_if(llvm::Value* condition, llvm::StringRef label) {
    auto* ok  = llvm::BasicBlock::Create(context, label + ".ok", function);
    auto* bad = llvm::BasicBlock::Create(context, label + ".bad", function);
    builder.CreateCondBr(condition, bad, ok);
    builder.SetInsertPoint(bad);
    auto* trap = llvm::Intrinsic::getOrInsertDeclaration(module.get(), llvm::Intrinsic::trap);
    builder.CreateCall(trap);
    builder.CreateUnreachable();
    builder.SetInsertPoint(ok);
  }
};

Cgen_llvm::Cgen_llvm(std::string_view function_name, const std::vector<std::pair<uint32_t, bool>>& inputs, bool scalar_abi)
    : impl_(std::make_unique<Impl>(function_name, inputs, scalar_abi)) {}

Cgen_llvm::Cgen_llvm(std::string_view function_name, const State_layout& layout) {
  std::vector<std::pair<uint32_t, bool>> inputs;
  for (const auto& input : layout.inputs) {
    inputs.emplace_back(input.width, input.unsign);
  }
  impl_ = std::make_unique<Impl>(function_name, inputs, false, &layout);
}

Cgen_llvm::~Cgen_llvm()                               = default;
Cgen_llvm::Cgen_llvm(Cgen_llvm&&) noexcept            = default;
Cgen_llvm& Cgen_llvm::operator=(Cgen_llvm&&) noexcept = default;

std::vector<Cgen_llvm::Packed_field> Cgen_llvm::packed_layout(const std::vector<uint32_t>& widths, size_t* words) {
  const bool                word_abi = livehd::debug::env<"LHD_SIM_LLVM_WORD_ABI">();
  std::vector<Packed_field> fields;
  fields.reserve(widths.size());
  std::vector<uint32_t> users;  // narrow values per word
  size_t                word = 0;
  uint32_t              bit  = 0;
  for (const auto width : widths) {
    if (width > 64 || word_abi) {
      if (bit != 0) {
        ++word;
        bit = 0;
      }
      fields.push_back(Packed_field{word, 0, true});
      word += std::max<size_t>(1, word_count(width));
      continue;
    }
    if (bit + width > 64) {
      ++word;
      bit = 0;
    }
    fields.push_back(Packed_field{word, bit, true});
    users.resize(word + 1, 0);
    ++users[word];
    bit += width;
  }
  const size_t total = word + (bit != 0 ? 1 : 0);
  for (size_t i = 0; i < fields.size(); ++i) {
    if (widths[i] <= 64 && !word_abi && fields[i].word < users.size()) {
      fields[i].alone = users[fields[i].word] == 1;
    }
  }
  if (words != nullptr) {
    *words = total;
  }
  return fields;
}

Cgen_llvm::Value Cgen_llvm::input(size_t index) const {
  if (index >= impl_->input_types.size()) {
    return {};
  }
  return Value{index, impl_->input_types[index].first, impl_->input_types[index].second};
}

Cgen_llvm::Value Cgen_llvm::constant(uint32_t width, uint64_t value, bool unsign) { return constant_words(width, {value}, unsign); }

Cgen_llvm::Value Cgen_llvm::constant_words(uint32_t width, const std::vector<uint64_t>& words, bool unsign) {
  if (width == 0 || !impl_->error.empty()) {
    return {};
  }
  llvm::APInt bits(width, llvm::ArrayRef<uint64_t>(words));
  return impl_->remember(llvm::ConstantInt::get(impl_->context, bits), width, unsign);
}

Cgen_llvm::Value Cgen_llvm::bind_constant(uint32_t width, uint64_t value, bool unsign) {
  return bind_constant_words(width, {value}, unsign);
}

Cgen_llvm::Value Cgen_llvm::bind_constant_words(uint32_t width, const std::vector<uint64_t>& words, bool unsign) {
  if (width == 0 || !impl_->error.empty() || width > llvm::IntegerType::MAX_INT_BITS || impl_->function == nullptr) {
    return {};
  }
  llvm::APInt bits(width, llvm::ArrayRef<uint64_t>(words));
  auto*       i64  = impl_->builder.getInt64Ty();
  auto*       decl = llvm::cast<llvm::Function>(
      impl_->module->getOrInsertFunction("__lhd_const_slot", llvm::FunctionType::get(i64, {i64}, false)).getCallee());
  decl->setDoesNotAccessMemory();
  decl->setDoesNotThrow();
  decl->setWillReturn();

  auto&             entry = impl_->function->getEntryBlock();
  llvm::IRBuilder<> entry_at(impl_->context);
  auto&             at = (impl_->builder.GetInsertBlock() == &entry && !entry.hasTerminator()) ? impl_->builder : entry_at;
  if (&at == &entry_at) {
    if (entry.hasTerminator()) {
      at.SetInsertPoint(entry.getTerminator());
    } else {
      at.SetInsertPoint(&entry);
    }
  }

  const size_t num_words = word_count(width);
  llvm::Value* result    = nullptr;
  auto*        wide_ty   = width > 64 ? at.getIntNTy(width) : nullptr;
  for (size_t w = 0; w < num_words; ++w) {
    const uint64_t limb = w < bits.getNumWords() ? bits.getRawData()[w] : 0;
    const size_t   slot = impl_->bound_constants.size();
    impl_->bound_constants.push_back(limb);
    auto* word_val = at.CreateCall(decl, {at.getInt64(slot)});
    if (width <= 64) {
      result = width == 64 ? word_val : at.CreateTrunc(word_val, at.getIntNTy(width));
    } else {
      auto* ext = at.CreateZExt(word_val, wide_ty);
      if (w != 0) {
        ext = at.CreateShl(ext, llvm::ConstantInt::get(wide_ty, w * 64));
      }
      result = result == nullptr ? ext : at.CreateOr(result, ext);
    }
  }
  return impl_->remember(result, width, unsign);
}

Cgen_llvm::Value Cgen_llvm::resize(Value value, uint32_t result_width, bool result_unsign) {
  if (value.width == 0 || result_width == 0 || value.id >= impl_->values.size()) {
    return {};
  }
  if (value.width == result_width) {
    return Value{value.id, result_width, result_unsign};
  }
  const auto result                = impl_->remember(nullptr, result_width, result_unsign);
  impl_->deferred_casts[result.id] = value;
  impl_->pending_resizes.push_back(result);
  return result;
}

Cgen_llvm::Value Cgen_llvm::concat(const std::vector<Value>& lanes) {
  std::vector<Integer_slice> slices;
  uint64_t                   total = 0;
  for (const auto lane : lanes) {
    auto* source = impl_->get(lane);
    if (source == nullptr || lane.width == 0) {
      return {};
    }
    total += lane.width;
    if (total > llvm::IntegerType::MAX_INT_BITS) {
      return {};
    }
    const auto slice = integer_slice(source, lane.width);
    source           = slice.source;
    const auto lo    = slice.lo;
    if (!slices.empty() && slices.back().source == source && slices.back().lo == lo + lane.width) {
      slices.back().lo     = lo;
      slices.back().width += lane.width;
    } else {
      slices.push_back({source, lo, lane.width});
    }
  }
  if (total == 0) {
    return {};
  }
  auto&        b         = impl_->builder;
  auto*        type      = b.getIntNTy(static_cast<uint32_t>(total));
  llvm::Value* result    = llvm::ConstantInt::get(type, 0);
  auto         remaining = static_cast<uint32_t>(total);
  for (const auto& slice : slices) {
    auto* value = slice.source;
    if (slice.lo) {
      value = b.CreateLShr(value, llvm::ConstantInt::get(value->getType(), slice.lo));
    }
    value      = cast_integer(b, value, slice.width, true);
    value      = cast_integer(b, value, static_cast<uint32_t>(total), true);
    remaining -= slice.width;
    if (remaining) {
      value = b.CreateShl(value, llvm::ConstantInt::get(type, remaining));
    }
    result = b.CreateOr(result, value);
  }
  return impl_->remember(result, static_cast<uint32_t>(total), true);
}

Cgen_llvm::Value Cgen_llvm::unary_not(Value value, uint32_t result_width, bool result_unsign) {
  auto* operand = impl_->get(value);
  if (operand == nullptr || result_width == 0) {
    return {};
  }
  operand = cast_integer(impl_->builder, operand, result_width, value.unsign);
  return impl_->remember(impl_->builder.CreateNot(operand), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::reduce_or(Value value, uint32_t result_width, bool result_unsign) {
  auto* operand = impl_->get(value);
  if (operand == nullptr || result_width == 0) {
    return {};
  }
  auto* nonzero = impl_->builder.CreateICmpNE(operand, llvm::ConstantInt::get(operand->getType(), 0));
  return impl_->remember(cast_integer(impl_->builder, nonzero, result_width, true), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::count_bits(Value value, uint32_t count, uint32_t result_width, bool parity) {
  if (count == 0) {
    return constant(result_width, 0, true);
  }
  auto* operand = impl_->get(value);
  if (operand == nullptr || result_width == 0) {
    return {};
  }
  operand                 = cast_integer(impl_->builder, operand, count, value.unsign);
  llvm::Value* population = impl_->builder.CreateUnaryIntrinsic(llvm::Intrinsic::ctpop, operand);
  if (parity) {
    population = impl_->builder.CreateAnd(population, llvm::ConstantInt::get(population->getType(), 1));
  }
  return impl_->remember(cast_integer(impl_->builder, population, result_width, true), result_width, true);
}

Cgen_llvm::Value Cgen_llvm::bitfield_insert(Value base, Value inserted, uint32_t lo, uint32_t hi, uint32_t result_width,
                                            bool result_unsign) {
  auto* original = impl_->get(base);
  auto* value    = impl_->get(inserted);
  if (original == nullptr || value == nullptr || result_width == 0 || lo >= hi || hi > result_width) {
    return {};
  }
  auto* type = impl_->builder.getIntNTy(result_width);
  original   = cast_integer(impl_->builder, original, result_width, base.unsign);
  value      = cast_integer(impl_->builder, value, result_width, inserted.unsign);
  if (lo != 0) {
    value = impl_->builder.CreateShl(value, llvm::ConstantInt::get(type, lo));
  }
  const llvm::APInt mask = llvm::APInt::getBitsSet(result_width, lo, hi);
  auto*             bits = llvm::ConstantInt::get(impl_->context, mask);
  original               = impl_->builder.CreateAnd(original, impl_->builder.CreateNot(bits));
  value                  = impl_->builder.CreateAnd(value, bits);
  return impl_->remember(impl_->builder.CreateOr(original, value), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::sign_extend_from(Value value, uint32_t sign_bit, uint32_t result_width, bool result_unsign) {
  auto* operand = impl_->get(value);
  if (operand == nullptr || result_width == 0 || sign_bit >= result_width) {
    return {};
  }
  const uint32_t signed_width = sign_bit + 1;
  operand                     = cast_integer(impl_->builder, operand, signed_width, value.unsign);
  operand                     = cast_integer(impl_->builder, operand, result_width, false);
  return impl_->remember(operand, result_width, result_unsign);
}

// The `len` (<= 64) bits from bit `raw_count` of the `source_width`-bit value whose packed words
// start at word `offset` of `base`; zero past its end.
static llvm::Value* extract_lane(llvm::IRBuilder<>& builder, llvm::Module& module, llvm::Value* base, size_t offset,
                                 uint32_t source_width, llvm::Value* raw_count, uint32_t len, unsigned count_trailing_zeros) {
  const size_t nwords    = word_count(source_width);
  const auto   alignment = std::min(6u, count_trailing_zeros);
  if constexpr (std::endian::native == std::endian::little) {
    if ((len == 8 || len == 16 || len == 32 || len == 64) && len <= (uint32_t{1} << alignment) && source_width % len == 0) {
      // An array-style lane can load its native integer directly. The word
      // path otherwise needs an indexed i64 load followed by another variable
      // shift, even for the ubiquitous i*32 +: 32 mux/reduction loop.
      auto* index  = builder.CreateLShr(cast_integer(builder, raw_count, 64, true), std::countr_zero(len));
      auto* valid  = builder.CreateICmpULT(index, builder.getInt64(source_width / len));
      auto* safe   = builder.CreateSelect(valid, index, builder.getInt64(0));
      auto* start  = builder.CreateConstInBoundsGEP1_64(builder.getInt64Ty(), base, offset);
      auto* ptr    = builder.CreateInBoundsGEP(builder.getIntNTy(len), start, safe);
      auto* loaded = builder.CreateAlignedLoad(builder.getIntNTy(len), ptr, llvm::Align(len / 8));
      auto* lane   = builder.CreateSelect(valid, loaded, llvm::ConstantInt::get(builder.getIntNTy(len), 0));
      return cast_integer(builder, lane, len, true);
    }
  }
  auto* i64       = builder.getInt64Ty();
  auto* n64       = cast_integer(builder, raw_count, 64, true);
  auto* word      = builder.CreateLShr(n64, llvm::ConstantInt::get(i64, 6), "extract.word");
  auto* shift     = builder.CreateAnd(n64, llvm::ConstantInt::get(i64, 63), "extract.shift");
  auto* limit     = llvm::ConstantInt::get(i64, nwords);
  auto  load_word = [&](llvm::Value* index) -> llvm::Value* {
    auto* in_range = builder.CreateICmpULT(index, limit);
    auto* clamped  = builder.CreateSelect(in_range, index, llvm::ConstantInt::get(i64, nwords - 1));
    auto* ptr      = builder.CreateInBoundsGEP(i64, base, builder.CreateAdd(clamped, llvm::ConstantInt::get(i64, offset)));
    auto* loaded   = builder.CreateLoad(i64, ptr, "extract.load");
    return builder.CreateSelect(in_range, loaded, llvm::ConstantInt::get(i64, 0));
  };
  auto*        low = load_word(word);
  llvm::Value* lane;
  if (len <= (uint32_t{1} << alignment) || nwords == 1) {
    // Aligned lanes (for example i*32 +: 32), like single bits, never
    // cross a word. Do not load an adjacent word and funnel-shift it only
    // to discard all its bits. A one-word source has no adjacent data.
    lane = builder.CreateLShr(low, shift, "extract.bit");
  } else {
    auto* high = load_word(builder.CreateAdd(word, llvm::ConstantInt::get(i64, 1)));
    auto* fshr = llvm::Intrinsic::getOrInsertDeclaration(&module, llvm::Intrinsic::fshr, {i64});
    lane       = builder.CreateCall(fshr, {high, low, shift}, "extract.lane");
  }
  return cast_integer(builder, lane, len, true);
}

Cgen_llvm::Value Cgen_llvm::dynamic_extract(Value source, Value count, uint32_t len, uint32_t result_width, bool result_unsign) {
  auto& builder = impl_->builder;
  if (len == 0 || len > 64 || result_width == 0 || source.width == 0) {
    return {};
  }
  auto* raw_count = impl_->get(count);
  if (raw_count == nullptr) {
    return {};
  }
  llvm::Value* base   = nullptr;
  size_t       offset = 0;
  if (impl_->inputs != nullptr && source.id < impl_->input_types.size() && impl_->input_types[source.id].first == source.width
      && (impl_->ensure_input_layout(), true) && !impl_->input_storage[source.id] && impl_->input_bits[source.id] == 0
      && (impl_->input_fields.empty() || impl_->input_fields[source.id].alone)
      && (impl_->input_clobbered.empty() || impl_->input_clobbered[source.id] == 0)) {  // (stored over: its loaded value)
    base   = impl_->inputs;  // a kernel input: its packed words are already in the input buffer
    offset = impl_->input_word_offsets[source.id];
  } else {
    auto* value = impl_->get(source);
    if (value == nullptr) {
      return {};
    }
    base = impl_->packed_alloca(cast_integer(builder, value, source.width, source.unsign), source.width, "extract.words");
  }
  auto* lane
      = extract_lane(builder, *impl_->module, base, offset, source.width, raw_count, len, impl_->known_trailing_zeros(raw_count));
  return impl_->remember(cast_integer(builder, lane, result_width, true), result_width, result_unsign);
}

// `whole` (i<width>) with `len` bits from bit `raw_count` replaced by `lane` (i<len>): the plain
// arithmetic, at a width where no shift can run past the type.
static llvm::Value* insert_lane_value(llvm::IRBuilder<>& b, llvm::Value* whole, uint32_t width, llvm::Value* raw_count,
                                      uint32_t len, llvm::Value* lane) {
  auto* wide  = b.getIntNTy(width + 64);
  auto* count = cast_integer(b, raw_count, 64, true);
  if (raw_count->getType()->getIntegerBitWidth() > 64) {  // a count that does not fit is past any value
    auto* big = b.CreateICmpUGT(raw_count, llvm::ConstantInt::get(raw_count->getType(), width));
    count     = b.CreateSelect(big, b.getInt64(width), count);
  }
  auto* limit = b.CreateICmpULT(count, b.getInt64(width));
  auto* at    = b.CreateZExt(b.CreateSelect(limit, count, b.getInt64(width)), wide);
  auto* mask  = b.CreateShl(llvm::ConstantInt::get(wide, llvm::APInt::getLowBitsSet(width + 64, len)), at);
  auto* put   = b.CreateShl(b.CreateZExt(lane, wide), at);
  auto* next  = b.CreateOr(b.CreateAnd(b.CreateZExt(whole, wide), b.CreateNot(mask)), put);
  return b.CreateTrunc(next, b.getIntNTy(width));
}

Cgen_llvm::Value Cgen_llvm::dynamic_insert(Value base, Value count, uint32_t len, Value value, uint32_t result_width,
                                           bool result_unsign) {
  auto& b = impl_->builder;
  if (len == 0 || len > 64 || result_width == 0 || base.width == 0 || value.width == 0) {
    return {};
  }
  auto* whole     = impl_->get(base);
  auto* raw_count = impl_->get(count);
  auto* lane      = impl_->get(value);
  if (whole == nullptr || raw_count == nullptr || lane == nullptr) {
    return {};
  }
  // A lane that sits at a multiple of its own (power-of-two) size is one store into a copy of the value, not the
  // mask-and-shift arithmetic on the whole value (a variable shift of an 8192-bit value is a couple of thousand
  // instructions; the copy is a hundred). The caller's value stays intact: it is an SSA value, not a carry.
  if constexpr (std::endian::native == std::endian::little) {
    if (base.width > 128 && raw_count->getType()->getIntegerBitWidth() <= 64 && result_width >= base.width) {
      const auto buffer = lane_buffer_create(base);
      if (lane_buffer_insert(buffer, count, len, value)) {
        return lane_buffer_load(buffer, result_width, result_unsign);
      }
    }
  }
  auto* next = insert_lane_value(b,
                                 cast_integer(b, whole, base.width, base.unsign),
                                 base.width,
                                 raw_count,
                                 len,
                                 cast_integer(b, lane, len, value.unsign));
  return impl_->remember(cast_integer(b, next, result_width, true), result_width, result_unsign);
}

size_t Cgen_llvm::lane_buffer_create(Value seed) {
  auto* value = impl_->get(seed);
  if (value == nullptr || seed.width == 0) {
    impl_->error = "lane buffer needs a value";
    return 0;
  }
  auto* words = impl_->packed_alloca(cast_integer(impl_->builder, value, seed.width, seed.unsign), seed.width, "lanes");
  impl_->lane_buffers.push_back({words, seed.width});
  return impl_->lane_buffers.size() - 1;
}

Cgen_llvm::Value Cgen_llvm::lane_buffer_load(size_t buffer, uint32_t result_width, bool result_unsign) {
  if (buffer >= impl_->lane_buffers.size() || result_width == 0) {
    return {};
  }
  const auto& lb    = impl_->lane_buffers[buffer];
  auto*       whole = impl_->load_packed(lb.words, 0, lb.width, "lanes.value");
  return impl_->remember(cast_integer(impl_->builder, whole, result_width, true), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::lane_buffer_extract(size_t buffer, Value count, uint32_t len, uint32_t result_width,
                                                bool result_unsign) {
  auto* raw_count = impl_->get(count);
  if (buffer >= impl_->lane_buffers.size() || raw_count == nullptr || len == 0 || len > 64 || result_width == 0) {
    return {};
  }
  const auto& lb = impl_->lane_buffers[buffer];
  auto*       lane
      = extract_lane(impl_->builder, *impl_->module, lb.words, 0, lb.width, raw_count, len, impl_->known_trailing_zeros(raw_count));
  return impl_->remember(cast_integer(impl_->builder, lane, result_width, true), result_width, result_unsign);
}

bool Cgen_llvm::lane_buffer_insert(size_t buffer, Value count, uint32_t len, Value value) {
  auto& b         = impl_->builder;
  auto* raw_count = impl_->get(count);
  auto* raw_value = impl_->get(value);
  if (buffer >= impl_->lane_buffers.size() || raw_count == nullptr || raw_value == nullptr || len == 0 || len > 64) {
    impl_->error = "lane insert operands";
    return false;
  }
  const auto& lb        = impl_->lane_buffers[buffer];
  // the lane bits as every other insert sees them (bitfield_insert): a narrower signed value fills the lane with
  // its sign, not with zeros
  auto*       lane      = cast_integer(b, raw_value, len, value.unsign);
  const auto  alignment = std::min(6u, impl_->known_trailing_zeros(raw_count));
  if constexpr (std::endian::native == std::endian::little) {
    if ((len == 8 || len == 16 || len == 32 || len == 64) && len <= (uint32_t{1} << alignment) && lb.width % len == 0
        && raw_count->getType()->getIntegerBitWidth() <= 64) {
      // An aligned lane never straddles the end: it is one store, or (past the end) nothing.
      auto* index = b.CreateLShr(cast_integer(b, raw_count, 64, true), std::countr_zero(len));
      auto* valid = b.CreateICmpULT(index, b.getInt64(lb.width / len));
      auto* fn    = b.GetInsertBlock()->getParent();
      auto* write = llvm::BasicBlock::Create(impl_->context, "lane.write", fn);
      auto* cont  = llvm::BasicBlock::Create(impl_->context, "lane.cont", fn);
      b.CreateCondBr(valid, write, cont);
      b.SetInsertPoint(write);
      auto* ptr = b.CreateInBoundsGEP(b.getIntNTy(len), lb.words, index);
      b.CreateAlignedStore(lane, ptr, llvm::Align(len / 8));
      b.CreateBr(cont);
      b.SetInsertPoint(cont);
      return true;
    }
  }
  if (lb.width > 128 && raw_count->getType()->getIntegerBitWidth() <= 64) {
    // Any other position: read-modify-write of the one or two words the lane touches. The generic arithmetic below
    // is a pair of variable shifts of the whole value (a thousand-bit vector of 5-bit lanes written 256 times
    // is a few hundred instructions a write).
    const size_t nwords = word_count(lb.width);
    auto*        i64    = b.getInt64Ty();
    auto*        pos    = cast_integer(b, raw_count, 64, true);
    auto*        valid  = b.CreateICmpULT(pos, b.getInt64(lb.width));
    auto*        fn     = b.GetInsertBlock()->getParent();
    auto*        write  = llvm::BasicBlock::Create(impl_->context, "lane.rmw", fn);
    auto*        spill  = llvm::BasicBlock::Create(impl_->context, "lane.rmw.high", fn);
    auto*        cont   = llvm::BasicBlock::Create(impl_->context, "lane.rmw.done", fn);
    b.CreateCondBr(valid, write, cont);
    b.SetInsertPoint(write);
    auto*          word     = b.CreateLShr(pos, 6);
    auto*          shift    = b.CreateAnd(pos, 63);
    auto*          mask     = llvm::ConstantInt::get(i64, len == 64 ? ~uint64_t{0} : (uint64_t{1} << len) - 1);
    auto*          lane64   = b.CreateZExt(lane, i64);
    // Only the bits below the width are the value's: a lane that runs past the end leaves the padding of the last
    // word as it is (zero), which every extract and compare of the value assumes.
    const uint64_t tail     = lb.width % 64 == 0 ? ~uint64_t{0} : (uint64_t{1} << (lb.width % 64)) - 1;
    const auto     in_value = [&](llvm::Value* at, llvm::Value* bits) -> llvm::Value* {
      if (tail == ~uint64_t{0}) {
        return bits;
      }
      return b.CreateAnd(bits,
                         b.CreateSelect(b.CreateICmpEQ(at, b.getInt64(nwords - 1)), b.getInt64(tail), b.getInt64(~uint64_t{0})));
    };
    auto* lptr  = b.CreateInBoundsGEP(i64, lb.words, word);
    auto* low   = b.CreateLoad(i64, lptr);
    auto* lmask = in_value(word, b.CreateShl(mask, shift));
    b.CreateStore(b.CreateOr(b.CreateAnd(low, b.CreateNot(lmask)), b.CreateAnd(b.CreateShl(lane64, shift), lmask)), lptr);
    auto* crosses = b.CreateAnd(b.CreateICmpUGT(b.CreateAdd(shift, b.getInt64(len)), b.getInt64(64)),
                                b.CreateICmpULT(b.CreateAdd(word, b.getInt64(1)), b.getInt64(nwords)));
    b.CreateCondBr(crosses, spill, cont);
    b.SetInsertPoint(spill);
    auto* back  = b.CreateSub(b.getInt64(64), shift);  // 1..63 here: the lane starts inside the word
    auto* next  = b.CreateAdd(word, b.getInt64(1));
    auto* hptr  = b.CreateInBoundsGEP(i64, lb.words, next);
    auto* high  = b.CreateLoad(i64, hptr);
    auto* hmask = in_value(next, b.CreateLShr(mask, back));
    b.CreateStore(b.CreateOr(b.CreateAnd(high, b.CreateNot(hmask)), b.CreateAnd(b.CreateLShr(lane64, back), hmask)), hptr);
    b.CreateBr(cont);
    b.SetInsertPoint(cont);
    return true;
  }
  auto* whole = impl_->load_packed(lb.words, 0, lb.width, "lanes.value");
  impl_->store_packed(insert_lane_value(b, whole, lb.width, raw_count, len, lane), lb.words, 0, lb.width);
  return true;
}

Cgen_llvm::Value Cgen_llvm::binary(Binary_op op, Value lhs, Value rhs, uint32_t result_width, bool result_unsign) {
  auto* left  = impl_->get(lhs);
  auto* right = impl_->get(rhs);
  if (left == nullptr || right == nullptr || result_width == 0) {
    return {};
  }

  // LLVM shifts are poison when the count is >= the value width. Slop instead
  // returns zero (logical shifts) or the sign fill (arithmetic shift), so make
  // that behavior explicit before target lowering.
  if (op == Binary_op::shl || op == Binary_op::lshr || op == Binary_op::ashr) {
    // A RIGHT shift has to run at the SOURCE width and land afterwards: the
    // bitwidth pass legitimately narrows `a >> k`'s result below `a`'s width,
    // and truncating first would shift the very bits the node selects out of
    // existence (Slop shifts the untruncated carrier and lands the result).
    const unsigned     work_width               = op == Binary_op::shl ? result_width : std::max<unsigned>(lhs.width, result_width);
    // A wide variable barrel shifter expands into thousands of dependent
    // machine operations. Keep native code bounded by shifting packed words
    // in an LLVM loop instead; constant shifts retain their direct path.
    constexpr unsigned max_variable_shift_width = 4096;
    if (work_width > max_variable_shift_width && !llvm::isa<llvm::ConstantInt>(right)) {
      auto&      b             = impl_->builder;
      auto*      i64           = b.getInt64Ty();
      const auto source_words  = word_count(work_width);
      const auto output_words  = word_count(result_width);
      left                     = cast_integer(b, left, work_width, lhs.unsign);
      auto*        function    = b.GetInsertBlock()->getParent();
      auto*        output      = impl_->local_words(output_words, "shift.output");
      // Ordinary packed kernel inputs are read-only, disjoint buffers. Index
      // those words directly. State and computed operands need their SSA snapshot.
      const bool   input_words = !impl_->state_abi && !impl_->scalar_abi && lhs.id < impl_->input_types.size()
                                 && !impl_->input_storage[lhs.id] && impl_->input_bits[lhs.id] == 0
                                 && impl_->input_types[lhs.id].first == work_width && lhs.width == work_width;
      llvm::Value* source;
      if (input_words) {
        source = b.CreateConstInBoundsGEP1_64(i64, impl_->inputs, impl_->input_word_offsets[lhs.id]);
      } else {
        auto* padded = cast_integer(b, left, static_cast<unsigned>(source_words * 64), op != Binary_op::ashr);
        source       = impl_->packed_alloca(padded, source_words * 64, "shift.source");
      }
      const auto   compare_width = std::max<unsigned>(rhs.width, 32);
      auto*        count         = cast_integer(b, right, compare_width, true);
      auto*        oversized     = b.CreateICmpUGE(count, llvm::ConstantInt::get(count->getType(), work_width));
      auto*        amount        = cast_integer(b, right, 64, true);
      auto*        words         = b.CreateLShr(amount, llvm::ConstantInt::get(i64, 6));
      auto*        bits          = b.CreateAnd(amount, llvm::ConstantInt::get(i64, 63));
      llvm::Value* fill          = llvm::ConstantInt::get(i64, 0);
      if (op == Binary_op::ashr) {
        auto* sign = b.CreateTrunc(b.CreateLShr(left, llvm::ConstantInt::get(left->getType(), work_width - 1)), b.getInt1Ty());
        fill       = b.CreateSExt(sign, i64);
      }
      auto* entry = b.GetInsertBlock();
      auto* loop  = llvm::BasicBlock::Create(impl_->context, "shift.loop", function);
      auto* done  = llvm::BasicBlock::Create(impl_->context, "shift.done", function);
      b.CreateBr(loop);
      b.SetInsertPoint(loop);
      auto* index = b.CreatePHI(i64, 2, "shift.word");
      index->addIncoming(llvm::ConstantInt::get(i64, 0), entry);
      const auto load_word = [&](llvm::Value* position, llvm::Value* valid) {
        valid                      = b.CreateAnd(valid, b.CreateNot(oversized));
        auto*        safe_position = b.CreateSelect(valid, position, llvm::ConstantInt::get(i64, 0));
        auto*        ptr           = b.CreateInBoundsGEP(i64, source, safe_position);
        llvm::Value* value         = b.CreateLoad(i64, ptr);
        // The ABI does not constrain padding in the last input word.
        if (input_words && work_width % 64 != 0 && op != Binary_op::shl) {
          auto* lane   = b.CreateTrunc(value, b.getIntNTy(work_width % 64));
          auto* padded = cast_integer(b, lane, 64, op != Binary_op::ashr);
          value        = b.CreateSelect(b.CreateICmpEQ(position, b.getInt64(source_words - 1)), padded, value);
        }
        return b.CreateSelect(valid, value, fill);
      };
      llvm::Value* shifted = nullptr;
      if (op == Binary_op::shl) {
        auto* position = b.CreateSub(index, words);
        auto* low      = load_word(position, b.CreateICmpUGE(index, words));
        auto* high     = load_word(b.CreateSub(position, llvm::ConstantInt::get(i64, 1)), b.CreateICmpUGT(index, words));
        auto* funnel   = llvm::Intrinsic::getOrInsertDeclaration(impl_->module.get(), llvm::Intrinsic::fshl, {i64});
        shifted        = b.CreateCall(funnel, {low, high, bits});
      } else {
        auto* position = b.CreateAdd(index, words);
        auto* next     = b.CreateAdd(position, llvm::ConstantInt::get(i64, 1));
        auto* low      = load_word(position, b.CreateICmpULT(position, llvm::ConstantInt::get(i64, source_words)));
        auto* high     = load_word(next, b.CreateICmpULT(next, llvm::ConstantInt::get(i64, source_words)));
        auto* funnel   = llvm::Intrinsic::getOrInsertDeclaration(impl_->module.get(), llvm::Intrinsic::fshr, {i64});
        shifted        = b.CreateCall(funnel, {high, low, bits});
      }
      b.CreateStore(shifted, b.CreateInBoundsGEP(i64, output, index));
      auto* next     = b.CreateAdd(index, llvm::ConstantInt::get(i64, 1));
      auto* backedge = b.CreateCondBr(b.CreateICmpULT(next, llvm::ConstantInt::get(i64, output_words)), loop, done);
      index->addIncoming(next, loop);
      auto* no_unroll = llvm::MDNode::get(impl_->context, {llvm::MDString::get(impl_->context, "llvm.loop.unroll.disable")});
      auto* loop_id   = llvm::MDNode::getDistinct(impl_->context, {nullptr, no_unroll});
      loop_id->replaceOperandWith(0, loop_id);
      backedge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
      b.SetInsertPoint(done);
      return impl_->remember(impl_->load_packed(output, 0, result_width, "shift.result"), result_width, result_unsign);
    }
    left                         = cast_integer(impl_->builder, left, work_width, lhs.unsign);
    const unsigned compare_width = std::max<unsigned>(rhs.width, 32);
    auto*          count         = cast_integer(impl_->builder, right, compare_width, true);
    auto*          too_large
        = impl_->builder.CreateICmpUGE(count, llvm::ConstantInt::get(impl_->builder.getIntNTy(compare_width), work_width));
    auto* shift_count = cast_integer(impl_->builder, right, work_width, true);
    auto* shifted     = op == Binary_op::shl    ? impl_->builder.CreateShl(left, shift_count)
                        : op == Binary_op::lshr ? impl_->builder.CreateLShr(left, shift_count)
                                                : impl_->builder.CreateAShr(left, shift_count);
    auto* overflow    = op == Binary_op::ashr
                            ? impl_->builder.CreateAShr(left, llvm::ConstantInt::get(left->getType(), work_width - 1))
                            : llvm::ConstantInt::get(left->getType(), 0);
    auto* selected    = impl_->builder.CreateSelect(too_large, overflow, shifted);
    return impl_->remember(cast_integer(impl_->builder, selected, result_width, true), result_width, result_unsign);
  }

  const bool comparison      = op == Binary_op::eq || op == Binary_op::ne || op == Binary_op::lt || op == Binary_op::le
                               || op == Binary_op::gt || op == Binary_op::ge;
  const bool ordered         = op == Binary_op::lt || op == Binary_op::le || op == Binary_op::gt || op == Binary_op::ge;
  // An ORDERED compare is sign-aware and a mixed-sign pair has no common
  // interpretation at max(width): the unsigned side's top bit would be read as
  // a sign. One extra bit gives each side room to extend by its OWN rule, which
  // is exactly the `cw += 1` the reference Slop lowering applies. EQ/NE compare
  // VALUES too: a same-sign pair needs no headroom, but a mixed-sign one does,
  // or `t0 == i1` with t0:S16 = wrap i1 compared the shared bit pattern and was
  // true for i1 >= 32768 (slop and Icarus: false; random Pyrope sim fuzz,
  // 2026-10-09).
  unsigned   operation_width = comparison ? std::max(lhs.width, rhs.width) : result_width;
  if ((ordered && (!lhs.unsign || !rhs.unsign)) || ((op == Binary_op::eq || op == Binary_op::ne) && lhs.unsign != rhs.unsign)) {
    ++operation_width;
  }
  if (op == Binary_op::div || op == Binary_op::rem) {
    // Truncating either operand before division changes the quotient and remainder.
    // A mixed-sign divide also needs a zero sign bit on the unsigned operand.
    const bool mixed = lhs.unsign != rhs.unsign;
    operation_width  = std::max({result_width, lhs.width + (mixed && lhs.unsign), rhs.width + (mixed && rhs.unsign)});
  }
  left  = cast_integer(impl_->builder, left, operation_width, lhs.unsign);
  right = cast_integer(impl_->builder, right, operation_width, rhs.unsign);

  llvm::Value* result = nullptr;
  switch (op) {
    case Binary_op::add: result = impl_->builder.CreateAdd(left, right); break;
    case Binary_op::sub: result = impl_->builder.CreateSub(left, right); break;
    case Binary_op::mul: result = impl_->builder.CreateMul(left, right); break;
    case Binary_op::div:
    case Binary_op::rem: {
      auto* zero = llvm::ConstantInt::get(right->getType(), 0);
      impl_->trap_if(impl_->builder.CreateICmpEQ(right, zero), "divide.zero");

      if (operation_width > 64) {
        // Native targets lower wide division through compiler-rt otherwise.
        // Restoring division keeps the entire operation inside this object.
        auto&      b           = impl_->builder;
        const bool signed_op   = !lhs.unsign || !rhs.unsign;
        auto*      negative_l  = signed_op ? b.CreateICmpSLT(left, zero) : b.getFalse();
        auto*      negative_r  = signed_op ? b.CreateICmpSLT(right, zero) : b.getFalse();
        auto*      numerator   = b.CreateSelect(negative_l, b.CreateNeg(left), left);
        auto*      denominator = b.CreateSelect(negative_r, b.CreateNeg(right), right);
        auto*      entry       = b.GetInsertBlock();
        auto*      loop        = llvm::BasicBlock::Create(impl_->context, "divide.bits", impl_->function);
        auto*      done        = llvm::BasicBlock::Create(impl_->context, "divide.done", impl_->function);
        b.CreateBr(loop);
        b.SetInsertPoint(loop);
        auto* count     = b.CreatePHI(b.getInt32Ty(), 2);
        auto* quotient  = b.CreatePHI(left->getType(), 2);
        auto* remainder = b.CreatePHI(left->getType(), 2);
        count->addIncoming(b.getInt32(operation_width), entry);
        quotient->addIncoming(zero, entry);
        remainder->addIncoming(zero, entry);
        auto* bit      = b.CreateSub(count, b.getInt32(1));
        auto* shift    = cast_integer(b, bit, operation_width, true);
        auto* one      = llvm::ConstantInt::get(left->getType(), 1);
        auto* carry    = b.CreateICmpSLT(remainder, zero);
        auto* shifted  = b.CreateOr(b.CreateShl(remainder, 1), b.CreateAnd(b.CreateLShr(numerator, shift), one));
        auto* take     = b.CreateOr(carry, b.CreateICmpUGE(shifted, denominator));
        auto* next_r   = b.CreateSelect(take, b.CreateSub(shifted, denominator), shifted);
        auto* next_q   = b.CreateOr(quotient, b.CreateSelect(take, b.CreateShl(one, shift), zero));
        auto* backedge = b.CreateCondBr(b.CreateICmpNE(bit, b.getInt32(0)), loop, done);
        count->addIncoming(bit, loop);
        quotient->addIncoming(next_q, loop);
        remainder->addIncoming(next_r, loop);
        auto* no_unroll = llvm::MDNode::get(impl_->context, {llvm::MDString::get(impl_->context, "llvm.loop.unroll.disable")});
        auto* loop_id   = llvm::MDNode::getDistinct(impl_->context, {nullptr, no_unroll});
        loop_id->replaceOperandWith(0, loop_id);
        backedge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
        b.SetInsertPoint(done);
        auto* magnitude = op == Binary_op::div ? next_q : next_r;
        auto* negative  = op == Binary_op::div ? b.CreateXor(negative_l, negative_r) : negative_l;
        result          = b.CreateSelect(negative, b.CreateNeg(magnitude), magnitude);
      } else if (lhs.unsign && rhs.unsign) {
        result = op == Binary_op::div ? impl_->builder.CreateUDiv(left, right) : impl_->builder.CreateURem(left, right);
      } else {
        auto* min_value = llvm::ConstantInt::get(impl_->context, llvm::APInt::getSignedMinValue(operation_width));
        auto* neg_one   = llvm::ConstantInt::get(right->getType(), -1, true);
        auto* overflow
            = impl_->builder.CreateAnd(impl_->builder.CreateICmpEQ(left, min_value), impl_->builder.CreateICmpEQ(right, neg_one));
        auto* safe_rhs = impl_->builder.CreateSelect(overflow, llvm::ConstantInt::get(right->getType(), 1), right);
        auto* divided
            = op == Binary_op::div ? impl_->builder.CreateSDiv(left, safe_rhs) : impl_->builder.CreateSRem(left, safe_rhs);
        auto* wrapped = op == Binary_op::div ? min_value : zero;
        result        = impl_->builder.CreateSelect(overflow, wrapped, divided);
      }
      break;
    }
    case Binary_op::bit_and: result = impl_->builder.CreateAnd(left, right); break;
    case Binary_op::bit_or : result = impl_->builder.CreateOr(left, right); break;
    case Binary_op::bit_xor: result = impl_->builder.CreateXor(left, right); break;
    case Binary_op::shl    : break;
    case Binary_op::lshr   : break;
    case Binary_op::ashr   : break;
    case Binary_op::eq     : result = impl_->builder.CreateICmpEQ(left, right); break;
    case Binary_op::ne     : result = impl_->builder.CreateICmpNE(left, right); break;
    case Binary_op::lt:
      result = lhs.unsign && rhs.unsign ? impl_->builder.CreateICmpULT(left, right) : impl_->builder.CreateICmpSLT(left, right);
      break;
    case Binary_op::le:
      result = lhs.unsign && rhs.unsign ? impl_->builder.CreateICmpULE(left, right) : impl_->builder.CreateICmpSLE(left, right);
      break;
    case Binary_op::gt:
      result = lhs.unsign && rhs.unsign ? impl_->builder.CreateICmpUGT(left, right) : impl_->builder.CreateICmpSGT(left, right);
      break;
    case Binary_op::ge:
      result = lhs.unsign && rhs.unsign ? impl_->builder.CreateICmpUGE(left, right) : impl_->builder.CreateICmpSGE(left, right);
      break;
  }
  result = cast_integer(impl_->builder, result, result_width, true);
  return impl_->remember(result, result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::mux(Value select, Value when_false, Value when_true, uint32_t result_width, bool result_unsign) {
  auto* condition = impl_->get(select);
  auto* on_false  = impl_->get(when_false);
  auto* on_true   = impl_->get(when_true);
  if (condition == nullptr || on_false == nullptr || on_true == nullptr || result_width == 0) {
    return {};
  }
  // Module boundaries can hide a bus-wide mux from graph rewrite rules. Once
  // those instances are expanded here, aligned scalar arms are slices of the
  // same words. Share the selection before extracting each bit; LLVM can then
  // keep a word mux through the whole structured tree instead of hundreds of
  // independent bit selects. Unequal offsets/types retain ordinary lowering.
  if (result_width == 1) {
    const auto left        = integer_slice(on_false, 1);
    const auto right       = integer_slice(on_true, 1);
    const auto left_width  = left.source->getType()->getIntegerBitWidth();
    const auto right_width = right.source->getType()->getIntegerBitWidth();
    if (left_width == right_width && left_width > 1 && left_width <= 64) {
      // Scalar slices can be different rotated views of a word. Align the
      // true arm to the false arm's bit position before sharing the select.
      // Each returned bit is unchanged; neighboring lanes with the same
      // relative offset now reuse the whole selection, including wraparound.
      const uint32_t delta   = (right.lo + left_width - left.lo) % left_width;
      auto*          aligned = right.source;
      if (delta) {
        const auto key      = std::tuple{impl_->builder.GetInsertBlock(), right.source, delta};
        auto [it, inserted] = impl_->mux_rotations.try_emplace(key, nullptr);
        if (inserted) {
          auto* low  = impl_->builder.CreateLShr(aligned, llvm::ConstantInt::get(aligned->getType(), delta));
          auto* high = impl_->builder.CreateShl(aligned, llvm::ConstantInt::get(aligned->getType(), left_width - delta));
          it->second = impl_->builder.CreateOr(low, high);
        }
        aligned = it->second;
      }
      const auto key      = std::tuple{impl_->builder.GetInsertBlock(), condition, left.source, aligned};
      auto [it, inserted] = impl_->word_muxes.try_emplace(key, nullptr);
      if (inserted) {
        auto* enabled = impl_->builder.CreateICmpNE(condition, llvm::ConstantInt::get(condition->getType(), 0));
        it->second    = impl_->builder.CreateSelect(enabled, aligned, left.source);
      }
      auto* selected = it->second;
      if (left.lo) {
        selected = impl_->builder.CreateLShr(selected, llvm::ConstantInt::get(selected->getType(), left.lo));
      }
      return impl_->remember(cast_integer(impl_->builder, selected, 1, true), 1, result_unsign);
    }
    uint32_t width = 64;
    // Choose aligned machine-word chunks whose lane positions agree. This is
    // exact for every retained bit, including packed buses with different arm
    // offsets; no knowledge of module names or declared HDL word sizes is used.
    while (width > 1
           && (left.lo % width != right.lo % width || left.lo / width * width + width > left_width
               || right.lo / width * width + width > right_width)) {
      width /= 2;
    }
    if (width > 1) {
      auto word = [&](const Integer_slice& slice) {
        const uint32_t offset = slice.lo / width * width;
        const auto     key    = std::tuple{impl_->builder.GetInsertBlock(), slice.source, offset, width};
        auto [it, inserted]   = impl_->mux_words.try_emplace(key, nullptr);
        if (inserted) {
          auto* value = slice.source;
          if (auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
              load && load->isSimple() && width >= 8 && std::endian::native == std::endian::little) {
            // A packed input is a wide load. Extract the word at that load's
            // original position so intervening stores cannot change its
            // snapshot. Byte-sized aligned chunks need no padding bits and
            // avoid LLVM turning selected slice offsets into wide shifts.
            llvm::IRBuilder<> at_load(load);
            auto*             ptr = at_load.CreateConstGEP1_64(at_load.getInt8Ty(), load->getPointerOperand(), offset / 8);
            it->second            = at_load.CreateAlignedLoad(at_load.getIntNTy(width),
                                                              ptr,
                                                              llvm::commonAlignment(load->getAlign(), offset / 8),
                                                              "mux.word");
          } else {
            if (offset) {
              value = impl_->builder.CreateLShr(value, llvm::ConstantInt::get(value->getType(), offset));
            }
            it->second = cast_integer(impl_->builder, value, width, true);
          }
        }
        return it->second;
      };
      auto*      left_word  = word(left);
      auto*      right_word = word(right);
      const auto key        = std::tuple{impl_->builder.GetInsertBlock(), condition, left_word, right_word};
      auto [it, inserted]   = impl_->word_muxes.try_emplace(key, nullptr);
      if (inserted) {
        auto* enabled = impl_->builder.CreateICmpNE(condition, llvm::ConstantInt::get(condition->getType(), 0));
        it->second    = impl_->builder.CreateSelect(enabled, right_word, left_word);
      }
      auto*          selected = it->second;
      const uint32_t bit      = left.lo % width;
      if (bit) {
        selected = impl_->builder.CreateLShr(selected, llvm::ConstantInt::get(selected->getType(), bit));
      }
      return impl_->remember(cast_integer(impl_->builder, selected, 1, true), 1, result_unsign);
    }
  }
  condition = impl_->builder.CreateICmpNE(condition, llvm::ConstantInt::get(condition->getType(), 0));
  on_false  = cast_integer(impl_->builder, on_false, result_width, when_false.unsign);
  on_true   = cast_integer(impl_->builder, on_true, result_width, when_true.unsign);
  return impl_->remember(impl_->builder.CreateSelect(condition, on_true, on_false), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::hotmux(const std::vector<Value>& inputs, uint32_t result_width, bool result_unsign) {
  if (result_width == 0) {
    return {};
  }
  llvm::Value* result = llvm::ConstantInt::get(impl_->builder.getIntNTy(result_width), 0);
  if (inputs.size() % 2) {
    auto* fallback = impl_->get(inputs.back());
    if (fallback == nullptr) {
      return {};
    }
    result = cast_integer(impl_->builder, fallback, result_width, inputs.back().unsign);
  }
  std::vector<llvm::Value*> active;
  active.reserve(inputs.size() / 2);
  for (size_t i = 0; i + 1 < inputs.size(); i += 2) {
    auto* control = impl_->get(inputs[i]);
    if (control == nullptr) {
      return {};
    }
    active.push_back(impl_->builder.CreateICmpNE(control, llvm::ConstantInt::get(control->getType(), 0)));
  }
  // Fold from the LAST arm back so the FIRST active control wins -- the priority
  // cgen_verilog's `unique case`, the SMT encoders and the slop backend use.
  // Overlapping controls break the cell's one-hot contract (pass.formal reports
  // it), but simulation RESOLVES them to the first active arm, it never stops:
  // a `unique if` whose conditions overlap at run time (picorv32's ALU result
  // under BARREL_SHIFTER + TWO_CYCLE_ALU, which Verilator simulates first-match)
  // used to reach a trap here and kill the driver with SIGILL.
  for (size_t k = active.size(); k-- > 0;) {
    auto* value = impl_->get(inputs[2 * k + 1]);
    if (value == nullptr) {
      return {};
    }
    value  = cast_integer(impl_->builder, value, result_width, inputs[2 * k + 1].unsign);
    result = impl_->builder.CreateSelect(active[k], value, result);
  }
  return impl_->remember(result, result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::indexed_mux(Value select, const std::vector<Value>& arms, uint32_t result_width, bool result_unsign) {
  auto* selector = impl_->get(select);
  if (selector == nullptr || arms.empty() || result_width == 0) {
    return {};
  }
  // A selector past the last arm (a `match` without `else` that sees an
  // unlisted key, a reset-time value) reads X; two-state native code reads it
  // as 0, the fold's seed, as sim.unknown_zero does. It must not stop the run:
  // a trap here was a SIGILL with no diagnostic.
  llvm::Value* result = llvm::ConstantInt::get(impl_->builder.getIntNTy(result_width), 0);
  for (size_t i = arms.size(); i-- > 0;) {
    auto* arm = impl_->get(arms[i]);
    if (arm == nullptr) {
      return {};
    }
    arm            = cast_integer(impl_->builder, arm, result_width, arms[i].unsign);
    auto* selected = impl_->builder.CreateICmpEQ(selector, llvm::ConstantInt::get(selector->getType(), i));
    result         = impl_->builder.CreateSelect(selected, arm, result);
  }
  return impl_->remember(result, result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::lut(Value table, Value address, uint32_t result_width, bool result_unsign) {
  auto* bits = impl_->get(table);
  auto* addr = impl_->get(address);
  if (bits == nullptr || addr == nullptr || result_width == 0) {
    return {};
  }
  const unsigned compare_width = std::max<unsigned>(address.width, 32);
  auto*          count         = cast_integer(impl_->builder, addr, compare_width, true);
  auto*          out_of_range
      = impl_->builder.CreateICmpUGE(count, llvm::ConstantInt::get(impl_->builder.getIntNTy(compare_width), table.width));
  auto* safe  = impl_->builder.CreateSelect(out_of_range, llvm::ConstantInt::get(addr->getType(), 0), addr);
  auto* shift = cast_integer(impl_->builder, safe, table.width, true);
  auto* bit   = impl_->builder.CreateTrunc(impl_->builder.CreateLShr(bits, shift), impl_->builder.getInt1Ty());
  bit         = impl_->builder.CreateSelect(out_of_range, llvm::ConstantInt::getFalse(impl_->context), bit);
  return impl_->remember(cast_integer(impl_->builder, bit, result_width, true), result_width, result_unsign);
}

size_t Cgen_llvm::array_create(uint32_t bits, uint64_t size) {
  Impl::Array_local a;
  a.bits           = std::max<uint32_t>(bits, 1);
  a.store_bits     = a.bits <= 8 ? 8 : a.bits <= 16 ? 16 : a.bits <= 32 ? 32 : static_cast<uint32_t>(word_count(a.bits) * 64);
  a.size           = std::max<uint64_t>(size, 1);
  // A small array of odd-width entries ([16]U1, [16]U5) lives as ONE packed
  // integer (its own value layout): seeding and the whole read are free, an
  // entry read is a shift, a write a masked merge, and SROA keeps the whole
  // array in registers. Byte-per-entry storage would unpack and repack it on
  // every read sequence.
  const auto whole = a.bits * a.size;
  a.packed         = a.store_bits != a.bits && whole <= 128;
  auto&             entry = impl_->builder.GetInsertBlock()->getParent()->getEntryBlock();
  llvm::IRBuilder<> allocations(&entry, entry.getFirstInsertionPt());
  if (a.packed) {
    a.storage = allocations.CreateAlloca(impl_->builder.getIntNTy(static_cast<uint32_t>(whole)), nullptr, "array.packed");
    a.storage->setAlignment(llvm::Align(8));
    a.ptr = a.storage;
    a.ty  = a.storage->getAllocatedType();
    impl_->arrays.push_back(a);
    return impl_->arrays.size() - 1;
  }
  a.storage = allocations.CreateAlloca(llvm::ArrayType::get(impl_->builder.getIntNTy(a.store_bits), a.size), nullptr, "array");
  a.storage->setAlignment(llvm::Align(a.store_bits >= 64 ? 8 : a.store_bits / 8));
  a.ptr = a.storage;
  a.ty  = a.storage->getAllocatedType();
  impl_->arrays.push_back(a);
  return impl_->arrays.size() - 1;
}

size_t Cgen_llvm::array_state_words(uint32_t bits, uint64_t size) {
  bits                      = std::max<uint32_t>(bits, 1);
  size                      = std::max<uint64_t>(size, 1);
  const uint32_t store_bits = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : static_cast<uint32_t>(word_count(bits) * 64);
  const bool     packed     = store_bits != bits && uint64_t(bits) * size <= 128;
  const uint64_t total_bits = packed ? uint64_t(bits) * size : uint64_t(store_bits) * size;
  return static_cast<size_t>((total_bits + 63) / 64);
}

size_t Cgen_llvm::array_create_in_state(uint32_t bits, uint64_t size, size_t word) {
  if (!impl_->state_abi || word + array_state_words(bits, size) > impl_->state_words) {
    impl_->error = "LLVM state array is outside its allocation";
    return 0;
  }
  Impl::Array_local a;
  a.bits              = std::max<uint32_t>(bits, 1);
  a.store_bits        = a.bits <= 8 ? 8 : a.bits <= 16 ? 16 : a.bits <= 32 ? 32 : static_cast<uint32_t>(word_count(a.bits) * 64);
  a.size              = std::max<uint64_t>(size, 1);
  const auto whole    = a.bits * a.size;
  a.packed            = a.store_bits != a.bits && whole <= 128;
  a.in_state          = true;
  a.ptr               = impl_->word_ptr(impl_->inputs, word);
  // The entry stride is store_bits / 8 bytes, as array_state_words lays the state out. An `iN` element
  // is NOT that wide past 64 bits: its alloc size rounds up to its ABI alignment (16 bytes for any
  // N > 64 on arm64), so `[2 x i320]` strides 48 bytes, not 40, and the second entry lands on the next
  // state words. Wide entries are therefore `[store_bits/64 x i64]` elements, still loaded and stored
  // as one iN (an `iN` load of the element's address reads exactly store_bits / 8 bytes).
  llvm::Type* element = a.store_bits > 64
                            ? static_cast<llvm::Type*>(llvm::ArrayType::get(impl_->builder.getInt64Ty(), a.store_bits / 64))
                            : static_cast<llvm::Type*>(impl_->builder.getIntNTy(a.store_bits));
  a.ty                = a.packed ? static_cast<llvm::Type*>(impl_->builder.getIntNTy(static_cast<uint32_t>(whole)))
                                 : static_cast<llvm::Type*>(llvm::ArrayType::get(element, a.size));
  impl_->arrays.push_back(a);
  return impl_->arrays.size() - 1;
}

bool Cgen_llvm::state_store_if(Value condition, const std::vector<std::pair<size_t, Value>>& stores,
                               const std::vector<Dirty_mask>& dirty) {
  if (!impl_->state_abi || condition.width == 0) {
    impl_->error = "state_store_if needs the state ABI and a condition";
    return false;
  }
  if (stores.empty()) {
    return true;
  }
  auto&                     b = impl_->builder;
  std::vector<llvm::Value*> values;
  for (const auto& [word, value] : stores) {
    auto* v = impl_->get(value);
    if (v == nullptr || value.width == 0 || word > impl_->state_words || word_count(value.width) > impl_->state_words - word) {
      impl_->error = "state_store_if value is outside the state allocation";
      return false;
    }
    values.push_back(v);  // materialized before the branch: a later use must be dominated
  }
  auto* cond = impl_->get(condition);
  if (cond == nullptr) {
    return false;
  }
  auto* active = b.CreateICmpNE(cond, llvm::ConstantInt::get(cond->getType(), 0));
  auto* fn     = b.GetInsertBlock()->getParent();
  auto* cold   = llvm::BasicBlock::Create(impl_->context, "state.reset", fn);
  auto* cont   = llvm::BasicBlock::Create(impl_->context, "state.cont", fn);
  b.CreateCondBr(active, cold, cont, llvm::MDBuilder(impl_->context).createBranchWeights(1, 2000));  // reset: rare
  b.SetInsertPoint(cold);
  for (size_t i = 0; i < stores.size(); ++i) {
    const auto& [word, value] = stores[i];
    impl_->store_packed(values[i], impl_->outputs, word, value.width);  // whole words, as add_state_output publishes
  }
  impl_->or_dirty(dirty);
  b.CreateBr(cont);
  b.SetInsertPoint(cont);
  return true;
}

bool Cgen_llvm::array_clear_if(size_t array, Value condition, const std::vector<Dirty_mask>& dirty) {
  if (array >= impl_->arrays.size() || condition.width == 0) {
    return false;
  }
  const auto& a    = impl_->arrays[array];
  auto&       b    = impl_->builder;
  auto*       cond = impl_->get(condition);
  if (cond == nullptr) {
    return false;
  }
  auto* active = b.CreateICmpNE(cond, llvm::ConstantInt::get(cond->getType(), 0));
  auto* fn     = b.GetInsertBlock()->getParent();
  auto* clear  = llvm::BasicBlock::Create(impl_->context, "array.clear", fn);
  auto* cont   = llvm::BasicBlock::Create(impl_->context, "array.cont", fn);
  b.CreateCondBr(active, clear, cont, llvm::MDBuilder(impl_->context).createBranchWeights(1, 2000));  // reset: rare
  b.SetInsertPoint(clear);
  const auto bytes = a.packed ? (uint64_t(a.bits) * a.size + 7) / 8 : uint64_t(a.store_bits / 8) * a.size;
  b.CreateMemSet(a.ptr, b.getInt8(0), bytes, llvm::Align(8));
  impl_->or_dirty(dirty);
  b.CreateBr(cont);
  b.SetInsertPoint(cont);
  return true;
}

bool Cgen_llvm::array_load_if(size_t array, Value condition, Value image, const std::vector<Dirty_mask>& dirty) {
  if (array >= impl_->arrays.size() || condition.width == 0 || image.width == 0) {
    return false;
  }
  auto& b    = impl_->builder;
  auto* cond = impl_->get(condition);
  auto* img  = impl_->get(image);  // materialized before the branch: it must dominate the cold block
  if (cond == nullptr || img == nullptr) {
    return false;
  }
  auto* active = b.CreateICmpNE(cond, llvm::ConstantInt::get(cond->getType(), 0));
  auto* fn     = b.GetInsertBlock()->getParent();
  auto* load   = llvm::BasicBlock::Create(impl_->context, "array.load", fn);
  auto* cont   = llvm::BasicBlock::Create(impl_->context, "array.cont", fn);
  b.CreateCondBr(active, load, cont, llvm::MDBuilder(impl_->context).createBranchWeights(1, 2000));  // reset: rare
  b.SetInsertPoint(load);
  if (!array_seed(array, image)) {
    return false;
  }
  impl_->or_dirty(dirty);
  b.CreateBr(cont);
  b.SetInsertPoint(cont);
  return true;
}

std::vector<uint64_t> Cgen_llvm::array_state_image(uint32_t bits, uint64_t size, const std::vector<uint64_t>& packed) {
  bits                       = std::max<uint32_t>(bits, 1);
  size                       = std::max<uint64_t>(size, 1);
  const uint32_t store_bits  = bits <= 8 ? 8 : bits <= 16 ? 16 : bits <= 32 ? 32 : static_cast<uint32_t>(word_count(bits) * 64);
  const bool     packed_kind = store_bits != bits && uint64_t(bits) * size <= 128;
  std::vector<uint64_t> out(array_state_words(bits, size), 0);
  const auto            bit_at = [&](uint64_t i) { return i / 64 < packed.size() && ((packed[i / 64] >> (i % 64)) & 1) != 0; };
  const uint64_t        stride = packed_kind || store_bits == bits ? bits : store_bits;
  for (uint64_t e = 0; e < size; ++e) {
    for (uint32_t b = 0; b < bits; ++b) {
      if (bit_at(e * bits + b)) {
        const uint64_t at  = e * stride + b;
        out[at / 64]      |= uint64_t{1} << (at % 64);
      }
    }
  }
  return out;
}

bool Cgen_llvm::array_load_words_if(size_t array, Value condition, const std::vector<uint64_t>& words,
                                    const std::vector<Dirty_mask>& dirty) {
  if (array >= impl_->arrays.size() || condition.width == 0) {
    return false;
  }
  const auto& a = impl_->arrays[array];
  if (!a.in_state || words.size() != array_state_words(a.bits, a.size)) {
    impl_->error = "array_load_words_if needs an array in the state and its whole image";
    return false;
  }
  auto& b    = impl_->builder;
  auto* cond = impl_->get(condition);
  if (cond == nullptr) {
    return false;
  }
  auto* values = llvm::ConstantDataArray::get(impl_->context, llvm::ArrayRef<uint64_t>(words));
  auto* table
      = new llvm::GlobalVariable(*impl_->module, values->getType(), true, llvm::GlobalValue::PrivateLinkage, values, "array.image");
  table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  table->setAlignment(llvm::Align(8));
  auto* active = b.CreateICmpNE(cond, llvm::ConstantInt::get(cond->getType(), 0));
  auto* fn     = b.GetInsertBlock()->getParent();
  auto* load   = llvm::BasicBlock::Create(impl_->context, "array.load", fn);
  auto* cont   = llvm::BasicBlock::Create(impl_->context, "array.cont", fn);
  b.CreateCondBr(active, load, cont, llvm::MDBuilder(impl_->context).createBranchWeights(1, 2000));  // reset: rare
  b.SetInsertPoint(load);
  const auto bytes = a.packed ? (uint64_t(a.bits) * a.size + 7) / 8 : uint64_t(a.store_bits / 8) * a.size;
  b.CreateMemCpy(a.ptr, llvm::Align(8), table, llvm::Align(8), bytes);
  impl_->or_dirty(dirty);
  b.CreateBr(cont);
  b.SetInsertPoint(cont);
  return true;
}

// `values[i]` becomes `overrides[i]` while `condition` holds, as one cold branch (a reset): the hot path
// is a compare and a not-taken branch instead of a select per register.
bool Cgen_llvm::unlikely_override(Value condition, const std::vector<Value>& values, const std::vector<Value>& overrides,
                                  std::vector<Value>& results) {
  if (values.size() != overrides.size() || condition.width == 0) {
    impl_->error = "reset override operand mismatch";
    return false;
  }
  auto&                     b = impl_->builder;
  std::vector<llvm::Value*> keep, over;
  for (size_t i = 0; i < values.size(); ++i) {
    auto* v = impl_->get(values[i]);
    auto* o = impl_->get(resize(overrides[i], values[i].width, values[i].unsign));
    if (v == nullptr || o == nullptr) {
      return false;
    }
    keep.push_back(v);
    over.push_back(o);
  }
  auto* c = impl_->get(condition);
  if (c == nullptr) {
    return false;
  }
  auto* active = b.CreateICmpNE(c, llvm::ConstantInt::get(c->getType(), 0));
  auto* pre    = b.GetInsertBlock();
  auto* fn     = pre->getParent();
  auto* cold   = llvm::BasicBlock::Create(impl_->context, "reset", fn);
  auto* cont   = llvm::BasicBlock::Create(impl_->context, "reset.cont", fn);
  b.CreateCondBr(active, cold, cont, llvm::MDBuilder(impl_->context).createBranchWeights(1, 2000));
  b.SetInsertPoint(cold);
  b.CreateBr(cont);
  b.SetInsertPoint(cont);
  results.clear();
  for (size_t i = 0; i < keep.size(); ++i) {
    auto* phi = b.CreatePHI(keep[i]->getType(), 2, "rst");
    phi->addIncoming(keep[i], pre);
    phi->addIncoming(over[i], cold);
    results.push_back(impl_->remember(phi, values[i].width, values[i].unsign));
  }
  return true;
}

bool Cgen_llvm::array_seed(size_t array, Value base) {
  if (array >= impl_->arrays.size() || base.width == 0) {
    return false;
  }
  const auto& a     = impl_->arrays[array];
  auto&       b     = impl_->builder;
  auto*       value = impl_->get(base);
  if (value == nullptr) {
    return false;
  }
  const auto whole = static_cast<uint32_t>(a.bits * a.size);
  value            = cast_integer(b, value, whole, base.unsign);
  if (a.packed || a.store_bits == a.bits) {
    // Entry i sits at bits [i*bits, (i+1)*bits) of the packed value, which is
    // exactly its little-endian place in the array: one wide store.
    b.CreateAlignedStore(value, a.ptr, llvm::Align(1));
    return true;
  }
  for (uint64_t i = 0; i < a.size; ++i) {
    auto* entry = b.CreateLShr(value, llvm::ConstantInt::get(value->getType(), i * a.bits));
    entry       = cast_integer(b, cast_integer(b, entry, a.bits, true), a.store_bits, true);
    b.CreateStore(entry, b.CreateConstInBoundsGEP2_64(a.ty, a.ptr, 0, i));
  }
  return true;
}

bool Cgen_llvm::array_write(size_t array, Value enable, Value address, Value data, const std::vector<Dirty_mask>& dirty) {
  if (array >= impl_->arrays.size() || enable.width == 0 || address.width == 0 || data.width == 0) {
    return false;
  }
  const auto& a = impl_->arrays[array];
  if (!dirty.empty() && !a.in_state) {
    impl_->error = "array_write dirty masks need an array in the state";
    return false;
  }
  auto& b     = impl_->builder;
  auto* wen   = impl_->get(enable);
  auto* value = impl_->get(data);  // materialized before the branch: later uses must be dominated
  auto* index = cast_integer(b, impl_->get(address), 64, address.unsign);
  if (wen == nullptr || value == nullptr) {
    return false;
  }
  auto* valid = b.CreateAnd(impl_->valid_address(address, a.size), b.CreateICmpNE(wen, llvm::ConstantInt::get(wen->getType(), 0)));
  if (a.packed) {
    // Branch-free masked merge: an invalid or disabled write merges nothing.
    const auto whole = static_cast<uint32_t>(a.bits * a.size);
    auto*      ty    = b.getIntNTy(whole);
    auto*      shift = b.CreateMul(b.CreateSelect(valid, index, b.getInt64(0)), b.getInt64(a.bits));
    shift            = cast_integer(b, shift, whole, true);
    auto* lane       = b.CreateSelect(valid,
                                      llvm::ConstantInt::get(ty, llvm::APInt::getLowBitsSet(whole, a.bits)),
                                      llvm::ConstantInt::get(ty, 0));
    auto* mask       = b.CreateShl(lane, shift);
    auto* put    = b.CreateShl(b.CreateAnd(cast_integer(b, cast_integer(b, value, a.bits, data.unsign), whole, true), lane), shift);
    auto* old    = b.CreateAlignedLoad(ty, a.ptr, llvm::Align(8));
    auto* merged = b.CreateOr(b.CreateAnd(old, b.CreateNot(mask)), put);
    if (!dirty.empty()) {
      impl_->or_dirty_if(b.CreateICmpNE(old, merged), dirty);
    }
    b.CreateAlignedStore(merged, a.ptr, llvm::Align(8));
    return true;
  }
  auto* entry = cast_integer(b, cast_integer(b, value, a.bits, data.unsign), a.store_bits, true);
  if (a.in_state && (!dirty.empty() || !llvm::isa<llvm::ConstantInt>(valid))) {
    // A memory in the state: `if (enabled) mem[address] = data`. A disabled port touches nothing --
    // no load of the entry, no store back -- and what only the data needs can sink under the test.
    // A design that decodes its own write address reaches here as one port per entry (dino's
    // register file: 64 ports, constant addresses): as read-modify-writes that was 64 dependent
    // load/store pairs every clock, the slowest stretch of the kernel.
    auto* fn    = b.GetInsertBlock()->getParent();
    auto* write = llvm::BasicBlock::Create(impl_->context, "mem.write", fn);
    auto* cont  = llvm::BasicBlock::Create(impl_->context, "mem.cont", fn);
    b.CreateCondBr(valid, write, cont);
    b.SetInsertPoint(write);
    auto* ptr = b.CreateInBoundsGEP(a.ty, a.ptr, {b.getInt64(0), index});
    if (!dirty.empty()) {  // the kernels reading this memory run again only when an entry really changes
      impl_->or_dirty_if(b.CreateICmpNE(b.CreateLoad(entry->getType(), ptr), entry), dirty);
    }
    b.CreateStore(entry, ptr);
    b.CreateBr(cont);
    b.SetInsertPoint(cont);
    return true;
  }
  // Branch-free: a disabled or out-of-range write stores the entry's own
  // value back at a clamped index, so the store needs no basic block of its
  // own and the body stays one straight-line block LLVM can schedule.
  auto* ptr = b.CreateInBoundsGEP(a.ty, a.ptr, {b.getInt64(0), b.CreateSelect(valid, index, b.getInt64(0))});
  auto* old = b.CreateLoad(entry->getType(), ptr);
  b.CreateStore(b.CreateSelect(valid, entry, old), ptr);
  return true;
}

Cgen_llvm::Value Cgen_llvm::array_read(size_t array, Value address, uint32_t result_width, bool result_unsign) {
  if (array >= impl_->arrays.size() || address.width == 0 || result_width == 0) {
    return {};
  }
  const auto&  a     = impl_->arrays[array];
  auto&        b     = impl_->builder;
  auto*        valid = impl_->valid_address(address, a.size);
  auto*        index = b.CreateSelect(valid, cast_integer(b, impl_->get(address), 64, address.unsign), b.getInt64(0));
  llvm::Value* value = nullptr;
  if (a.packed) {
    const auto whole = static_cast<uint32_t>(a.bits * a.size);
    auto*      all   = b.CreateAlignedLoad(b.getIntNTy(whole), a.ptr, llvm::Align(8));
    value            = b.CreateLShr(all, cast_integer(b, b.CreateMul(index, b.getInt64(a.bits)), whole, true));
  } else {
    value = b.CreateLoad(b.getIntNTy(a.store_bits), b.CreateInBoundsGEP(a.ty, a.ptr, {b.getInt64(0), index}));
  }
  value = cast_integer(b, value, a.bits, true);
  value = b.CreateSelect(valid, value, llvm::ConstantInt::get(value->getType(), 0));  // out of range reads 0
  return impl_->remember(cast_integer(b, value, result_width, result_unsign), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::array_read_all(size_t array, uint32_t result_width, bool result_unsign) {
  if (array >= impl_->arrays.size() || result_width == 0) {
    return {};
  }
  const auto&  a     = impl_->arrays[array];
  auto&        b     = impl_->builder;
  const auto   whole = static_cast<uint32_t>(a.bits * a.size);
  llvm::Value* value = nullptr;
  if (a.packed || a.store_bits == a.bits) {
    value = b.CreateAlignedLoad(b.getIntNTy(whole), a.ptr, llvm::Align(1));
  } else {
    value = llvm::ConstantInt::get(b.getIntNTy(whole), 0);
    for (uint64_t i = 0; i < a.size; ++i) {
      llvm::Value* entry = b.CreateLoad(b.getIntNTy(a.store_bits), b.CreateConstInBoundsGEP2_64(a.ty, a.ptr, 0, i));
      entry              = cast_integer(b, cast_integer(b, entry, a.bits, true), whole, true);
      value              = b.CreateOr(value, b.CreateShl(entry, llvm::ConstantInt::get(entry->getType(), i * a.bits)));
    }
  }
  return impl_->remember(cast_integer(b, value, result_width, result_unsign), result_width, result_unsign);
}

void Cgen_llvm::bind_memory(std::string_view symbol, const Memory& memory) { impl_->memories.emplace(symbol, memory); }

bool Cgen_llvm::memory_commit(std::string_view symbol) {
  const auto found = impl_->memories.find(std::string(symbol));
  if (found == impl_->memories.end()) {
    impl_->error = "LLVM memory commit references an unbound memory";
    return false;
  }
  impl_->commit_memory(found->second);
  return true;
}

Cgen_llvm::Value Cgen_llvm::memory_read(std::string_view symbol, Value address, uint32_t result_width, bool result_unsign) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end() || address.width == 0 || result_width == 0) {
    return {};
  }
  const auto&  m     = it->second;
  auto&        b     = impl_->builder;
  // A proven address is inside [0, size) by construction: no check, no
  // out-of-range report, and the select below folds away.
  llvm::Value* valid = m.address_proven ? static_cast<llvm::Value*>(b.getTrue()) : impl_->valid_address(address, m.size);
  if (m.address_proven) {
    impl_->get(address);  // materialize the lazily loaded address at the same point the checked path does (dominance)
  }
  if (m.warn_site != no_site && !m.address_proven) {
    impl_->undefined_if(b.CreateNot(valid), m.warn_site);
  }
  auto* index = cast_integer(b, impl_->get(address), 64, address.unsign);
  auto* safe  = b.CreateSelect(valid, index, b.getInt64(0));
  auto* ptr   = b.CreateInBoundsGEP(b.getInt64Ty(), impl_->resource(m.data), b.CreateMul(safe, b.getInt64(word_count(m.bits))));
  llvm::Value* value = impl_->load_packed(ptr, 0, m.bits, "memory.read");
  for (uint32_t port = 0; port < std::max(m.forward, m.undefined); ++port) {
    auto* pending = impl_->pending_ptr(m, port);
    auto* active  = b.CreateICmpNE(b.CreateLoad(b.getInt8Ty(), impl_->fired_ptr(m, pending)), b.getInt8(0));
    auto* same    = b.CreateICmpEQ(index, b.CreateLoad(b.getInt64Ty(), impl_->word_ptr(pending, 3 * word_count(m.bits))));
    auto* data    = impl_->load_packed(pending, 0, m.bits, "memory.forward");
    auto* mask    = impl_->load_packed(pending, word_count(m.bits), m.bits, "memory.mask");
    auto* merged  = b.CreateOr(b.CreateAnd(value, b.CreateNot(mask)), b.CreateAnd(data, mask));
    if (port < m.undefined) {
      auto* old_block = b.GetInsertBlock();
      auto* collision = llvm::BasicBlock::Create(impl_->context, "memory.undefined", impl_->function);
      auto* done      = llvm::BasicBlock::Create(impl_->context, "memory.resolved", impl_->function);
      b.CreateCondBr(b.CreateAnd(valid, b.CreateAnd(active, same)), collision, done);
      b.SetInsertPoint(collision);
      auto* random      = impl_->random_value(m);
      auto* unspecified = b.CreateOr(b.CreateAnd(value, b.CreateNot(mask)), b.CreateAnd(random, mask));
      b.CreateBr(done);
      b.SetInsertPoint(done);
      auto* phi = b.CreatePHI(value->getType(), 2);
      phi->addIncoming(value, old_block);
      phi->addIncoming(unspecified, collision);
      value = phi;
    } else {
      value = b.CreateSelect(b.CreateAnd(active, same), merged, value);
    }
  }
  value = b.CreateSelect(valid, value, llvm::ConstantInt::get(value->getType(), 0));
  if (!m.address_proven && (address.width > 64 || (address.unsign && address.width == 64))) {
    // The shared Memory contract treats values outside int64's range as
    // unknown addresses; an ordinary in-range but out-of-array index reads 0.
    auto*      raw   = impl_->get(address);
    const auto width = std::max(65u, address.width);
    raw              = cast_integer(b, raw, width, address.unsign);
    auto* known
        = address.unsign
              ? b.CreateICmpULE(raw, llvm::ConstantInt::get(raw->getType(), uint64_t{INT64_MAX}))
              : b.CreateAnd(b.CreateICmpSLE(raw, llvm::ConstantInt::get(raw->getType(), INT64_MAX, true)),
                            b.CreateICmpSGE(raw, llvm::ConstantInt::get(raw->getType(), static_cast<uint64_t>(INT64_MIN), true)));
    auto* prior   = b.GetInsertBlock();
    auto* unknown = llvm::BasicBlock::Create(impl_->context, "memory.unknown_address", impl_->function);
    auto* done    = llvm::BasicBlock::Create(impl_->context, "memory.address_resolved", impl_->function);
    b.CreateCondBr(known, done, unknown);
    b.SetInsertPoint(unknown);
    auto* random = impl_->random_value(m);
    b.CreateBr(done);
    b.SetInsertPoint(done);
    auto* phi = b.CreatePHI(value->getType(), 2);
    phi->addIncoming(value, prior);
    phi->addIncoming(random, unknown);
    value = phi;
  }
  return impl_->remember(cast_integer(b, value, result_width, result_unsign), result_width, result_unsign);
}

Cgen_llvm::Value Cgen_llvm::memory_read_all(std::string_view symbol, uint32_t result_width, bool result_unsign) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end() || result_width == 0) {
    return {};
  }
  const auto& m = it->second;
  if (m.commit_before_read) {
    impl_->commit_memory(m);
  }
  auto& b    = impl_->builder;
  auto* data = impl_->resource(m.data);
  if (m.packed_value) {
    return impl_->remember(impl_->load_packed(data, 0, result_width, "resource.value"), result_width, result_unsign);
  }
  llvm::Value* result = llvm::ConstantInt::get(b.getIntNTy(result_width), 0);
  for (uint64_t i = 0; i < m.size; ++i) {
    auto* entry = impl_->load_packed(data, i * word_count(m.bits), m.bits, "memory.entry");
    entry       = cast_integer(b, entry, result_width, true);
    result      = b.CreateOr(result, b.CreateShl(entry, llvm::ConstantInt::get(entry->getType(), i * m.bits)));
  }
  return impl_->remember(result, result_width, result_unsign);
}

bool Cgen_llvm::memory_apply(std::string_view symbol, Value data) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end() || data.width == 0) {
    return false;
  }
  const auto& m     = it->second;
  auto&       b     = impl_->builder;
  auto*       value = impl_->get(data);
  auto*       ptr   = impl_->resource(m.data);
  if (m.packed_value) {
    impl_->store_packed(value, ptr, 0, data.width);
    return true;
  }
  for (uint64_t i = 0; i < m.size; ++i) {
    auto* entry = b.CreateLShr(value, llvm::ConstantInt::get(value->getType(), i * m.bits));
    impl_->store_packed(cast_integer(b, entry, m.bits, true), ptr, i * word_count(m.bits), m.bits);
  }
  return true;
}

bool Cgen_llvm::memory_clear(std::string_view symbol) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end()) {
    return false;
  }
  const auto& m = it->second;
  for (uint32_t port = 0; port < m.writes; ++port) {
    impl_->builder.CreateStore(impl_->builder.getInt8(0), impl_->fired_ptr(m, impl_->pending_ptr(m, port)));
  }
  return true;
}

bool Cgen_llvm::memory_stage_whole(std::string_view symbol, Value enable, Value force, Value data) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end() || !memory_apply(symbol, data)) {
    return false;
  }
  const auto& m      = it->second;
  auto&       b      = impl_->builder;
  auto*       wen    = impl_->get(enable);
  auto*       rst    = impl_->get(force);
  auto*       active = b.CreateICmpNE(wen, llvm::ConstantInt::get(wen->getType(), 0));
  if (m.gated) {
    active = b.CreateAnd(active, b.CreateICmpNE(b.CreateLoad(b.getInt64Ty(), impl_->resource(m.gate)), b.getInt64(0)));
  }
  active = b.CreateOr(active, b.CreateICmpNE(rst, llvm::ConstantInt::get(rst->getType(), 0)));
  b.CreateStore(b.CreateZExt(active, b.getInt64Ty()), impl_->resource(m.pending));
  return true;
}

bool Cgen_llvm::memory_stage_write(std::string_view symbol, Value enable, Value address, Value data) {
  const auto it = impl_->memories.find(std::string(symbol));
  if (it == impl_->memories.end() || data.width == 0 || enable.width == 0 || address.width == 0) {
    return false;
  }
  const auto&  m         = it->second;
  auto&        b         = impl_->builder;
  auto*        wen       = impl_->get(enable);
  auto*        mask_type = b.getIntNTy(m.bits);
  llvm::Value* mask      = llvm::ConstantInt::get(mask_type, 0);
  for (uint32_t lane = 0; lane < m.lanes; ++lane) {
    llvm::Value* active;
    if (m.lanes == 1) {
      active = b.CreateICmpNE(wen, llvm::ConstantInt::get(wen->getType(), 0));
    } else if (lane >= enable.width) {
      active = enable.unsign ? b.getFalse() : b.CreateICmpSLT(wen, llvm::ConstantInt::get(wen->getType(), 0));
    } else {
      active = b.CreateTrunc(b.CreateLShr(wen, llvm::ConstantInt::get(wen->getType(), lane)), b.getInt1Ty());
    }
    auto lane_mask = llvm::APInt::getBitsSet(m.bits, lane * (m.bits / m.lanes), (lane + 1) * (m.bits / m.lanes));
    mask = b.CreateOr(mask,
                      b.CreateSelect(active, llvm::ConstantInt::get(mask_type, lane_mask), llvm::ConstantInt::get(mask_type, 0)));
  }
  llvm::Value* in_range = m.address_proven ? static_cast<llvm::Value*>(b.getTrue()) : impl_->valid_address(address, m.size);
  if (m.address_proven) {
    impl_->get(address);  // see memory_read: keep the lazy load at its original position
  }
  auto* enabled = b.CreateICmpNE(mask, llvm::ConstantInt::get(mask_type, 0));
  if (m.gated) {
    enabled = b.CreateAnd(enabled, b.CreateICmpNE(b.CreateLoad(b.getInt64Ty(), impl_->resource(m.gate)), b.getInt64(0)));
  }
  if (m.warn_site != no_site && !m.address_proven) {
    impl_->undefined_if(b.CreateAnd(enabled, b.CreateNot(in_range)), m.warn_site);
  }
  auto* valid = b.CreateAnd(in_range, enabled);
  if (m.direct_write) {
    // ABI inputs are cached lazily. Materialize the data before branching so
    // later reads/writes sharing this input are dominated by its definition.
    auto* write_data = impl_->get(data);
    auto* write      = llvm::BasicBlock::Create(impl_->context, "memory.write", impl_->function);
    auto* done       = llvm::BasicBlock::Create(impl_->context, "memory.write.done", impl_->function);
    b.CreateCondBr(valid, write, done);
    b.SetInsertPoint(write);
    auto*        index = cast_integer(b, impl_->get(address), 64, address.unsign);
    auto*        ptr   = b.CreateGEP(b.getInt64Ty(), impl_->resource(m.data), b.CreateMul(index, b.getInt64(word_count(m.bits))));
    llvm::Value* next  = write_data;
    if (m.lanes > 1) {
      auto* old = impl_->load_packed(ptr, 0, m.bits, "memory.old");
      next      = b.CreateOr(b.CreateAnd(old, b.CreateNot(mask)), b.CreateAnd(write_data, mask));
    }
    impl_->store_packed(next, ptr, 0, m.bits);
    b.CreateBr(done);
    b.SetInsertPoint(done);
    return true;
  }
  auto* pending = impl_->pending_ptr(m, m.port);
  impl_->store_packed(impl_->get(data), pending, 0, m.bits);
  impl_->store_packed(mask, pending, word_count(m.bits), m.bits);
  impl_->store_packed(llvm::ConstantInt::get(mask_type, 0), pending, 2 * word_count(m.bits), m.bits);
  b.CreateStore(cast_integer(b, impl_->get(address), 64, address.unsign), impl_->word_ptr(pending, 3 * word_count(m.bits)));
  b.CreateStore(b.CreateZExt(valid, b.getInt8Ty()), impl_->fired_ptr(m, pending));
  return true;
}

bool Cgen_llvm::undefined_if(Value condition, size_t site) {
  auto* hit = impl_->get(condition);
  if (hit == nullptr) {
    return false;
  }
  impl_->undefined_if(impl_->builder.CreateICmpNE(hit, llvm::ConstantInt::get(hit->getType(), 0)), site);
  return true;
}

bool Cgen_llvm::add_output(size_t index, Value value, std::string& error) {
  if (impl_->state_abi) {
    error = "state ABI requires add_state_output";
    return false;
  }
  if (value.width == 0 || impl_->get(value) == nullptr) {
    error = impl_->error.empty() ? "invalid LLVM color output" : impl_->error;
    return false;
  }
  // Retain the publication point until the complete output layout is known.
  // Packed buffers are disjoint from inputs/resources, so publishing here
  // cannot change a later computation. Deferring every store/pack to the
  // return kept all independent outputs live together (and caused spills).
  // This marker is removed by seal, before verification or optimization.
  auto* anchor = new llvm::FreezeInst(impl_->get(value), "output.anchor", impl_->builder.GetInsertBlock());
  impl_->output_values.push_back({index, value, anchor});
  return true;
}

bool Cgen_llvm::bind_storage_input(size_t index, const Storage& storage, std::string& error) {
  if (impl_->state_abi || impl_->scalar_abi || index >= impl_->input_types.size() || storage.width == 0
      || storage.width != impl_->input_types[index].first) {
    error = "invalid LLVM storage input";
    return false;
  }
  if (impl_->input_layout_ready || impl_->values[index] != nullptr) {
    error = "LLVM storage inputs must be bound before any input is used";
    return false;
  }
  impl_->input_storage[index] = storage;
  return true;
}

bool Cgen_llvm::is_storage_input(size_t index) const {
  return index < impl_->input_storage.size() && impl_->input_storage[index].has_value();
}

bool Cgen_llvm::add_storage_output(size_t index, Value value, const Storage& dest, const std::optional<Storage>& compare,
                                   std::string& error, bool report_changed, const std::vector<Change_effect>& effects,
                                   std::optional<Value> guard) {
  if (guard && (guard->width != 1 || impl_->get(*guard) == nullptr)) {
    error = "invalid LLVM storage output guard";
    return false;
  }
  if (impl_->state_abi || impl_->scalar_abi || dest.width == 0 || (compare && compare->width != dest.width)) {
    error = "invalid LLVM storage output";
    return false;
  }
  if (value.width == 0 || impl_->get(value) == nullptr) {
    error = impl_->error.empty() ? "invalid LLVM color output" : impl_->error;
    return false;
  }
  // An object this kernel also reads (an in-place register's Q): load the
  // old value now, so every read of it -- earlier or later -- sees the value
  // before this store. The store then publishes here like any output instead
  // of waiting for the end, which kept every in-place next-state live across
  // the whole kernel (picorv32: 57 registers, a 4 KB spill frame).
  // The same OBJECT, not merely the same table entry: one native frame base
  // serves every register and slot (Storage::offset), and matching on the
  // resource alone loaded every input before the first store (picorv32: all
  // loads at the kernel entry, +250 spills).
  const auto bytes_of = [&](const Storage& st) {
    const size_t begin = st.offset + st.element * Impl::storage_bytes(st);
    return std::pair{begin, begin + Impl::storage_bytes(st)};
  };
  const auto [dest_begin, dest_end] = bytes_of(dest);
  for (size_t input = 0; input < impl_->input_storage.size(); ++input) {
    const auto& in = impl_->input_storage[input];
    if (!in || in->resource != dest.resource) {
      continue;
    }
    const auto [in_begin, in_end] = bytes_of(*in);
    if (in_begin < dest_end && dest_begin < in_end) {
      (void)impl_->get(this->input(input));
    }
  }
  auto* anchor = new llvm::FreezeInst(impl_->get(value), "output.anchor", impl_->builder.GetInsertBlock());
  impl_->output_values.push_back({index, value, anchor, dest, compare, report_changed || !effects.empty(), effects, guard});
  return true;
}

bool Cgen_llvm::speculate_input(Value value, uint64_t inactive) {
  // Look through widening resizes: the input then holds the same value.
  while (value.id < impl_->deferred_casts.size() && impl_->deferred_casts[value.id] && value.id >= impl_->input_types.size()) {
    const auto source = *impl_->deferred_casts[value.id];
    if (source.width > value.width) {
      return false;  // a narrowing view does not pin the whole input
    }
    value = source;
  }
  if (value.id >= impl_->input_types.size() || value.width == 0 || value.width > 64 || impl_->state_abi || impl_->scalar_abi
      || (value.width < 64 && (inactive >> value.width) != 0)) {
    return false;
  }
  const auto [it, inserted] = impl_->speculations.try_emplace(value.id, inactive);
  if (!inserted && it->second != inactive) {
    impl_->speculations.erase(it);  // two readings of one net disagree: leave it dynamic
    return false;
  }
  return true;
}

bool Cgen_llvm::add_state_output(size_t word, size_t previous_word, Value value, const std::vector<Dirty_mask>& dirty,
                                 std::string& error, int byte, bool immediate) {
  if (byte < -1
      || (byte >= 0
          && (value.width == 0 || value.width > 32 || byte > 7
              || (static_cast<unsigned>(byte) % (std::bit_ceil(std::max(8u, value.width)) / 8)) != 0))) {
    error = "invalid LLVM state spill offset";
    return false;
  }
  const auto fits
      = [&](size_t offset) { return offset <= impl_->state_words && word_count(value.width) <= impl_->state_words - offset; };
  if (!impl_->state_abi || value.width == 0 || !fits(word) || !fits(previous_word) || impl_->get(value) == nullptr) {
    error = "invalid LLVM state output";
    return false;
  }
  for (const auto& mask : dirty) {
    if (mask.word >= impl_->state_words) {
      error = "LLVM dirty mask is outside its allocation";
      return false;
    }
  }
  if (immediate && dirty.empty()) {  // the store seal() would make, now
    impl_->pin_state_inputs(word,
                            byte >= 0 ? static_cast<unsigned>(byte) * 8 : 0,
                            byte >= 0 ? std::bit_ceil(std::max(8u, value.width)) : uint64_t{64} * word_count(value.width));
    if (byte >= 0) {
      auto* type = impl_->builder.getIntNTy(std::bit_ceil(std::max(8u, value.width)));
      impl_->builder.CreateStore(impl_->builder.CreateZExtOrBitCast(impl_->get(value), type), impl_->spill_ptr(word, byte));
    } else {
      impl_->store_packed(impl_->get(value), impl_->outputs, word, value.width);
    }
    return true;
  }
  impl_->state_outputs.push_back({word, previous_word, byte, value, dirty});
  return true;
}

bool Cgen_llvm::add_state_output_if(Value guard, bool when_zero, size_t word, Value value, std::string& error,
                                    const std::vector<Dirty_mask>& dirty, bool immediate) {
  if (!impl_->state_abi || value.width == 0 || guard.width == 0 || word > impl_->state_words
      || word_count(value.width) > impl_->state_words - word || impl_->get(value) == nullptr || impl_->get(guard) == nullptr) {
    error = "invalid guarded LLVM state output";
    return false;
  }
  for (const auto& mask : dirty) {
    if (mask.word >= impl_->state_words) {
      error = "LLVM dirty mask is outside its allocation";
      return false;
    }
  }
  if (immediate && dirty.empty()) {  // the branch seal() would make for this guard, now
    impl_->pin_state_inputs(word, 0, uint64_t{64} * word_count(value.width));
    auto&           b     = impl_->builder;
    auto*           cond  = impl_->get(guard);
    auto*           zero  = llvm::ConstantInt::get(cond->getType(), 0);
    auto*           taken = when_zero ? b.CreateICmpEQ(cond, zero) : b.CreateICmpNE(cond, zero);
    auto*           fn    = b.GetInsertBlock()->getParent();
    auto*           then  = llvm::BasicBlock::Create(impl_->context, "state.update", fn);
    auto*           cont  = llvm::BasicBlock::Create(impl_->context, "state.keep", fn);
    // A guarded store is a register update: most are skipped most cycles. Marking the update unlikely moves it out of
    // line, so the common path falls through instead of jumping over every one.
    llvm::MDBuilder md_w(impl_->context);
    b.CreateCondBr(taken,
                   then,
                   cont,
                   livehd::debug::env<"LHD_SIM_LLVM_LIKELY_UPDATE">() != nullptr ? nullptr : md_w.createBranchWeights(1, 255));
    b.SetInsertPoint(then);
    impl_->store_packed(impl_->get(value), impl_->outputs, word, value.width);
    b.CreateBr(cont);
    b.SetInsertPoint(cont);
    return true;
  }
  impl_->guarded_outputs.push_back({guard, when_zero, word, value, dirty});
  return true;
}

bool Cgen_llvm::add_state_lane_if(Value guard, bool when_zero, size_t word, uint32_t width, Value position, uint32_t len,
                                  Value lane, std::string& error) {
  if (!impl_->state_abi || width == 0 || len == 0 || len > 64 || word > impl_->state_words
      || word_count(width) > impl_->state_words - word || impl_->get(position) == nullptr || impl_->get(lane) == nullptr
      || (guard.width != 0 && impl_->get(guard) == nullptr)) {
    error = "invalid LLVM state lane store";
    return false;
  }
  // Stored in place, now. A wide register written at a constant position touches only the one or two words the
  // lane covers (lane_buffer_insert's aligned store / read-modify-write): pin just those, not every word.
  {
    uint64_t pin_first = 0;
    uint64_t pin_words = word_count(width);
    if (width > 128) {
      const auto* at = llvm::dyn_cast<llvm::ConstantInt>(impl_->get(position));
      if (at != nullptr && at->getBitWidth() <= 64 && at->getZExtValue() < width) {
        const uint64_t pos  = at->getZExtValue();
        const uint64_t last = std::min<uint64_t>((pos + len - 1) / 64, pin_words - 1);
        pin_first           = pos / 64;
        pin_words           = last - pin_first + 1;
      }
    }
    impl_->pin_state_inputs(word + static_cast<size_t>(pin_first), 0, uint64_t{64} * pin_words);
  }
  auto&             b    = impl_->builder;
  llvm::BasicBlock* cont = nullptr;
  if (guard.width != 0) {
    auto* cond  = impl_->get(guard);
    auto* zero  = llvm::ConstantInt::get(cond->getType(), 0);
    auto* taken = when_zero ? b.CreateICmpEQ(cond, zero) : b.CreateICmpNE(cond, zero);
    auto* fn    = b.GetInsertBlock()->getParent();
    auto* then  = llvm::BasicBlock::Create(impl_->context, "state.lane", fn);
    cont        = llvm::BasicBlock::Create(impl_->context, "state.keep", fn);
    llvm::MDBuilder md_w(impl_->context);
    b.CreateCondBr(taken,
                   then,
                   cont,
                   livehd::debug::env<"LHD_SIM_LLVM_LIKELY_UPDATE">() != nullptr ? nullptr : md_w.createBranchWeights(1, 255));
    b.SetInsertPoint(then);
  }
  // the register's words are a lane buffer for the duration of the store
  impl_->lane_buffers.push_back({impl_->word_ptr(impl_->outputs, word), width});
  if (!lane_buffer_insert(impl_->lane_buffers.size() - 1, position, len, lane)) {
    error = impl_->error.empty() ? "lane store" : impl_->error;
    return false;
  }
  if (cont != nullptr) {
    b.CreateBr(cont);
    b.SetInsertPoint(cont);
  }
  return true;
}

bool Cgen_llvm::merge_state_words(size_t destination, size_t source, size_t words, std::string& error) {
  if (!impl_->state_abi || destination > impl_->state_words || source > impl_->state_words
      || words > impl_->state_words - destination || words > impl_->state_words - source
      || (destination < source + words && source < destination + words && words != 0)) {
    error = "LLVM state merge is outside its allocation or overlaps";
    return false;
  }
  auto& b = impl_->builder;
  for (size_t i = 0; i < words; ++i) {
    auto* from = impl_->word_ptr(impl_->outputs, source + i);
    impl_->or_state_word(destination + i, b.CreateLoad(b.getInt64Ty(), from));
    b.CreateStore(b.getInt64(0), from);
  }
  return true;
}

bool Cgen_llvm::commit_state(size_t source, const std::vector<State_span>& spans, std::string& error) {
  if (spans.size() <= 8) {
    for (const auto& span : spans) {
      if (!copy_state(span.word, source, span.words, error)) {
        return false;
      }
      source += span.words;
    }
    return true;
  }

  // The source is contiguous. Keep the emitted commit code bounded even
  // for a many-core design with thousands of scattered destinations.
  std::vector<uint64_t> rows;
  size_t                total = 0;
  for (const auto& span : spans) {
    if (span.word >= source || span.words == 0 || span.words > source - span.word || source > impl_->state_words
        || span.words > impl_->state_words - source - total) {
      error = "LLVM commit range is outside its state banks";
      return false;
    }
    rows.push_back(span.word);
    total += span.words;
    rows.push_back(total);
  }
  auto& b    = impl_->builder;
  auto* data = llvm::ConstantDataArray::get(impl_->context, llvm::ArrayRef<uint64_t>(rows));
  auto* table
      = new llvm::GlobalVariable(*impl_->module, data->getType(), true, llvm::GlobalValue::PrivateLinkage, data, "commit.spans");
  auto* pre     = b.GetInsertBlock();
  auto* fn      = pre->getParent();
  auto* range   = llvm::BasicBlock::Create(impl_->context, "commit.range", fn);
  auto* copy    = llvm::BasicBlock::Create(impl_->context, "commit.word", fn);
  auto* advance = llvm::BasicBlock::Create(impl_->context, "commit.next", fn);
  auto* done    = llvm::BasicBlock::Create(impl_->context, "commit.done", fn);
  auto* i64     = b.getInt64Ty();
  auto* src     = impl_->word_ptr(impl_->inputs, source);
  b.CreateBr(range);
  b.SetInsertPoint(range);
  auto* row   = b.CreatePHI(i64, 2);
  auto* start = b.CreatePHI(i64, 2);
  row->addIncoming(b.getInt64(0), pre);
  start->addIncoming(b.getInt64(0), pre);
  auto* addr = b.CreateInBoundsGEP(i64, table, row);
  auto* dest = b.CreateInBoundsGEP(i64, impl_->outputs, b.CreateLoad(i64, addr));
  auto* end  = b.CreateLoad(i64, b.CreateConstInBoundsGEP1_64(i64, addr, 1));
  b.CreateBr(copy);
  b.SetInsertPoint(copy);
  auto* i = b.CreatePHI(i64, 2);
  i->addIncoming(start, range);
  auto* value = b.CreateAlignedLoad(i64, b.CreateInBoundsGEP(i64, src, i), llvm::Align(8));
  b.CreateAlignedStore(value, b.CreateInBoundsGEP(i64, dest, b.CreateSub(i, start)), llvm::Align(8));
  auto* next = b.CreateAdd(i, b.getInt64(1));
  i->addIncoming(next, copy);
  b.CreateCondBr(b.CreateICmpEQ(next, end), advance, copy);
  b.SetInsertPoint(advance);
  auto* next_row = b.CreateAdd(row, b.getInt64(2));
  row->addIncoming(next_row, advance);
  start->addIncoming(end, advance);
  b.CreateCondBr(b.CreateICmpEQ(next_row, b.getInt64(rows.size())), done, range);
  b.SetInsertPoint(done);
  return true;
}

bool Cgen_llvm::copy_state(size_t destination, size_t source, size_t words, std::string& error) {
  if (!impl_->state_abi || destination > impl_->state_words || source > impl_->state_words
      || words > impl_->state_words - destination || words > impl_->state_words - source
      || words > std::numeric_limits<uint64_t>::max() / sizeof(uint64_t)) {
    error = "LLVM state copy is outside its allocation";
    return false;
  }
  if (words == 0 || destination == source) {
    return true;
  }
  if (destination < source + words && source < destination + words) {
    error = "LLVM state copy spans overlap";
    return false;
  }
  // Word loads and stores, not llvm.memcpy: write_module expands every memory intrinsic into a loop
  // (an object may not call libc), and that expansion copies BYTE by byte -- a 46-word register bank
  // cost 368 load/store pairs per clock. Short copies are straight-line (the backend merges
  // neighbours into vector moves); long ones are a word loop the vectorizer may widen.
  auto& b   = impl_->builder;
  auto* i64 = b.getInt64Ty();
  auto* dst = impl_->word_ptr(impl_->outputs, destination);
  auto* src = impl_->word_ptr(impl_->inputs, source);
  if (words <= 32) {
    std::vector<llvm::Value*> loaded;
    for (size_t w = 0; w < words; ++w) {
      loaded.push_back(b.CreateAlignedLoad(i64, b.CreateConstInBoundsGEP1_64(i64, src, w), llvm::Align(8)));
    }
    for (size_t w = 0; w < words; ++w) {
      b.CreateAlignedStore(loaded[w], b.CreateConstInBoundsGEP1_64(i64, dst, w), llvm::Align(8));
    }
    return true;
  }
  auto* pre  = b.GetInsertBlock();
  auto* fn   = pre->getParent();
  auto* loop = llvm::BasicBlock::Create(impl_->context, "copy", fn);
  auto* done = llvm::BasicBlock::Create(impl_->context, "copy.done", fn);
  b.CreateBr(loop);
  b.SetInsertPoint(loop);
  auto* index = b.CreatePHI(i64, 2, "copy.i");
  index->addIncoming(b.getInt64(0), pre);
  auto* word = b.CreateAlignedLoad(i64, b.CreateInBoundsGEP(i64, src, index), llvm::Align(8));
  b.CreateAlignedStore(word, b.CreateInBoundsGEP(i64, dst, index), llvm::Align(8));
  auto* next = b.CreateAdd(index, b.getInt64(1), "", true, true);
  index->addIncoming(next, loop);
  b.CreateCondBr(b.CreateICmpULT(next, b.getInt64(words)), loop, done);
  b.SetInsertPoint(done);
  return true;
}

size_t Cgen_llvm::instruction_count() const {
  size_t count = 0;
  if (impl_ && impl_->module) {
    for (const auto& fn : *impl_->module) {
      for (const auto& block : fn) {
        count += block.size();
      }
    }
  }
  return count;
}

bool Cgen_llvm::write_object(std::string_view path, std::string& error, bool track_changed, std::string_view cache_path,
                             bool* reused, bool dump_bitcode) {
  impl_->cache_path   = cache_path;
  impl_->cache_reused = reused;
  if (reused != nullptr) {
    *reused = false;
  }
  return write_module(path, error, track_changed, true, dump_bitcode);
}

Cgen_llvm::Cgen_llvm(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

namespace {
std::string object_digest(llvm::StringRef bytes) {
  llvm::SHA256 hash;
  hash.update(bytes);
  const auto result = hash.final();
  return {reinterpret_cast<const char*>(result.data()), result.size()};
}

std::string kernel_digest(llvm::SHA256& hash) {
  hash.update(std::to_string(livehd::kCgenSrcSalt));
  hash.update(std::to_string(branch_min_cost()));
  hash.update(shrink_enabled() ? "shrink" : "keep");
  hash.update(llvm_debug_args());
  hash.update(std::to_string(remat_distance()));
  const auto result = hash.final();
  return {reinterpret_cast<const char*>(result.data()), result.size()};
}

// Both the recipe and the actual object must match before reporting a hit.
bool cached_kernel(std::string_view path, std::string_view cache, llvm::StringRef key, size_t* count) {
  auto meta = llvm::MemoryBuffer::getFile(cache);
  if (!meta || (*meta)->getBufferSize() != 64 + (count ? sizeof(*count) : 0) || (*meta)->getBuffer().take_front(32) != key) {
    return false;
  }
  auto object = llvm::MemoryBuffer::getFile(path);
  if (!object || (*meta)->getBuffer().substr(32, 32) != object_digest((*object)->getBuffer())) {
    return false;
  }
  if (count) {
    std::memcpy(count, (*meta)->getBufferStart() + 64, sizeof(*count));
  }
  return true;
}

llvm::GetElementPtrInst* kernel_address(llvm::Instruction& inst, llvm::Function& fn) {
  auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst);
  if (gep && gep->getPointerOperand() == fn.getArg(0)
      && (gep->getSourceElementType()->isIntegerTy(64) || gep->getSourceElementType()->isIntegerTy(8)) && gep->getNumIndices() == 1
      && llvm::isa<llvm::ConstantInt>(gep->getOperand(1)) && gep->getOperand(1)->getType()->isIntegerTy(64)) {
    return gep;
  }
  return nullptr;
}
// Activity marks have the shape "changed ? reader_mask : 0". Preserve the
// mask for each occurrence, including when the pattern comes from DUT logic.
llvm::SelectInst* kernel_mask(llvm::Instruction& inst) {
  auto* sel = llvm::dyn_cast<llvm::SelectInst>(&inst);
  if (sel && sel->getType()->isIntegerTy(64) && llvm::isa<llvm::ConstantInt>(sel->getTrueValue())
      && llvm::isa<llvm::ConstantInt>(sel->getFalseValue()) && llvm::cast<llvm::ConstantInt>(sel->getFalseValue())->isZero()) {
    return sel;
  }
  return nullptr;
}

llvm::CallInst* kernel_const_slot(llvm::Instruction& inst) {
  auto* call = llvm::dyn_cast<llvm::CallInst>(&inst);
  if (call && call->getCalledFunction() != nullptr && call->getCalledFunction()->getName() == "__lhd_const_slot"
      && call->arg_size() == 1 && llvm::isa<llvm::ConstantInt>(call->getArgOperand(0))) {
    return call;
  }
  return nullptr;
}

struct Binding_columns {
  std::vector<size_t> anchors, column;
};

// Addresses that shift together use one pointer. Masks and bound constants with
// the same value in each row use one scalar. Invariant columns stay constants in the body.
Binding_columns binding_columns(const std::vector<Cgen_llvm::Kernel_binding>& rows,
                                std::vector<uint64_t> Cgen_llvm::Kernel_binding::* member, bool addresses) {
  const auto&     first = rows.front().*member;
  Binding_columns plan;
  plan.column.assign(first.size(), first.size());
  std::map<std::vector<uint64_t>, size_t> groups;
  for (size_t i = 0; i < first.size() && rows.size() > 1; ++i) {
    std::vector<uint64_t> values;
    values.reserve(rows.size());
    for (const auto& row : rows) {
      const auto value = (row.*member)[i];
      values.push_back(addresses ? value - first[i] : value);
    }
    if (std::ranges::all_of(values, [&](uint64_t v) { return v == values.front(); })) {
      continue;
    }
    auto [it, added] = groups.try_emplace(std::move(values), plan.anchors.size());
    if (added) {
      plan.anchors.push_back(i);
    }
    plan.column[i] = it->second;
  }
  return plan;
}
}  // namespace

bool Cgen_llvm::encode_kernel(std::string& bitcode, Kernel_binding& binding, std::string& error) {
  if (!seal(error, true)) {
    return false;
  }
  auto& fn = *impl_->function;
  bitcode.clear();
  binding.byte_offsets.clear();
  binding.masks.clear();
  binding.constants.clear();
  binding.name = fn.getName().str();
  fn.setName("__kernel");
  std::vector<std::pair<llvm::Use*, llvm::Value*>> originals;
  const auto                                       replace = [&](llvm::Use& use, uint64_t value) {
    originals.emplace_back(&use, use.get());
    use.set(impl_->builder.getInt64(value));
  };
  std::unordered_map<uint64_t, size_t> slots;
  for (auto& block : fn) {
    for (auto& inst : block) {
      if (auto* gep = kernel_address(inst, fn)) {
        const auto offset = llvm::cast<llvm::ConstantInt>(gep->getOperand(1))->getZExtValue()
                            * (gep->getSourceElementType()->getIntegerBitWidth() / 8);
        auto [it, added]  = slots.try_emplace(offset, slots.size());
        if (added) {
          binding.byte_offsets.push_back(offset);
        }
        replace(gep->getOperandUse(1), it->second);
      } else if (auto* mask = kernel_mask(inst)) {
        binding.masks.push_back(llvm::cast<llvm::ConstantInt>(mask->getTrueValue())->getZExtValue());
        replace(mask->getOperandUse(1), 1);
      } else if (auto* cslot = kernel_const_slot(inst)) {
        const size_t idx = llvm::cast<llvm::ConstantInt>(cslot->getArgOperand(0))->getZExtValue();
        if (idx >= impl_->bound_constants.size()) {
          error = "native kernel constant slot out of range";
          return false;
        }
        binding.constants.push_back(impl_->bound_constants[idx]);
        replace(cslot->getArgOperandUse(0), binding.constants.size() - 1);
      }
    }
  }
  llvm::raw_string_ostream stream(bitcode);
  llvm::WriteBitcodeToFile(*impl_->module, stream);
  for (auto [use, value] : originals) {
    use->set(value);
  }
  fn.setName(binding.name);
  return true;
}

bool Cgen_llvm::write_kernel_group(std::string_view bitcode, const std::vector<Kernel_binding>& instances, std::string_view path,
                                   std::string_view cache_path, bool dump_bitcode, size_t& instructions, std::string& error) {
  if (instances.empty()) {
    error = "a native kernel group needs an entry point";
    return false;
  }
  std::string key;
  if (!cache_path.empty()) {
    llvm::SHA256 hash;
    const auto   field = [&](llvm::StringRef bytes) {
      const uint64_t length = bytes.size();
      hash.update(llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(&length), sizeof(length)));
      hash.update(bytes);
    };
    field("native kernel group byte offsets+constants");
    field(llvm::sys::getDefaultTargetTriple());
    field(bitcode);
    for (const auto& instance : instances) {
      field(instance.name);
      field({reinterpret_cast<const char*>(instance.byte_offsets.data()), instance.byte_offsets.size() * sizeof(uint64_t)});
      field({reinterpret_cast<const char*>(instance.masks.data()), instance.masks.size() * sizeof(uint64_t)});
      field({reinterpret_cast<const char*>(instance.constants.data()), instance.constants.size() * sizeof(uint64_t)});
    }
    key = kernel_digest(hash);
    if (!dump_bitcode && cached_kernel(path, cache_path, key, &instructions)) {
      return true;
    }
  }
  Cgen_llvm k(std::make_unique<Impl>());
  auto&     impl      = *k.impl_;
  impl.binding_digest = std::move(key);
  auto parsed         = llvm::parseBitcodeFile(llvm::MemoryBufferRef(bitcode, "state.kernel"), impl.context);
  if (!parsed) {
    error = llvm::toString(parsed.takeError());
    return false;
  }
  impl.module = std::move(*parsed);
  auto* fn    = impl.module->getFunction("__kernel");
  if (fn == nullptr || fn->arg_size() != 2) {
    error = "invalid native kernel shape";
    return false;
  }
  auto&       b     = impl.builder;
  const auto& first = instances.front();
  for (const auto& instance : instances) {
    if (instance.byte_offsets.size() != first.byte_offsets.size() || instance.masks.size() != first.masks.size()
        || instance.constants.size() != first.constants.size()) {
      error = "inconsistent native kernel binding";
      return false;
    }
  }
  auto* word = b.getInt64Ty();

  const auto                addresses  = binding_columns(instances, &Kernel_binding::byte_offsets, true);
  const auto                masks      = binding_columns(instances, &Kernel_binding::masks, false);
  const auto                constants  = binding_columns(instances, &Kernel_binding::constants, false);
  auto*                     entry_type = fn->getFunctionType();
  const bool                table      = addresses.anchors.size() + masks.anchors.size() + constants.anchors.size() > 6;
  std::vector<llvm::Value*> bases, mask_args, const_args;
  if (instances.size() > 1) {
    std::vector<llvm::Type*> params(2 + (table ? 1 : addresses.anchors.size()), b.getPtrTy());
    if (!table) {
      params.insert(params.end(), masks.anchors.size() + constants.anchors.size(), word);
    }
    auto* body = llvm::Function::Create(llvm::FunctionType::get(b.getVoidTy(), params, false),
                                        llvm::GlobalValue::ExternalLinkage,
                                        first.name + ".shared",
                                        *impl.module);
    body->setVisibility(llvm::GlobalValue::HiddenVisibility);
    body->addFnAttr(llvm::Attribute::NoInline);
    fn->getArg(0)->replaceAllUsesWith(body->getArg(0));
    fn->getArg(1)->replaceAllUsesWith(body->getArg(1));
    body->splice(body->end(), fn);
    fn->eraseFromParent();
    fn = body;
    b.SetInsertPoint(&*fn->getEntryBlock().getFirstInsertionPt());
    auto argument = [&](size_t index) -> llvm::Value* {
      if (table) {
        return b.CreateLoad(word, b.CreateConstInBoundsGEP1_64(word, fn->getArg(2), index));
      }
      return fn->getArg(2 + index);
    };
    for (size_t r = 0; r < addresses.anchors.size(); ++r) {
      auto* value = argument(r);
      bases.push_back(table ? b.CreateInBoundsGEP(b.getInt8Ty(), fn->getArg(0), value) : value);
    }
    for (size_t m = 0; m < masks.anchors.size(); ++m) {
      mask_args.push_back(argument(addresses.anchors.size() + m));
    }
    for (size_t c = 0; c < constants.anchors.size(); ++c) {
      const_args.push_back(argument(addresses.anchors.size() + masks.anchors.size() + c));
    }
  } else {
    fn->setName(first.name);
  }

  size_t                       next_mask  = 0;
  size_t                       next_const = 0;
  std::vector<llvm::CallInst*> const_calls;
  for (auto& block : *fn) {
    for (auto& inst : block) {
      if (auto* gep = kernel_address(inst, *fn)) {
        const size_t i = llvm::cast<llvm::ConstantInt>(gep->getOperand(1))->getZExtValue();
        if (i >= first.byte_offsets.size()) {
          error = "native kernel state slot has no binding";
          return false;
        }
        uint64_t offset = first.byte_offsets[i];
        if (addresses.column[i] < bases.size()) {
          gep->setOperand(0, bases[addresses.column[i]]);
          offset -= first.byte_offsets[addresses.anchors[addresses.column[i]]];
        }
        gep->setSourceElementType(b.getInt8Ty());
        gep->setResultElementType(b.getInt8Ty());
        gep->setOperand(1, b.getInt64(offset));
      } else if (auto* select = kernel_mask(inst)) {
        if (next_mask >= first.masks.size()) {
          error = "native kernel mask has no binding";
          return false;
        }
        const size_t col = masks.column[next_mask];
        select->setTrueValue(col < mask_args.size() ? mask_args[col] : b.getInt64(first.masks[next_mask]));
        ++next_mask;
      } else if (auto* cslot = kernel_const_slot(inst)) {
        if (next_const >= first.constants.size()) {
          error = "native kernel constant has no binding";
          return false;
        }
        const size_t col  = constants.column[next_const];
        llvm::Value* repl = col < const_args.size() ? const_args[col] : b.getInt64(first.constants[next_const]);
        cslot->replaceAllUsesWith(repl);
        const_calls.push_back(cslot);
        ++next_const;
      }
    }
  }
  for (auto* cslot : const_calls) {
    cslot->eraseFromParent();
  }
  if (auto* decl = impl.module->getFunction("__lhd_const_slot")) {
    if (!decl->use_empty()) {
      error = "unresolved native kernel constant slot";
      return false;
    }
    decl->eraseFromParent();
  }
  if (instances.size() > 1) {
    for (const auto& instance : instances) {
      auto* wrapper = llvm::Function::Create(entry_type, llvm::GlobalValue::ExternalLinkage, instance.name, *impl.module);
      b.SetInsertPoint(llvm::BasicBlock::Create(impl.context, "entry", wrapper));
      std::vector<llvm::Value*> args{wrapper->getArg(0), wrapper->getArg(1)};
      if (table) {
        std::vector<uint64_t> offsets;
        for (const auto i : addresses.anchors) {
          offsets.push_back(instance.byte_offsets[i]);
        }
        for (const auto i : masks.anchors) {
          offsets.push_back(instance.masks[i]);
        }
        for (const auto i : constants.anchors) {
          offsets.push_back(instance.constants[i]);
        }
        auto* row = llvm::ConstantDataArray::get(impl.context, llvm::ArrayRef<uint64_t>(offsets));
        auto* global
            = new llvm::GlobalVariable(*impl.module, row->getType(), true, llvm::GlobalValue::PrivateLinkage, row, "layout");
        global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        args.push_back(global);
      } else {
        for (const auto i : addresses.anchors) {
          args.push_back(b.CreateConstInBoundsGEP1_64(b.getInt8Ty(), wrapper->getArg(0), instance.byte_offsets[i]));
        }
        for (const auto i : masks.anchors) {
          args.push_back(b.getInt64(instance.masks[i]));
        }
        for (const auto i : constants.anchors) {
          args.push_back(b.getInt64(instance.constants[i]));
        }
      }
      b.CreateCall(fn, args)->setTailCallKind(llvm::CallInst::TCK_Tail);
      b.CreateRetVoid();
    }
  }
  impl.function       = fn;
  impl.sealed_changed = true;
  if (llvm::verifyModule(*impl.module, &llvm::errs())) {
    error = "LLVM rejected the bound simulator kernel";
    return false;
  }
  if (!k.write_object(path, error, true, cache_path, nullptr, dump_bitcode)) {
    return false;
  }
  instructions = k.instruction_count();
  return true;
}

bool Cgen_llvm::write_state_object(std::string_view path, std::string_view descriptor, size_t public_words,
                                   const std::vector<livehd::sim::Native_initial_word>& initial, std::string& error) {
  if (!impl_->state_abi || public_words > impl_->state_words || descriptor.empty()
      || impl_->module->getNamedValue(llvm::StringRef(descriptor)) != nullptr) {
    error = "invalid LLVM state descriptor";
    return false;
  }
  auto sorted = initial;
  std::ranges::sort(sorted, {}, &livehd::sim::Native_initial_word::word);
  for (size_t i = 0; i < sorted.size(); ++i) {
    if (sorted[i].word >= impl_->state_words || (i != 0 && sorted[i - 1].word == sorted[i].word)) {
      error = "invalid LLVM state initializer";
      return false;
    }
  }
  std::erase_if(sorted, [](const auto& word) { return word.value == 0; });

  auto&                        builder   = impl_->builder;
  auto*                        word_type = llvm::StructType::get(builder.getInt64Ty(), builder.getInt64Ty());
  std::vector<llvm::Constant*> words;
  words.reserve(sorted.size());
  for (const auto& word : sorted) {
    words.push_back(llvm::ConstantStruct::get(word_type, {builder.getInt64(word.word), builder.getInt64(word.value)}));
  }
  llvm::Constant* defaults = llvm::ConstantPointerNull::get(builder.getPtrTy());
  if (!words.empty()) {
    auto* values = llvm::ConstantArray::get(llvm::ArrayType::get(word_type, words.size()), words);
    auto* table  = new llvm::GlobalVariable(*impl_->module,
                                            values->getType(),
                                            true,
                                            llvm::GlobalValue::PrivateLinkage,
                                            values,
                                            "state.defaults");
    table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    defaults = table;
  }
  auto* image_type = llvm::StructType::get(builder.getInt64Ty(),
                                           builder.getInt64Ty(),
                                           builder.getInt64Ty(),
                                           builder.getInt64Ty(),
                                           builder.getPtrTy(),
                                           builder.getPtrTy());
  auto* image      = llvm::ConstantStruct::get(image_type,
                                               {builder.getInt64(livehd::sim::native_state_abi),
                                                builder.getInt64(impl_->state_words),
                                                builder.getInt64(public_words),
                                                builder.getInt64(words.size()),
                                                defaults,
                                                impl_->function});
  new llvm::GlobalVariable(*impl_->module,
                           image_type,
                           true,
                           llvm::GlobalValue::ExternalLinkage,
                           image,
                           llvm::StringRef(descriptor));
  impl_->function->setLinkage(llvm::GlobalValue::InternalLinkage);
  return write_module(path, error, true, true);
}

bool Cgen_llvm::write_bitcode(std::string_view path, std::string& error, bool track_changed) {
  return write_module(path, error, track_changed, false);
}
bool Cgen_llvm::seal(std::string& error, bool track_changed) {
  if (impl_->sealed_changed) {
    if (*impl_->sealed_changed != track_changed) {
      error = "LLVM color changed-bit ABI cannot change after finalization";
      return false;
    }
    return true;
  }

  if (!impl_->error.empty()) {
    error = impl_->error;
    return false;
  }
  const auto publication_order = impl_->output_values;
  std::ranges::sort(impl_->output_values, {}, &Impl::Output::index);
  for (size_t i = 0; i < impl_->output_values.size(); ++i) {
    if (impl_->output_values[i].index != i) {
      error = "LLVM color outputs must be unique and densely indexed";
      return false;
    }
  }
  if (impl_->state_abi) {
    // Values have already been materialized by add_state_output. Snapshot all
    // comparisons before storing: a swap or pending/current alias must not
    // observe another output's new value. Accumulate dirty bits in SSA once.
    Impl::Changes changed;
    for (const auto& output : impl_->state_outputs) {
      if (!output.dirty.empty()) {
        impl_->note_change(changed, output.previous_word, impl_->get(output.value), output.value.width, output.dirty, output.byte);
      }
    }
    for (const auto& output : impl_->state_outputs) {
      if (output.byte >= 0) {
        auto* type = impl_->builder.getIntNTy(std::bit_ceil(std::max(8u, output.value.width)));
        impl_->builder.CreateStore(impl_->builder.CreateZExtOrBitCast(impl_->get(output.value), type),
                                   impl_->spill_ptr(output.word, output.byte));
      } else {
        impl_->store_packed(impl_->get(output.value), impl_->outputs, output.word, output.value.width);
      }
    }
    impl_->mark_changes(changed);
    // Guarded outputs: one branch per distinct guard, in first-use order. Every value was
    // materialized when its output was added, so the blocks below hold stores only.
    {
      auto&                                                  b = impl_->builder;
      std::vector<std::pair<size_t, bool>>                   guards;  // (guard value id, polarity), first use order
      std::map<std::pair<size_t, bool>, std::vector<size_t>> members;
      for (size_t i = 0; i < impl_->guarded_outputs.size(); ++i) {
        const auto& g   = impl_->guarded_outputs[i];
        const auto  key = std::pair{g.guard.id, g.when_zero};
        if (!members.contains(key)) {
          guards.push_back(key);
        }
        members[key].push_back(i);
      }
      for (const auto& key : guards) {
        const auto&     first = impl_->guarded_outputs[members[key].front()];
        auto*           cond  = impl_->get(first.guard);
        auto*           zero  = llvm::ConstantInt::get(cond->getType(), 0);
        auto*           taken = first.when_zero ? b.CreateICmpEQ(cond, zero) : b.CreateICmpNE(cond, zero);
        auto*           fn    = b.GetInsertBlock()->getParent();
        auto*           then  = llvm::BasicBlock::Create(impl_->context, "state.update", fn);
        auto*           cont  = llvm::BasicBlock::Create(impl_->context, "state.keep", fn);
        llvm::MDBuilder md_w(impl_->context);
        b.CreateCondBr(taken,
                       then,
                       cont,
                       livehd::debug::env<"LHD_SIM_LLVM_LIKELY_UPDATE">() != nullptr ? nullptr : md_w.createBranchWeights(1, 255));
        b.SetInsertPoint(then);
        Impl::Changes moved;  // compared here, under the guard: a register that is not enabled costs nothing
        for (const auto index : members[key]) {
          const auto& g = impl_->guarded_outputs[index];
          if (!g.dirty.empty()) {
            impl_->note_change(moved, g.word, impl_->get(g.value), g.value.width, g.dirty);
          }
        }
        for (const auto index : members[key]) {
          const auto& g = impl_->guarded_outputs[index];
          impl_->store_packed(impl_->get(g.value), impl_->outputs, g.word, g.value.width);
        }
        impl_->mark_changes(moved);
        b.CreateBr(cont);
        b.SetInsertPoint(cont);
      }
    }
    impl_->builder.CreateRetVoid();
  } else if (impl_->scalar_abi) {
    uint32_t     total_bits = 0;
    llvm::Value* result     = impl_->builder.getInt64(0);
    for (const auto& output : impl_->output_values) {
      if (output.dest) {
        error = "scalar LLVM ABI cannot publish into direct storage";
        return false;
      }
      if (output.value.width > 64 - total_bits) {
        error = "scalar LLVM ABI outputs exceed 64 packed bits";
        return false;
      }
      auto* value  = cast_integer(impl_->builder, impl_->get(output.value), 64, true);
      result       = impl_->builder.CreateOr(result, impl_->builder.CreateShl(value, total_bits));
      total_bits  += output.value.width;
    }
    if (total_bits == 0) {
      error = "scalar LLVM ABI requires an output";
      return false;
    }
    impl_->builder.CreateRet(result);
  } else {
    auto*        i64           = impl_->builder.getInt64Ty();
    const size_t changed_words = (impl_->output_values.size() + 63) / 64;
    // The return exists first: a guarded output splits blocks, and the tail
    // code below goes right before the return wherever it ends up.
    auto*        ret           = impl_->builder.CreateRetVoid();
    impl_->builder.SetInsertPoint(ret);
    const bool publish_early = impl_->output_values.size() > 1;
    // Words shared by several narrow outputs (packed_layout) are zeroed up
    // front, after their previous values are read for the changed bits, and
    // every output ORs its field in where it is published.
    const auto fields        = impl_->output_fields(nullptr);
    const bool any_storage   = std::ranges::any_of(impl_->output_values, [](const auto& o) { return o.dest.has_value(); });
    std::map<size_t, llvm::Value*> old_words;  // shared word -> its value on entry
    {
      auto& entry = impl_->function->getEntryBlock();
      if (publish_early || track_changed) {
        impl_->builder.SetInsertPoint(&entry, entry.getFirstInsertionPt());
      }
      for (const auto& field : fields) {
        if (!field.alone && !old_words.contains(field.word)) {
          old_words[field.word] = track_changed
                                      ? impl_->builder.CreateLoad(i64, impl_->word_ptr(impl_->outputs, field.word), "out.old.word")
                                      : nullptr;
        }
      }
      for (const auto& [word, unused] : old_words) {
        (void)unused;
        impl_->builder.CreateStore(llvm::ConstantInt::get(i64, 0), impl_->word_ptr(impl_->outputs, word));
      }
      // A storage output always reports its changed bit (the adapter's dirty
      // and commit logic reads it), whatever track_changed says. The bits are
      // accumulated locally and every word is written at the end (below).
      if (!publish_early) {
        impl_->builder.SetInsertPoint(ret);
      }
    }
    // Changed bits accumulate in a local array SROA keeps in registers, and
    // reach the caller's buffer once, at the end: a load/or/store on the
    // caller's word per output was a third of a large kernel's memory traffic.
    llvm::Value* changed_acc = nullptr;
    if (any_storage || track_changed) {
      changed_acc             = impl_->local_words(changed_words, "changed.acc");
      auto&             entry = impl_->function->getEntryBlock();
      llvm::IRBuilder<> init(&entry, std::next(llvm::cast<llvm::Instruction>(changed_acc)->getIterator()));
      for (size_t word = 0; word < changed_words; ++word) {
        init.CreateStore(llvm::ConstantInt::get(i64, 0), init.CreateConstInBoundsGEP1_64(i64, changed_acc, word));
      }
    }
    const auto set_changed = [&](size_t index, llvm::Value* diff) {
      auto*        ptr  = impl_->builder.CreateConstInBoundsGEP1_64(i64, changed_acc, index / 64);
      llvm::Value* bits = impl_->builder.CreateLoad(i64, ptr, "changed.old");
      auto*        flag = llvm::ConstantInt::get(i64, uint64_t{1} << (index % 64));
      bits              = impl_->builder.CreateOr(bits, impl_->builder.CreateSelect(diff, flag, llvm::ConstantInt::get(i64, 0)));
      impl_->builder.CreateStore(bits, ptr);
    };
    // Change effects accumulate per target (an OR mask, or a flag) in SSA
    // and reach memory once, at the end (below).
    using Effect_key = std::tuple<size_t, size_t, bool>;  // resource, byte offset, flag
    // The terms are kept as a list and OR-reduced as a balanced tree at the
    // end: folding them into one running value made a left-deep chain as long
    // as the number of outputs sharing a dirty word (thousands in a big kernel),
    // and LLVM's instruction combining is superlinear in such a chain.
    std::map<Effect_key, std::vector<llvm::Value*>> effect_acc;
    // A target only one output marks (a staged flop's commit flag) is updated
    // at that output: accumulating one value per such flag kept ~150 live
    // registers across picorv32's largest kernel. Shared targets (dirty
    // words) accumulate.
    std::map<Effect_key, size_t>                    effect_users;
    for (const auto& output : impl_->output_values) {
      for (const auto& effect : output.effects) {
        ++effect_users[{effect.resource, effect.offset, effect.flag}];
      }
    }
    const auto apply_effect = [&](const Effect_key& key, llvm::Value* bits) {
      const auto [index, offset, flag] = key;
      const std::pair<size_t, size_t> resource{index, offset};
      auto* slot = impl_->builder.CreateConstInBoundsGEP1_64(impl_->builder.getPtrTy(), impl_->owner, index);
      auto* base = impl_->builder.CreateLoad(impl_->builder.getPtrTy(), slot, "effect");
      auto* ptr  = offset == 0 ? base : impl_->builder.CreateConstInBoundsGEP1_64(impl_->builder.getInt8Ty(), base, offset);
      if (flag) {  // a C++ bool: one byte, 0 or 1
        auto* old = impl_->builder.CreateLoad(impl_->builder.getInt8Ty(), ptr, "effect.flag");
        auto* set = impl_->builder.CreateOr(old, impl_->builder.CreateZExt(bits, impl_->builder.getInt8Ty()));
        impl_->storage_accesses.emplace_back(old, resource);
        impl_->storage_accesses.emplace_back(impl_->builder.CreateStore(set, ptr), resource);
      } else {
        auto* old = impl_->builder.CreateLoad(i64, ptr, "effect.word");
        impl_->storage_accesses.emplace_back(old, resource);
        impl_->storage_accesses.emplace_back(impl_->builder.CreateStore(impl_->builder.CreateOr(old, bits), ptr), resource);
      }
    };
    // Compare (against the old object, or `compare`), report, then store.
    // A guarded output does all of it inside `if (guard)`; its shared effects
    // are applied there too (an SSA accumulator would not dominate the end).
    const auto publish_storage = [&](const Impl::Output& output) {
      auto* value = impl_->get(output.value);
      if (output.guard) {
        auto* cond = impl_->get(*output.guard);
        if (cond->getType() != impl_->builder.getInt1Ty()) {
          cond = impl_->builder.CreateTrunc(cond, impl_->builder.getInt1Ty());
        }
        auto* then_term = llvm::SplitBlockAndInsertIfThen(cond, impl_->builder.GetInsertPoint(), false);
        impl_->builder.SetInsertPoint(then_term);
      }
      if (output.report_changed) {
        auto* diff = impl_->storage_differs(output.compare.value_or(*output.dest), value);
        set_changed(output.index, diff);
        for (const auto& effect : output.effects) {
          auto* term = effect.flag
                           ? diff
                           : impl_->builder.CreateSelect(diff, impl_->builder.getInt64(effect.mask), impl_->builder.getInt64(0));
          const Effect_key key{effect.resource, effect.offset, effect.flag};
          if (effect_users[key] == 1 || output.guard) {
            apply_effect(key, term);
            continue;
          }
          effect_acc[key].push_back(term);
        }
      }
      impl_->store_storage(*output.dest, value);
      if (output.guard) {
        impl_->builder.SetInsertPoint(impl_->builder.GetInsertBlock()->getSingleSuccessor()->getFirstNonPHIIt());
      }
    };
    // An object this kernel also reads was loaded before its output's anchor
    // (add_storage_output), so every storage output publishes in place.
    for (const auto& output : publication_order) {
      if (publish_early) {
        impl_->builder.SetInsertPoint(output.anchor);
      }
      if (output.dest) {
        publish_storage(output);
        continue;
      }
      const auto& field = fields[output.index];
      auto*       value = impl_->get(output.value);
      if (track_changed) {
        llvm::Value* old = nullptr;
        if (field.alone) {
          old = impl_->load_packed(impl_->outputs, field.word, output.value.width, "out.old");
        } else {
          old = cast_integer(impl_->builder, impl_->builder.CreateLShr(old_words[field.word], field.bit), output.value.width, true);
        }
        set_changed(output.index, impl_->builder.CreateICmpNE(old, value));
      }
      impl_->store_field(value, impl_->outputs, field, output.value.width);
    }
    impl_->builder.SetInsertPoint(ret);
    for (auto& [key, terms] : effect_acc) {
      while (terms.size() > 1) {  // balanced pairwise OR: depth log2(n), not n
        std::vector<llvm::Value*> next;
        next.reserve((terms.size() + 1) / 2);
        for (size_t i = 0; i + 1 < terms.size(); i += 2) {
          next.push_back(impl_->builder.CreateOr(terms[i], terms[i + 1]));
        }
        if (terms.size() % 2 != 0) {
          next.push_back(terms.back());
        }
        terms = std::move(next);
      }
      apply_effect(key, terms.front());
    }
    if (changed_acc != nullptr) {
      for (size_t word = 0; word < changed_words; ++word) {
        auto* bits
            = impl_->builder.CreateLoad(i64, impl_->builder.CreateConstInBoundsGEP1_64(i64, changed_acc, word), "changed.bits");
        impl_->builder.CreateStore(bits, impl_->builder.CreateConstInBoundsGEP1_64(i64, impl_->changed, word));
      }
    }
  }

  for (auto& output : impl_->output_values) {
    output.anchor->eraseFromParent();
    output.anchor = nullptr;
  }
  impl_->scope_storage();

  if (llvm::verifyModule(*impl_->module, &llvm::errs())) {
    error = "LLVM rejected the generated simulator module";
    return false;
  }
  impl_->sealed_changed = track_changed;
  return true;
}

bool Cgen_llvm::inline_body(const Inline_body& body, const std::vector<Value>& inputs, std::vector<Value>& outputs,
                            std::string& error) {
  if (inputs.size() != body.inputs.size()) {
    error = "inline color input count mismatch";
    return false;
  }
  auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(body.bitcode, "inline.color"), impl_->context);
  if (!parsed) {
    error = llvm::toString(parsed.takeError());
    return false;
  }
  auto* source = (*parsed)->getFunction("__lhd_shared_color");
  if (!source) {
    error = "inline color has no body";
    return false;
  }
  // Privatize before linking, so repeated instances cannot resolve to another
  // occurrence's definition. Only the inlined instructions survive.
  source->setName("__lhd_inline_color");
  for (auto& fn : **parsed) {
    if (!fn.isDeclaration() && &fn != source) {
      fn.setLinkage(llvm::GlobalValue::InternalLinkage);
    }
  }
  if (llvm::Linker::linkModules(*impl_->module, std::move(*parsed))) {
    error = "could not import inline color";
    return false;
  }
  // The linker may move or replace definitions; locate the unique imported
  // name (the previous import is erased below).
  auto* callee = impl_->module->getFunction("__lhd_inline_color");
  if (!callee) {
    error = "imported inline color is missing";
    return false;
  }
  impl_->add_unroll_extra(unrolled_extra(*callee));
  auto&                           b   = impl_->builder;
  auto*                           ptr = llvm::PointerType::getUnqual(impl_->context);
  llvm::SmallVector<llvm::Value*> args;
  size_t                          input_words = 0, output_words = 0;
  const auto                      in_fields  = packed_layout(widths_of(body.inputs), &input_words);
  const auto                      out_fields = packed_layout(widths_of(body.outputs), &output_words);
  auto*                           packed_in  = impl_->local_words(input_words, "inline.inputs");
  auto*                           packed_out = impl_->local_words(output_words, "inline.outputs");
  auto* changed = impl_->local_words(word_count(static_cast<uint32_t>(body.outputs.size())), "inline.changed");
  if (!body.scalar) {
    impl_->zero_fields(packed_in, input_words, in_fields, widths_of(body.inputs));
  }
  for (size_t i = 0; i < inputs.size(); ++i) {
    auto* value = impl_->get(resize(inputs[i], body.inputs[i].first, body.inputs[i].second));
    if (body.scalar) {
      args.push_back(cast_integer(b, value, 64, true));
    } else {
      impl_->store_field(value, packed_in, in_fields[i], body.inputs[i].first);
    }
  }
  // Changed tracking is dead after inlining, but its old-output reads must
  // still have defined values before dead-code elimination.
  impl_->zero_fields(packed_out, output_words, out_fields, widths_of(body.outputs));
  if (!body.scalar) {
    args = {packed_in, packed_out, changed};
  }
  args.push_back(llvm::ConstantPointerNull::get(ptr));
  auto*    call = b.CreateCall(callee, args);
  uint32_t bit  = 0;
  outputs.clear();
  for (size_t i = 0; i < body.outputs.size(); ++i) {
    const auto [width, unsign] = body.outputs[i];
    auto* value                = body.scalar ? cast_integer(b, b.CreateLShr(call, bit), width, true)
                                             : impl_->load_field(packed_out, out_fields[i], width, "inline.result");
    // Inlining replaces and deletes a scalar call. Keep an instruction user
    // whose operand is rewritten, rather than remembering the deleted call.
    outputs.push_back(impl_->remember(b.CreateFreeze(value), width, unsign));
    bit += width;
  }
  auto*                    continuation = b.CreateUnreachable();
  llvm::InlineFunctionInfo info;
  if (!llvm::InlineFunction(*call, info).isSuccess()) {
    error = "could not inline color body";
    return false;
  }
  callee->eraseFromParent();
  auto* block = continuation->getParent();
  continuation->eraseFromParent();
  b.SetInsertPoint(block);
  return true;
}

// ---- native counted loop ---------------------------------------------------------------------
// One basic-block loop in the current function. State (memories, registers) is touched in place by
// the body; only the index and the carries are SSA values (header phis). The body is emitted once:
// no unrolling here, and the back edge says so to LLVM unless the loop is a small innermost one.
bool Cgen_llvm::loop_begin(uint64_t count, int64_t first, uint32_t index_width, const std::vector<Value>& carry_init, Value& index,
                           std::vector<Value>& carries) {
  if (count == 0 || index_width == 0) {
    impl_->error = "native loop needs a positive trip count and an index width";
    return false;
  }
  auto& b = impl_->builder;
  // Everything first used inside the body would be emitted there and then reused after it.
  for (size_t id = 0; id < impl_->input_types.size() && id < impl_->values.size(); ++id) {
    if (impl_->values[id] == nullptr && impl_->input_types[id].first != 0) {
      (void)impl_->get(Value{id, impl_->input_types[id].first, true});
    }
  }
  const auto pending = std::move(impl_->pending_resizes);
  impl_->pending_resizes.clear();
  for (const auto& v : pending) {
    if (v.id < impl_->values.size() && impl_->values[v.id] == nullptr) {
      (void)impl_->get(v);
    }
  }
  std::vector<llvm::Value*> initial;
  for (const auto& c : carry_init) {
    auto* v = impl_->get(c);
    if (v == nullptr) {
      return false;
    }
    initial.push_back(v);
  }
  if (!impl_->loop_frames.empty()) {
    impl_->loop_frames.back().has_inner = true;
  }
  auto*            fn    = impl_->function;
  auto*            start = b.GetInsertBlock();
  Impl::Loop_frame f;
  f.count     = count;
  f.header    = llvm::BasicBlock::Create(impl_->context, "nloop", fn);
  auto* bodyb = llvm::BasicBlock::Create(impl_->context, "nloop.body", fn);
  f.done      = llvm::BasicBlock::Create(impl_->context, "nloop.done", fn);
  b.CreateBr(f.header);
  b.SetInsertPoint(f.header);
  f.ordinal = b.CreatePHI(b.getInt64Ty(), 2, "ordinal");
  f.ordinal->addIncoming(b.getInt64(0), start);
  for (size_t i = 0; i < initial.size(); ++i) {
    auto* phi = b.CreatePHI(initial[i]->getType(), 2, "carry");
    phi->addIncoming(initial[i], start);
    f.phis.push_back(phi);
    f.values.push_back(impl_->remember(phi, carry_init[i].width, carry_init[i].unsign));
  }
  b.CreateCondBr(b.CreateICmpULT(f.ordinal, b.getInt64(count)), bodyb, f.done);
  b.SetInsertPoint(bodyb);
  auto* idx = b.CreateAdd(f.ordinal, b.getInt64(static_cast<uint64_t>(first)));
  index     = impl_->remember(cast_integer(b, idx, index_width, true), index_width, true);
  carries   = f.values;
  impl_->loop_frames.push_back(std::move(f));
  return true;
}

bool Cgen_llvm::loop_end(const std::vector<Value>& carry_next, std::vector<Value>& carry_final) {
  if (impl_->loop_frames.empty()) {
    impl_->error = "native loop end without a begin";
    return false;
  }
  auto f = std::move(impl_->loop_frames.back());
  impl_->loop_frames.pop_back();
  auto& b = impl_->builder;
  if (carry_next.size() != f.phis.size()) {
    impl_->error = "native loop carry count mismatch";
    return false;
  }
  std::vector<llvm::Value*> next;
  for (size_t i = 0; i < carry_next.size(); ++i) {
    auto* v = impl_->get(resize(carry_next[i], f.values[i].width, f.values[i].unsign));
    if (v == nullptr) {
      return false;
    }
    next.push_back(v);
  }
  // Casts the body left pending are emitted at the end of the body, before the back edge.
  const auto pending = std::move(impl_->pending_resizes);
  impl_->pending_resizes.clear();
  for (const auto& v : pending) {
    if (v.id < impl_->values.size() && impl_->values[v.id] == nullptr) {
      (void)impl_->get(v);
    }
  }
  auto* latch = b.GetInsertBlock();
  for (size_t i = 0; i < next.size(); ++i) {
    f.phis[i]->addIncoming(next[i], latch);
  }
  f.ordinal->addIncoming(b.CreateAdd(f.ordinal, b.getInt64(1)), latch);
  auto*           br    = b.CreateBr(f.header);
  const bool      small = f.count <= 4 && !f.has_inner;
  auto&           ctx   = impl_->context;
  llvm::Metadata* hint  = llvm::MDString::get(ctx, small ? "llvm.loop.unroll.full" : "llvm.loop.unroll.disable");
  llvm::MDNode*   props = llvm::MDNode::get(ctx, {hint});
  llvm::MDNode*   id    = llvm::MDNode::getDistinct(ctx, {nullptr, props});
  id->replaceOperandWith(0, id);
  br->setMetadata(llvm::LLVMContext::MD_loop, id);
  b.SetInsertPoint(f.done);
  carry_final = f.values;
  return true;
}

bool Cgen_llvm::inline_loop(const Inline_body& body, const Loop_layout& layout, uint64_t count, int64_t first, int64_t step,
                            const std::vector<Value>& inputs, std::vector<Value>& outputs, std::string& error,
                            std::optional<size_t> tables_resource) {
  if (inputs.size() != layout.inputs.size() || layout.bindings.size() != body.inputs.size()) {
    error = "inline loop input count mismatch";
    return false;
  }
  if (layout.trip_tables != tables_resource.has_value() || (layout.trip_tables && (body.scalar || impl_->owner == nullptr))) {
    error = "inline loop per-trip tables need a resource of a packed-ABI kernel";
    return false;
  }
  const auto input_valid = [&](std::optional<size_t> input) { return !input || *input < layout.inputs.size(); };
  if (!input_valid(layout.index) || !input_valid(layout.activation)
      || (layout.next_active && (!layout.activation || *layout.next_active >= body.outputs.size()))) {
    error = "inline loop has an invalid index or activation binding";
    return false;
  }
  if (layout.index_bits && (!layout.index || layout.index_bits > layout.inputs[*layout.index].first)) {
    error = "inline loop index range exceeds its declared port";
    return false;
  }
  for (const auto& binding : layout.bindings) {
    if (binding.input >= layout.inputs.size() || binding.bit >= layout.inputs[binding.input].first) {
      error = "inline loop input slice is outside its port";
      return false;
    }
  }
  std::vector<bool> carry_inputs(layout.inputs.size(), false), carry_outputs(body.outputs.size(), false);
  for (const auto& [input, output] : layout.carries) {
    if (input >= layout.inputs.size() || output >= body.outputs.size() || carry_inputs[input] || carry_outputs[output]
        || layout.index == input || layout.activation == input) {
      error = "inline loop has an invalid or overlapping carry binding";
      return false;
    }
    carry_inputs[input] = carry_outputs[output] = true;
  }
  auto parsed = llvm::parseBitcodeFile(llvm::MemoryBufferRef(body.bitcode, "inline.loop"), impl_->context);
  if (!parsed) {
    error = llvm::toString(parsed.takeError());
    return false;
  }
  auto* source = (*parsed)->getFunction("__lhd_shared_color");
  if (!source) {
    error = "inline loop has no body";
    return false;
  }
  source->setName("__lhd_inline_loop_body");
  for (auto& fn : **parsed) {
    if (!fn.isDeclaration() && &fn != source) {
      fn.setLinkage(llvm::GlobalValue::InternalLinkage);  // the body's own native-loop entry is dead here
    }
  }
  if (llvm::Linker::linkModules(*impl_->module, std::move(*parsed))) {
    error = "could not import inline loop body";
    return false;
  }
  auto* callee = impl_->module->getFunction("__lhd_inline_loop_body");
  if (!callee) {
    error = "imported inline loop body is missing";
    return false;
  }
  // Per trip, a full unroll replicates the body and the inner loops it embeds
  // as they will be once expanded (kUnrolledExtra).
  const uint64_t body_extra = unrolled_extra(*callee);
  const uint64_t trip_cost  = unroll_cost(*callee) + body_extra;
  const bool     unroll = !has_loop(*callee) && body_extra == 0 && count <= kUnrollMaxTrips && trip_cost <= kUnrollBudget
                          && count * trip_cost <= kUnrollBudget && impl_->unroll_extra + count * trip_cost <= kUnrollKernelBudget;
  impl_->add_unroll_extra(body_extra + (unroll && count > 0 ? (count - 1) * trip_cost : 0));

  auto& b       = impl_->builder;
  auto& context = impl_->context;
  auto* ptr     = llvm::PointerType::getUnqual(context);
  auto* i64     = b.getInt64Ty();
  auto* fn      = impl_->function;

  std::vector<llvm::Value*> initial;
  initial.reserve(inputs.size());
  for (size_t i = 0; i < inputs.size(); ++i) {
    initial.push_back(impl_->get(resize(inputs[i], layout.inputs[i].first, layout.inputs[i].second)));
    if (initial.back() == nullptr) {
      error = "inline loop operand is invalid";
      return false;
    }
  }
  size_t     input_words = 0, output_words = 0;
  const auto in_fields  = packed_layout(widths_of(body.inputs), &input_words);
  const auto out_fields = packed_layout(widths_of(body.outputs), &output_words);
  auto*      packed_in  = impl_->local_words(input_words, "loop.inputs");
  auto*      packed_out = impl_->local_words(output_words, "loop.outputs");
  auto*      changed    = impl_->local_words(word_count(static_cast<uint32_t>(body.outputs.size())), "loop.changed");
  impl_->zero_fields(packed_in, input_words, in_fields, widths_of(body.inputs));
  impl_->zero_fields(packed_out, output_words, out_fields, widths_of(body.outputs));
  for (const auto& [input, output] : layout.carries) {
    const auto width = body.outputs[output].first;
    impl_->store_field(cast_integer(b, initial[input], width, layout.inputs[input].second), packed_out, out_fields[output], width);
  }
  const auto bound = [&](size_t i, llvm::Value* value) {
    const auto& binding = layout.bindings[i];
    if (binding.bit) {
      value = b.CreateLShr(value, binding.bit);
    }
    return cast_integer(b, value, body.inputs[i].first, layout.inputs[binding.input].second);
  };
  // Invariant ports are packed once, ahead of the loop.
  for (size_t i = 0; i < layout.bindings.size(); ++i) {
    const auto input = layout.bindings[i].input;
    if (!carry_inputs[input] && layout.index != input && layout.activation != input) {
      impl_->store_field(bound(i, initial[input]), packed_in, in_fields[i], body.inputs[i].first);
    }
  }
  // A stateful body's per-trip tables: loaded once, ahead of the loop.
  llvm::Value* trip_tables = nullptr;
  if (tables_resource) {
    auto* slot  = b.CreateConstInBoundsGEP1_64(ptr, impl_->owner, *tables_resource);
    trip_tables = b.CreateLoad(ptr, slot, "trip.tables");
  }
  auto* start  = b.GetInsertBlock();
  auto* header = llvm::BasicBlock::Create(context, "inline.loop", fn);
  auto* bodyb  = llvm::BasicBlock::Create(context, "inline.body", fn);
  auto* done   = llvm::BasicBlock::Create(context, "inline.done", fn);
  b.CreateBr(header);
  b.SetInsertPoint(header);
  auto* ordinal = b.CreatePHI(i64, 2, "ordinal");
  ordinal->addIncoming(b.getInt64(0), start);
  std::vector<llvm::Value*>   values = initial;
  std::vector<llvm::PHINode*> carries;
  for (const auto& [input, output] : layout.carries) {
    (void)output;
    auto* phi = b.CreatePHI(initial[input]->getType(), 2, "carry");
    phi->addIncoming(initial[input], start);
    carries.push_back(phi);
    values[input] = phi;
  }
  llvm::PHINode* active = nullptr;
  if (layout.activation) {
    active = b.CreatePHI(initial[*layout.activation]->getType(), 2, "active");
    active->addIncoming(initial[*layout.activation], start);
    values[*layout.activation] = active;
  }
  b.CreateCondBr(b.CreateICmpULT(ordinal, b.getInt64(count)), bodyb, done);
  b.SetInsertPoint(bodyb);
  if (layout.index) {
    auto* index
        = b.CreateAdd(b.getInt64(static_cast<uint64_t>(first)), b.CreateMul(ordinal, b.getInt64(static_cast<uint64_t>(step))));
    if (layout.index_bits) {
      index = cast_integer(b, index, layout.index_bits, true);
    }
    values[*layout.index] = cast_integer(b, index, layout.inputs[*layout.index].first, layout.index_bits != 0);
  }
  for (size_t i = 0; i < layout.bindings.size(); ++i) {
    const auto input = layout.bindings[i].input;
    if (carry_inputs[input] || layout.index == input || layout.activation == input) {
      impl_->store_field(bound(i, values[input]), packed_in, in_fields[i], body.inputs[i].first);
    }
  }
  llvm::SmallVector<llvm::Value*> args;
  if (body.scalar) {
    for (size_t i = 0; i < layout.bindings.size(); ++i) {
      args.push_back(cast_integer(b, impl_->load_field(packed_in, in_fields[i], body.inputs[i].first, "arg"), 64, true));
    }
    args.push_back(llvm::ConstantPointerNull::get(ptr));
  } else {
    llvm::Value* owner = llvm::ConstantPointerNull::get(ptr);
    if (trip_tables != nullptr) {
      owner = b.CreateLoad(ptr, b.CreateInBoundsGEP(ptr, trip_tables, ordinal), "trip.owner");
    }
    args = {packed_in, packed_out, changed, owner};
  }
  auto* call = b.CreateCall(callee, args);
  if (body.scalar) {
    uint32_t bit = 0;
    for (size_t i = 0; i < body.outputs.size(); ++i) {
      const auto width = body.outputs[i].first;
      impl_->store_field(cast_integer(b, b.CreateLShr(call, bit), width, true), packed_out, out_fields[i], width);
      bit += width;
    }
  }
  auto*                     is_active = active ? b.CreateICmpNE(active, llvm::ConstantInt::get(active->getType(), 0)) : b.getTrue();
  std::vector<llvm::Value*> next_carries;
  for (size_t i = 0; i < layout.carries.size(); ++i) {
    const auto [input, output] = layout.carries[i];
    const auto width           = body.outputs[output].first;
    auto*      next            = cast_integer(b,
                                              impl_->load_field(packed_out, out_fields[output], width, "next.carry"),
                                              layout.inputs[input].first,
                                              body.outputs[output].second);
    next_carries.push_back(b.CreateSelect(is_active, next, carries[i]));
  }
  llvm::Value* next_active = active;
  if (layout.next_active) {
    const auto output = *layout.next_active;
    const auto width  = body.outputs[output].first;
    next_active       = cast_integer(b,
                                     impl_->load_field(packed_out, out_fields[output], width, "next.active"),
                                     layout.inputs[*layout.activation].first,
                                     body.outputs[output].second);
    next_active       = b.CreateSelect(is_active, next_active, llvm::ConstantInt::get(active->getType(), 0));
  }
  // Carry outputs publish the retained carry, including inactive/zero trips.
  for (size_t i = 0; i < layout.carries.size(); ++i) {
    const auto [input, output] = layout.carries[i];
    const auto width           = body.outputs[output].first;
    impl_->store_field(cast_integer(b, next_carries[i], width, layout.inputs[input].second), packed_out, out_fields[output], width);
  }
  auto* next_ordinal = b.CreateAdd(ordinal, b.getInt64(1));
  auto* latch        = b.GetInsertBlock();
  ordinal->addIncoming(next_ordinal, latch);
  for (size_t i = 0; i < carries.size(); ++i) {
    carries[i]->addIncoming(next_carries[i], latch);
  }
  if (active) {
    active->addIncoming(next_active, latch);
  }
  auto* backedge = b.CreateBr(header);
  // The pipeline runs LoopFullUnrollPass only when forced (PipelineTuningOptions
  // LoopUnrolling is off), so this metadata alone decides, per loop.
  auto* policy
      = llvm::MDNode::get(context, {llvm::MDString::get(context, unroll ? "llvm.loop.unroll.full" : "llvm.loop.unroll.disable")});
  auto* loop_id = llvm::MDNode::getDistinct(context, {nullptr, policy});
  loop_id->replaceOperandWith(0, loop_id);
  backedge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
  b.SetInsertPoint(done);
  outputs.clear();
  for (size_t i = 0; i < body.outputs.size(); ++i) {
    const auto [width, unsign] = body.outputs[i];
    outputs.push_back(impl_->remember(impl_->load_field(packed_out, out_fields[i], width, "loop.result"), width, unsign));
  }
  // Inline explicitly: a large body still stays ONE copy inside the rolled loop.
  llvm::InlineFunctionInfo info;
  if (!llvm::InlineFunction(*call, info).isSuccess()) {
    error = "could not inline the body into the rolled loop";
    return false;
  }
  callee->eraseFromParent();
  b.SetInsertPoint(done);
  return true;
}

bool Cgen_llvm::add_loop(std::string_view entry, const Loop_layout& layout, std::string& error, bool track_changed) {
  const bool          storage = std::ranges::any_of(impl_->input_storage, [](const auto& s) { return s.has_value(); })
                                || std::ranges::any_of(impl_->output_values, [](const auto& o) { return o.dest.has_value(); });
  // The body inputs a loop port feeds: every input of a stateless body; the
  // packed ones (not storage-bound) of a stateful one.
  std::vector<size_t> bound_inputs;
  for (size_t i = 0; i < impl_->input_types.size(); ++i) {
    if (!(i < impl_->input_storage.size() && impl_->input_storage[i].has_value())) {
      bound_inputs.push_back(i);
    }
  }
  if (impl_->state_abi || impl_->loop_function || layout.bindings.size() != bound_inputs.size()
      || (!layout.trip_tables && (!impl_->memories.empty() || storage)) || (layout.trip_tables && impl_->scalar_abi)) {
    error = "native loop requires a stateless body (or per-trip tables) and a complete input binding";
    return false;
  }
  if (!seal(error, track_changed)) {
    return false;
  }
  const auto input_valid = [&](std::optional<size_t> input) { return !input || *input < layout.inputs.size(); };
  if (!input_valid(layout.index) || !input_valid(layout.activation)
      || (layout.next_active && (!layout.activation || *layout.next_active >= impl_->output_values.size()))) {
    error = "native loop has an invalid index or activation binding";
    return false;
  }
  if (layout.index_bits && (!layout.index || layout.index_bits > layout.inputs[*layout.index].first)) {
    error = "native loop index range exceeds its declared port";
    return false;
  }
  for (size_t i = 0; i < layout.bindings.size(); ++i) {
    const auto& binding = layout.bindings[i];
    if (binding.input >= layout.inputs.size() || binding.bit >= layout.inputs[binding.input].first) {
      error = "native loop input slice is outside its port";
      return false;
    }
  }
  std::vector<bool> carry_inputs(layout.inputs.size(), false), carry_outputs(impl_->output_values.size(), false);
  for (const auto& [input, output] : layout.carries) {
    if (input >= layout.inputs.size() || output >= impl_->output_values.size() || carry_inputs[input] || carry_outputs[output]
        || layout.index == input || layout.activation == input || impl_->output_values[output].dest) {
      error = "native loop has an invalid or overlapping carry binding";
      return false;
    }
    carry_inputs[input] = carry_outputs[output] = true;
  }
  for (const auto& [width, unsign] : layout.inputs) {
    (void)unsign;
    if (width == 0) {
      error = "native loop has a zero-width input";
      return false;
    }
  }
  auto&                    b       = impl_->builder;
  auto&                    context = impl_->context;
  auto*                    ptr     = llvm::PointerType::getUnqual(context);
  auto*                    i64     = b.getInt64Ty();
  std::vector<llvm::Type*> params{ptr, ptr, i64, i64, i64};
  if (layout.trip_tables) {
    params.push_back(ptr);
  }
  auto* type           = llvm::FunctionType::get(b.getVoidTy(), params, false);
  auto* fn             = llvm::Function::Create(type, llvm::Function::ExternalLinkage, llvm::StringRef(entry), *impl_->module);
  impl_->loop_function = fn;
  fn->addParamAttr(0, llvm::Attribute::NoAlias);
  fn->addParamAttr(0, llvm::Attribute::ReadOnly);
  fn->addParamAttr(1, llvm::Attribute::NoAlias);
  auto* inputs  = fn->getArg(0);
  auto* outputs = fn->getArg(1);
  inputs->setName("inputs");
  outputs->setName("outputs");
  auto* start  = llvm::BasicBlock::Create(context, "entry", fn);
  auto* header = llvm::BasicBlock::Create(context, "loop", fn);
  auto* body   = llvm::BasicBlock::Create(context, "body", fn);
  auto* done   = llvm::BasicBlock::Create(context, "done", fn);
  b.SetInsertPoint(start);
  std::vector<llvm::Value*> initial;
  size_t                    offset = 0;
  for (const auto& [width, unsign] : layout.inputs) {
    (void)unsign;
    initial.push_back(impl_->load_packed(inputs, offset, width, "initial"));
    offset += word_count(width);
  }
  // The body's transport buffers use its own packed layout; the loop entry's
  // `outputs` keep one word run per value (the C++ loop adapter's layout).
  size_t     output_words = 0;
  const auto out_fields   = impl_->output_fields(&output_words);
  impl_->ensure_input_layout();
  const auto& in_fields  = impl_->input_fields;
  auto*       packed_in  = impl_->local_words(impl_->input_words, "body.inputs");
  auto*       packed_out = impl_->local_words(output_words, "body.outputs");
  auto*       changed    = impl_->local_words(word_count(static_cast<uint32_t>(impl_->output_values.size())), "body.changed");
  {
    std::vector<uint32_t> in_widths(in_fields.size(), 0), out_widths(out_fields.size(), 0);
    for (size_t i = 0; i < in_widths.size() && i < impl_->input_types.size(); ++i) {
      in_widths[i] = impl_->input_storage[i] ? 0u : impl_->input_types[i].first;
    }
    for (size_t i = 0; i < out_widths.size() && i < impl_->output_values.size(); ++i) {
      out_widths[i] = impl_->output_values[i].dest ? 0u : impl_->output_values[i].value.width;
    }
    impl_->zero_fields(packed_in, impl_->input_words, in_fields, in_widths);
    impl_->zero_fields(packed_out, output_words, out_fields, out_widths);
  }
  for (const auto& [input, output] : layout.carries) {
    const auto width = impl_->output_values[output].value.width;
    impl_->store_field(cast_integer(b, initial[input], width, layout.inputs[input].second), packed_out, out_fields[output], width);
  }
  // Pack invariant ports once. Mutable ports are SSA values across iterations.
  // Binding `i` feeds body input bound_inputs[i].
  const auto bound = [&](size_t i, llvm::Value* value) {
    const auto& binding = layout.bindings[i];
    if (binding.bit) {
      value = b.CreateLShr(value, binding.bit);
    }
    return cast_integer(b, value, impl_->input_types[bound_inputs[i]].first, layout.inputs[binding.input].second);
  };
  const auto store_bound = [&](size_t i, llvm::Value* value) {
    const auto in = bound_inputs[i];
    impl_->store_field(bound(i, value), packed_in, in_fields[in], impl_->input_types[in].first);
  };
  for (size_t i = 0; i < layout.bindings.size(); ++i) {
    const auto input = layout.bindings[i].input;
    if (!carry_inputs[input] && layout.index != input && layout.activation != input) {
      store_bound(i, initial[input]);
    }
  }
  b.CreateBr(header);
  b.SetInsertPoint(header);
  auto* ordinal = b.CreatePHI(i64, 2, "ordinal");
  ordinal->addIncoming(b.getInt64(0), start);
  std::vector<llvm::Value*>   values = initial;
  std::vector<llvm::PHINode*> carries;
  for (const auto& [input, output] : layout.carries) {
    (void)output;
    auto* phi = b.CreatePHI(initial[input]->getType(), 2, "carry");
    phi->addIncoming(initial[input], start);
    carries.push_back(phi);
    values[input] = phi;
  }
  llvm::PHINode* active = nullptr;
  if (layout.activation) {
    active = b.CreatePHI(initial[*layout.activation]->getType(), 2, "active");
    active->addIncoming(initial[*layout.activation], start);
    values[*layout.activation] = active;
  }
  // A compile-time domain replaces the runtime arguments: a constant trip
  // count and an affine constant index let LLVM unroll and strength-reduce.
  llvm::Value* trip_count = fn->getArg(2);
  llvm::Value* trip_first = fn->getArg(3);
  llvm::Value* trip_step  = fn->getArg(4);
  if (layout.constant_bounds) {
    trip_count = b.getInt64(static_cast<uint64_t>((*layout.constant_bounds)[0]));
    trip_first = b.getInt64(static_cast<uint64_t>((*layout.constant_bounds)[1]));
    trip_step  = b.getInt64(static_cast<uint64_t>((*layout.constant_bounds)[2]));
  }
  b.CreateCondBr(b.CreateICmpULT(ordinal, trip_count), body, done);
  b.SetInsertPoint(body);
  if (layout.index) {
    auto* index = b.CreateAdd(trip_first, b.CreateMul(ordinal, trip_step));
    if (layout.index_bits) {
      index = cast_integer(b, index, layout.index_bits, true);
    }
    values[*layout.index] = cast_integer(b, index, layout.inputs[*layout.index].first, layout.index_bits != 0);
  }
  for (size_t i = 0; i < layout.bindings.size(); ++i) {
    const auto input = layout.bindings[i].input;
    if (carry_inputs[input] || layout.index == input || layout.activation == input) {
      store_bound(i, values[input]);
    }
  }
  llvm::SmallVector<llvm::Value*> args;
  if (impl_->scalar_abi) {
    for (size_t i = 0; i < layout.bindings.size(); ++i) {
      args.push_back(cast_integer(b, impl_->load_field(packed_in, in_fields[i], impl_->input_types[i].first, "arg"), 64, true));
    }
    args.push_back(llvm::ConstantPointerNull::get(ptr));
  } else {
    llvm::Value* owner = llvm::ConstantPointerNull::get(ptr);
    if (layout.trip_tables) {
      owner = b.CreateLoad(ptr, b.CreateInBoundsGEP(ptr, fn->getArg(5), ordinal), "trip.owner");
    }
    args = {packed_in, packed_out, changed, owner};
  }
  auto* call = b.CreateCall(impl_->function, args);
  if (impl_->scalar_abi) {
    uint32_t bit = 0;
    for (size_t i = 0; i < impl_->output_values.size(); ++i) {
      const auto width = impl_->output_values[i].value.width;
      auto*      value = cast_integer(b, b.CreateLShr(call, bit), width, true);
      impl_->store_field(value, packed_out, out_fields[i], width);
      bit += width;
    }
  }
  auto*                     is_active = active ? b.CreateICmpNE(active, llvm::ConstantInt::get(active->getType(), 0)) : b.getTrue();
  std::vector<llvm::Value*> next_carries;
  for (size_t i = 0; i < layout.carries.size(); ++i) {
    const auto [input, output] = layout.carries[i];
    const auto& out            = impl_->output_values[output].value;
    auto*       next           = cast_integer(b,
                                              impl_->load_field(packed_out, out_fields[output], out.width, "next.carry"),
                                              layout.inputs[input].first,
                                              out.unsign);
    next                       = b.CreateSelect(is_active, next, carries[i]);
    next_carries.push_back(next);
  }
  llvm::Value* next_active = active;
  if (layout.next_active) {
    const auto  output = *layout.next_active;
    const auto& out    = impl_->output_values[output].value;
    next_active        = cast_integer(b,
                                      impl_->load_field(packed_out, out_fields[output], out.width, "next.active"),
                                      layout.inputs[*layout.activation].first,
                                      out.unsign);
    next_active        = b.CreateSelect(is_active, next_active, llvm::ConstantInt::get(active->getType(), 0));
  }
  // Carry outputs publish the retained carry, including inactive/zero trips.
  for (size_t i = 0; i < layout.carries.size(); ++i) {
    const auto [input, output] = layout.carries[i];
    const auto width           = impl_->output_values[output].value.width;
    impl_->store_field(cast_integer(b, next_carries[i], width, layout.inputs[input].second), packed_out, out_fields[output], width);
  }
  auto* next_ordinal = b.CreateAdd(ordinal, b.getInt64(1));
  auto* latch        = b.GetInsertBlock();
  ordinal->addIncoming(next_ordinal, latch);
  for (size_t i = 0; i < carries.size(); ++i) {
    carries[i]->addIncoming(next_carries[i], latch);
  }
  if (active) {
    active->addIncoming(next_active, latch);
  }
  auto* backedge = b.CreateBr(header);
  auto* disable  = llvm::MDNode::get(context, {llvm::MDString::get(context, "llvm.loop.unroll.disable")});
  auto* loop_id  = llvm::MDNode::getDistinct(context, {nullptr, disable});
  loop_id->replaceOperandWith(0, loop_id);
  backedge->setMetadata(llvm::LLVMContext::MD_loop, loop_id);
  b.SetInsertPoint(done);
  // A storage-bound output (a register, a runtime slot) was published in its
  // lane during the trip; only packed outputs cross the entry.
  std::vector<size_t> published = layout.entry_outputs;
  if (published.empty()) {
    for (size_t i = 0; i < impl_->output_values.size(); ++i) {
      if (!impl_->output_values[i].dest) {
        published.push_back(i);
      }
    }
  }
  size_t entry_word = 0;
  for (const size_t i : published) {
    if (i >= impl_->output_values.size() || impl_->output_values[i].dest) {
      error = "native loop entry output is not a packed body output";
      return false;
    }
    const auto width = impl_->output_values[i].value.width;
    impl_->store_packed(impl_->load_field(packed_out, out_fields[i], width, "result"), outputs, entry_word, width);
    entry_word += word_count(width);
  }
  b.CreateRetVoid();
  // Inline explicitly before optimization: even a large body remains one copy
  // inside a rolled loop, independent of the general inliner's cost model.
  // InlineFunction names alias scopes after the callee. Normalize that name
  // too, so identical phase bodies do not acquire different sharing keys.
  const auto body_name = impl_->function->getName().str();
  impl_->function->setName("__lhd_loop_body");
  llvm::InlineFunctionInfo info;
  const auto               inlined = llvm::InlineFunction(*call, info);
  impl_->function->setName(body_name);
  if (!inlined.isSuccess() || llvm::verifyModule(*impl_->module, &llvm::errs())) {
    error = "LLVM could not inline the body into the native loop";
    return false;
  }
  return true;
}

std::string Cgen_llvm::sharing_key(std::string& error, bool track_changed) {
  if (!seal(error, track_changed)) {
    return {};
  }
  const std::string name = impl_->function->getName().str();
  impl_->function->setName("__lhd_shared_color");
  const auto loop_name = impl_->loop_function ? impl_->loop_function->getName().str() : std::string{};
  if (impl_->loop_function) {
    impl_->loop_function->setName("__lhd_shared_loop");
  }
  llvm::SmallVector<char, 0> bytes;
  llvm::raw_svector_ostream  stream(bytes);
  llvm::WriteBitcodeToFile(*impl_->module, stream);
  for (const auto& [input, inactive] : impl_->speculations) {  // write_module splits on these
    stream << "|speculate:" << input << '=' << inactive;
  }
  impl_->function->setName(name);
  if (impl_->loop_function) {
    impl_->loop_function->setName(loop_name);
  }
  return {bytes.data(), bytes.size()};
}

std::string Cgen_llvm::inline_bitcode(std::string& error, bool track_changed) {
  if (!seal(error, track_changed)) {
    return {};
  }
  const std::string name = impl_->function->getName().str();
  impl_->function->setName("__lhd_shared_color");
  const auto loop_name = impl_->loop_function ? impl_->loop_function->getName().str() : std::string{};
  if (impl_->loop_function) {
    impl_->loop_function->setName("__lhd_shared_loop");
  }
  llvm::SmallVector<char, 0> bytes;
  llvm::raw_svector_ostream  stream(bytes);
  llvm::WriteBitcodeToFile(*impl_->module, stream);
  impl_->function->setName(name);
  if (impl_->loop_function) {
    impl_->loop_function->setName(loop_name);
  }
  return {bytes.data(), bytes.size()};
}

// A native kernel is freestanding: write_object rejects every undefined symbol,
// compiler libcalls included. LLVM's default library info for Darwin offers
// memset_pattern{4,8,16}, which LoopIdiomRecognize forms from a store loop (a
// repeated wide constant), so such a kernel failed with "requires external
// symbol _memset_pattern16" (boom4 exe/sim/rob_rows). Mark them unavailable so
// the loop stays a loop. Registered before the PassBuilder defaults, it wins.
static void register_freestanding_library_info(llvm::FunctionAnalysisManager& function_analyses, const llvm::Triple& triple) {
  llvm::TargetLibraryInfoImpl library(triple);
  library.setUnavailable(llvm::LibFunc_memset_pattern4);
  library.setUnavailable(llvm::LibFunc_memset_pattern8);
  library.setUnavailable(llvm::LibFunc_memset_pattern16);
  function_analyses.registerPass([library] { return llvm::TargetLibraryAnalysis(library); });
}

bool Cgen_llvm::write_module(std::string_view path, std::string& error, bool track_changed, bool native, bool dump_bitcode) {
  (void)llvm_debug_args();
  Llvm_pass_profile profile("kernel", path);
  if (!seal(error, track_changed)) {
    return false;
  }
  if (auto* decl = impl_->module->getFunction("__lhd_const_slot")) {
    std::vector<llvm::CallInst*> calls;
    for (auto& fn : *impl_->module) {
      for (auto& block : fn) {
        for (auto& inst : block) {
          if (auto* cslot = kernel_const_slot(inst)) {
            const size_t idx = llvm::cast<llvm::ConstantInt>(cslot->getArgOperand(0))->getZExtValue();
            if (idx >= impl_->bound_constants.size()) {
              error = "native kernel constant slot out of range";
              return false;
            }
            cslot->replaceAllUsesWith(impl_->builder.getInt64(impl_->bound_constants[idx]));
            calls.push_back(cslot);
          }
        }
      }
    }
    for (auto* cslot : calls) {
      cslot->eraseFromParent();
    }
    decl->eraseFromParent();
  }
  profile.mark("finalize-and-verify");

  auto machine = livehd::sim::object_machine(*impl_->module, error);
  if (!machine) {
    return false;
  }
  profile.mark("target-setup");

  // Reset-free fast path (speculate_input); the bitcode digest below sees it.
  auto body_names = std::vector<std::string>{};
  for (auto* body : impl_->split_speculation()) {
    body_names.push_back(body->getName().str());
  }
  std::string                input_digest = impl_->binding_digest;
  llvm::SmallVector<char, 0> bitcode;
  if (native && ((!impl_->cache_path.empty() && input_digest.empty()) || dump_bitcode)) {
    llvm::raw_svector_ostream stream(bitcode);
    llvm::WriteBitcodeToFile(*impl_->module, stream);
    if (dump_bitcode) {
      const auto           filename = std::filesystem::path(path).replace_extension(".bc").string();
      std::error_code      ec;
      llvm::raw_fd_ostream dump(filename, ec);
      if (!ec) {
        dump.write(bitcode.data(), bitcode.size());
        dump.close();
        ec = dump.error();
        dump.clear_error();
      }
      if (ec) {
        error = filename + ": " + ec.message();
        return false;
      }
    }
  }
  if (native && !impl_->cache_path.empty()) {
    if (input_digest.empty()) {
      llvm::SHA256 hash;
      hash.update(llvm::StringRef(bitcode.data(), bitcode.size()));
      input_digest = kernel_digest(hash);
    }
    size_t count;
    if (cached_kernel(path, impl_->cache_path, input_digest, impl_->binding_digest.empty() ? nullptr : &count)) {
      if (impl_->cache_reused != nullptr) {
        *impl_->cache_reused = true;
      }
      return true;
    }
  }

  // Optimize the native circuit for execution speed. Explicit loop inlining
  // has already run; retain rolled bodies without restricting straight-line
  // arithmetic and vector simplifications to size-oriented transforms.
  llvm::LoopAnalysisManager     loop_analyses;
  llvm::FunctionAnalysisManager function_analyses;
  llvm::CGSCCAnalysisManager    cgscc_analyses;
  llvm::ModuleAnalysisManager   module_analyses;
  llvm::PipelineTuningOptions   tuning;
  tuning.LoopUnrolling    = false;
  tuning.LoopInterleaving = false;
  llvm::PassBuilder pass_builder(machine.get(), tuning, std::nullopt, profile.callbacks());
  register_freestanding_library_info(function_analyses, impl_->module->getTargetTriple());
  pass_builder.registerModuleAnalyses(module_analyses);
  pass_builder.registerCGSCCAnalyses(cgscc_analyses);
  pass_builder.registerFunctionAnalyses(function_analyses);
  pass_builder.registerLoopAnalyses(loop_analyses);
  pass_builder.crossRegisterProxies(loop_analyses, function_analyses, cgscc_analyses, module_analyses);
  impl_->mark_invariant_loads();
  if (livehd::debug::env<"LHD_SIM_LLVM_DUMP_IR">() != nullptr) {  // also the module as built, before O2 (.pre.ll)
    std::error_code      ec;
    llvm::raw_fd_ostream ir(std::string(path) + ".pre.ll", ec);
    if (!ec) {
      impl_->module->print(ir, nullptr);
    }
  }
  // LHD_SIM_LLVM_TIME=1: per-kernel cost report on stderr (debug only).
  const bool time_kernels = livehd::debug::env<"LHD_SIM_LLVM_TIME">() != nullptr;
  size_t     pre_insts    = 0;
  const auto t_o2_start   = std::chrono::steady_clock::now();
  if (time_kernels) {
    for (const auto& function : *impl_->module) {
      for (const auto& block : function) {
        pre_insts += block.size();
      }
    }
  }
  auto pipeline = pass_builder.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
  pipeline.run(*impl_->module, module_analyses);
  const auto t_o2_end = std::chrono::steady_clock::now();
  if (livehd::debug::env<"LHD_SIM_LLVM_NO_ARRAY_CARRY">() == nullptr) {
    for (auto& function : *impl_->module) {
      // Inner loops first, then each enclosing level (bounded: nesting depth).
      bool any = false;
      for (int level = 0; level < 8 && carry_arrays_in_place(function) != 0; ++level) {
        any = true;
      }
      if (any) {
        function_analyses.invalidate(function, llvm::PreservedAnalyses::none());
      }
    }
  }
  if (impl_->loop_function != nullptr) {
    // Clean up hoisted loop expressions without perturbing straight-line
    // colors with a second global instruction-combining sweep.
    llvm::FunctionPassManager loop_cleanup;
    loop_cleanup.addPass(llvm::InstCombinePass());
    loop_cleanup.run(*impl_->loop_function, function_analyses);
    short_circuit_loop_carries(*impl_->loop_function);
    function_analyses.invalidate(*impl_->loop_function, llvm::PreservedAnalyses::none());
  }
  // Conditional regions: branch over expensive select arms (see
  // conditionalize_selects). Debug: LHD_SIM_LLVM_NO_BRANCH=1 disables it,
  // LHD_SIM_LLVM_BRANCH_MIN=<n> sets the arm-size threshold (default 4).
  // By name: interprocedural passes (dead-argument elimination) may have
  // replaced an internal body of the reset split with a new function, and the
  // inliner folds both into the dispatcher (impl_->function) by default.
  std::vector<llvm::Function*> post_bodies;
  for (const auto& body_name : body_names) {
    if (auto* body = impl_->module->getFunction(body_name); body != nullptr && !body->isDeclaration()) {
      post_bodies.push_back(body);
    }
  }
  if (post_bodies.empty() && impl_->function != nullptr) {
    post_bodies.push_back(impl_->function);
  }
  for (auto* body : post_bodies) {
    if (const auto min_cost = branch_min_cost(); min_cost != 0) {
      if (conditionalize_selects(*body, min_cost) != 0 && livehd::debug::env<"LHD_SIM_LLVM_NO_SCOPE_SINK">() == nullptr) {
        sink_into_use_blocks(*body);
        function_analyses.invalidate(*body, llvm::PreservedAnalyses::none());
      }
    }
    // conditionalize_selects never moves memory reads: a load only one arm
    // uses still runs before the branch, on every call. LLVM's Sink pass moves
    // an instruction (a load when no store in between may alias it) into the
    // single successor block that uses it.
    if (livehd::debug::env<"LHD_SIM_LLVM_NO_SINK">() == nullptr) {
      llvm::FunctionPassManager sink;
      sink.addPass(llvm::SinkingPass());
      sink.run(*body, function_analyses);
    }
    // Recompute far-used invariant values near their uses instead of keeping
    // them live (rematerialize_invariant).
    if (const auto distance = remat_distance(); distance != 0 && rematerialize_invariant(*body, distance) != 0) {
      function_analyses.invalidate(*body, llvm::PreservedAnalyses::none());
    }
    // Then shorten live ranges (shrink_live_ranges), opt-in: LHD_SIM_LLVM_SHRINK=1.
    if (shrink_enabled() && shrink_live_ranges(*body) != 0) {
      function_analyses.invalidate(*body, llvm::PreservedAnalyses::none());
    }
  }
  profile.mark("ir-optimization");

  // Legalizing an oversized integer produces thousands of native operations.
  // Keep such kernels in separate functions so AlwaysInliner cannot combine
  // many wide packed-array operations into one enormous scheduling region.
  const auto wide_integer = [](llvm::Type* type) { return type->isIntegerTy() && type->getIntegerBitWidth() > 4096; };
  bool       wide_kernel  = false;
  for (auto& block : *impl_->function) {
    for (auto& instruction : block) {
      wide_kernel = wide_integer(instruction.getType());
      for (const auto& operand : instruction.operands()) {
        wide_kernel |= wide_integer(operand->getType());
      }
      if (wide_kernel) {
        break;
      }
    }
    if (wide_kernel) {
      break;
    }
  }
  if (wide_kernel) {
    impl_->function->removeFnAttr(llvm::Attribute::AlwaysInline);
    impl_->function->addFnAttr(llvm::Attribute::NoInline);
  }

  // Emit into MEMORY, then hand the bytes to File_output rather than writing
  // the file directly. The object is a link input keyed on mtime by the
  // generated build.ninja, so an unconditional truncate+rewrite forced a relink
  // on every single `lhd sim` — including one where nothing changed at all and
  // the object came out byte-identical. Every other generated artifact in the
  // sim tree already goes through the same write-if-different path; this one
  // was the lone hole, and it is why the LLVM backend could never reach a
  // no-work warm rebuild.
  //
  // Buffering one color object also lets us validate its external dependencies
  // before publishing it as a usable build input.
  llvm::SmallVector<char, 0> object_buffer;
  llvm::raw_svector_ostream  object(object_buffer);
  if (native) {
    // Expand memory intrinsics before instruction selection can turn a large
    // packed copy/clear into a call to libc.
    std::vector<llvm::MemIntrinsic*> memory_ops;
    for (auto& function : *impl_->module) {
      for (auto& block : function) {
        for (auto& instruction : block) {
          if (auto* memory = llvm::dyn_cast<llvm::MemIntrinsic>(&instruction)) {
            memory_ops.push_back(memory);
          }
        }
      }
    }
    for (auto* memory : memory_ops) {
      const auto& tti = function_analyses.getResult<llvm::TargetIRAnalysis>(*memory->getFunction());
      if (auto* copy = llvm::dyn_cast<llvm::MemCpyInst>(memory)) {
        llvm::expandMemCpyAsLoop(copy, tti);
      } else if (auto* clear = llvm::dyn_cast<llvm::MemSetInst>(memory)) {
        llvm::expandMemSetAsLoop(clear);
      } else if (auto* move = llvm::dyn_cast<llvm::MemMoveInst>(memory)) {
        if (!llvm::expandMemMoveAsLoop(move, tti)) {
          error = "cannot inline memory move";
          return false;
        }
      } else {
        error = "unsupported memory intrinsic";
        return false;
      }
      memory->eraseFromParent();
    }
    // Debug only: the optimized IR next to the object (`<object>.opt.ll`).
    if (livehd::debug::env<"LHD_SIM_LLVM_DUMP_IR">() != nullptr) {
      std::error_code      ec;
      llvm::raw_fd_ostream ir(std::string(path) + ".opt.ll", ec);
      if (!ec) {
        impl_->module->print(ir, nullptr);
      }
    }
    // LHD_SIM_LLVM_EMIT_OPT=0..3 forces the machine-code optimization level (default 2). A lower
    // level compiles huge single-block functions faster but runs markedly slower (gemmini16:
    // 0.41 s vs 0.22 s per 20k cycles), so it is opt-in, not a size heuristic.
    {
      int level = 2;
      if (const auto* forced = livehd::debug::env<"LHD_SIM_LLVM_EMIT_OPT">()) {
        level = std::atoi(forced);
      }
      if (level != 2) {
        const auto  cg = level <= 0 ? llvm::CodeGenOptLevel::None
                                    : (level == 1 ? llvm::CodeGenOptLevel::Less : llvm::CodeGenOptLevel::Aggressive);
        std::string ignored;
        auto        lowered = livehd::sim::object_machine(*impl_->module, ignored, cg);
        if (lowered) {
          lowered->setOptLevel(cg);
          machine = std::move(lowered);
        }
      }
    }
    split_oversized_blocks(*impl_->module);
    llvm::legacy::PassManager emit;
    if (machine->addPassesToEmitFile(emit, object, nullptr, llvm::CodeGenFileType::ObjectFile)) {
      error = "LLVM target cannot emit native color objects";
      return false;
    }
    const auto t_emit_start = std::chrono::steady_clock::now();
    emit.run(*impl_->module);
    if (time_kernels) {
      size_t post_insts = 0;
      for (const auto& function : *impl_->module) {
        for (const auto& block : function) {
          post_insts += block.size();
        }
      }
      const auto ms = [](auto from, auto to) { return std::chrono::duration<double, std::milli>(to - from).count(); };
      std::fprintf(stderr,
                   "llvm-kernel-time %s pre=%zu post=%zu o2_ms=%.0f emit_ms=%.0f\n",
                   std::string(path).c_str(),
                   pre_insts,
                   post_insts,
                   ms(t_o2_start, t_o2_end),
                   ms(t_emit_start, std::chrono::steady_clock::now()));
    }
    auto parsed = llvm::object::ObjectFile::createObjectFile(
        llvm::MemoryBufferRef(llvm::StringRef(object_buffer.data(), object_buffer.size()), "color.o"));
    if (!parsed) {
      error = llvm::toString(parsed.takeError());
      return false;
    }
    for (const auto& symbol : (*parsed)->symbols()) {
      auto flags = symbol.getFlags();
      if (!flags) {
        error = llvm::toString(flags.takeError());
        return false;
      }
      if ((*flags & llvm::object::BasicSymbolRef::SF_Undefined) == 0) {
        continue;
      }
      auto name = symbol.getName();
      if (!name) {
        error = llvm::toString(name.takeError());
        return false;
      }
      // ELF's mandatory null symbol has no dependency. Every named undefined
      // symbol, including a compiler-generated libcall, violates the ABI.
      if (!name->empty()) {
        error = "native LLVM color requires external symbol " + name->str();
        return false;
      }
    }

  } else {
    llvm::WriteBitcodeToFile(*impl_->module, object);
  }
  {
    File_output out{path};
    out.append(std::string_view(object_buffer.data(), object_buffer.size()));
  }
  if (!input_digest.empty()) {
    // Publish only after validation and the object write. A missing, truncated
    // or mismatched pair is a miss, including interruption between the writes.
    File_output cached{impl_->cache_path};
    cached.append(input_digest);
    cached.append(object_digest(llvm::StringRef(object_buffer.data(), object_buffer.size())));
    if (!impl_->binding_digest.empty()) {
      const size_t count = instruction_count();
      cached.append({reinterpret_cast<const char*>(&count), sizeof(count)});
    }
  }
  profile.mark("bitcode-serialize-and-write");
  return true;
}

bool Cgen_llvm::link_bitcode_object(std::string_view host_path, const std::vector<std::string>& kernel_paths,
                                    std::string_view object_path, std::string& error) {
  Llvm_pass_profile profile("host-and-kernels", object_path);
  llvm::LLVMContext context;
  const auto        read_module = [&](std::string_view path) -> std::unique_ptr<llvm::Module> {
    auto buffer = llvm::MemoryBuffer::getFile(path);
    if (!buffer) {
      error = std::string(path) + ": " + buffer.getError().message();
      return nullptr;
    }
    auto parsed = llvm::parseBitcodeFile((*buffer)->getMemBufferRef(), context);
    if (!parsed) {
      error = std::string(path) + ": " + llvm::toString(parsed.takeError());
      return nullptr;
    }
    return std::move(*parsed);
  };

  auto module = read_module(host_path);
  if (!module) {
    return false;
  }
  llvm::Linker linker(*module);
  for (const auto& path : kernel_paths) {
    auto kernel = read_module(path);
    if (!kernel) {
      return false;
    }
    kernel->setTargetTriple(module->getTargetTriple());
    kernel->setDataLayout(module->getDataLayout());
    if (linker.linkInModule(std::move(kernel))) {
      error = "LLVM failed to link color bitcode " + path;
      return false;
    }
  }
  profile.mark("read-and-link-bitcode");

  // The host bitcode was produced by the HOST compiler, and lhd -- not that
  // compiler -- now lowers it. A frontend may therefore have requested a stack
  // probe this LLVM's backend cannot emit: Apple clang stamps
  // `"probe-stack"="__chkstk_darwin"` on every function with a large frame (the
  // generated evaluator's Slop locals reach that easily), and
  // AArch64FunctionInfo hard-fails with `report_fatal_error("Unsupported stack
  // probing method")` on any value but "inline-asm". That is an abort inside
  // llvm_sim_link, not a diagnosable error, so it must be normalized here.
  //
  // REWRITTEN, not dropped: the probe exists so a frame larger than a guard page
  // touches every page on the way down. LLVM's own "inline-asm" probing does the
  // same job with code this backend can emit, so protection is preserved.
  const auto normalize_stack_probe = [](llvm::Module& m) {
    if (const auto* flag = llvm::dyn_cast_or_null<llvm::MDString>(m.getModuleFlag("probe-stack"));
        flag != nullptr && flag->getString() != "inline-asm") {
      m.setModuleFlag(llvm::Module::Override, "probe-stack", llvm::MDString::get(m.getContext(), "inline-asm"));
    }
    for (auto& function : m.functions()) {
      if (function.hasFnAttribute("probe-stack") && function.getFnAttribute("probe-stack").getValueAsString() != "inline-asm") {
        function.addFnAttr("probe-stack", "inline-asm");  // replaces the existing string attribute
      }
    }
  };
  normalize_stack_probe(*module);

  auto machine = livehd::sim::object_machine(*module, error);
  if (!machine) {
    return false;
  }
  for (auto& function : *module) {
    // Cold support may explicitly use optnone; LLVM forbids combining it
    // with optsize. Preserve that function-level override.
    if (!function.isDeclaration() && !function.hasFnAttribute(llvm::Attribute::OptimizeNone)) {
      function.addFnAttr(llvm::Attribute::OptimizeForSize);
    }
  }
  profile.mark("target-setup");

  // Which kernels does THIS module actually call? Recorded BEFORE the inliner
  // runs, because afterwards every in-module call site is gone and use_empty()
  // can no longer tell "inlined away here" from "called from another TU".
  //
  // cgen_sim SHARDS the evaluator above ~16k version sites
  // (direct_color_eval_shards) and emits those color bodies -- the inlined LLVM
  // ABI call included -- into `<mod>.color-eval-<n>.cpp`, which the host build
  // compiles to an ORDINARY object. The kernel bitcode is still grouped with
  // `<mod>.cpp`, so for a sharded color this module holds the DEFINITION and
  // never the call. Internalizing every kernel regardless, and letting GlobalDCE
  // reclaim what the inliner emptied, deleted the definition the shard object
  // still names -- an undefined-symbol link failure that appears only on a
  // design big enough to shard.
  llvm::StringSet<> locally_called;
  for (auto& function : module->functions()) {
    if (!function.isDeclaration() && function.getName().starts_with("__lhd_color_kernel_") && !function.use_empty()) {
      locally_called.insert(function.getName());
    }
  }

  llvm::LoopAnalysisManager     loop_analyses;
  llvm::FunctionAnalysisManager function_analyses;
  llvm::CGSCCAnalysisManager    cgscc_analyses;
  llvm::ModuleAnalysisManager   module_analyses;
  llvm::PipelineTuningOptions   tuning;
  tuning.LoopUnrolling    = false;
  tuning.LoopInterleaving = false;
  llvm::PassBuilder pass_builder(machine.get(), tuning, std::nullopt, profile.callbacks());
  register_freestanding_library_info(function_analyses, module->getTargetTriple());
  pass_builder.registerModuleAnalyses(module_analyses);
  pass_builder.registerCGSCCAnalyses(cgscc_analyses);
  pass_builder.registerFunctionAnalyses(function_analyses);
  pass_builder.registerLoopAnalyses(loop_analyses);
  pass_builder.crossRegisterProxies(loop_analyses, function_analyses, cgscc_analyses, module_analyses);
  llvm::ModulePassManager pipeline;
  pipeline.addPass(llvm::AlwaysInlinerPass());
  // LLVM 23 expresses -Os as O2 plus the function optsize attributes above.
  pipeline.addPass(pass_builder.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2));
  pipeline.run(*module, module_analyses);

  for (auto& function : module->functions()) {
    if (!function.isDeclaration() && locally_called.contains(function.getName())) {
      function.setLinkage(llvm::GlobalValue::InternalLinkage);  // inlined here; GlobalDCE below reclaims it
    }
  }
  llvm::ModulePassManager cleanup;
  cleanup.addPass(llvm::GlobalDCEPass());
  cleanup.run(*module, module_analyses);
  profile.mark("ir-optimization");

  llvm::SmallVector<char, 0> native_buffer;
  llvm::raw_svector_ostream  native(native_buffer);
  split_oversized_blocks(*module);
  llvm::legacy::PassManager emit;
  if (machine->addPassesToEmitFile(emit, native, nullptr, llvm::CodeGenFileType::ObjectFile)) {
    error = "LLVM target cannot emit linked simulator objects";
    return false;
  }
  emit.run(*module);
  profile.mark("native-code-generation");
  {
    File_output out{object_path};
    out.append(std::string_view(native_buffer.data(), native_buffer.size()));
  }
  profile.mark("native-object-write");
  return true;
}
