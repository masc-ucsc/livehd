// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "sim_tb_module.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>

#include "file_utils.hpp"
#include "llvm/IR/MDBuilder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Support/SHA256.h"
#include "sim_llvm_object.hpp"
#include "sim_llvm_target.hpp"

namespace livehd::sim::tb_llvm {

namespace fs = std::filesystem;
using llvm::BasicBlock;
using llvm::ConstantInt;
using llvm::Function;
using llvm::Value;

Kernel_profile read_kernel_profile(const fs::path& directory) {
  Kernel_profile profile;
  std::ifstream input(directory / "eval_kernels.txt");
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string test, instance, kernel;
    uint64_t calls = 0;
    if (fields >> test >> instance >> kernel >> calls) {
      auto& total = profile.calls[kernel];
      total += calls;
      profile.max_calls = std::max(profile.max_calls, total);
    }
  }
  return profile;
}

std::string dut_symbol(std::string_view s) {
  std::string o;
  for (const char c : s) {
    o += std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_';
  }
  return o;
}

Module_gen::Module_gen(bool counts, const std::map<std::string, uint64_t>* prof, uint64_t prof_max)
    : eval_counts(counts), profile_calls_(prof), profile_max_(prof_max), mod_("prp_tb", ctx_), b_(ctx_) {
  i64_ = llvm::Type::getInt64Ty(ctx_);
  i1_  = llvm::Type::getInt1Ty(ctx_);
  ptr_ = llvm::PointerType::get(ctx_, 0);
  void_ = llvm::Type::getVoidTy(ctx_);
  kernel_ty_ = llvm::FunctionType::get(void_, {ptr_, ptr_}, false);
}

void Module_gen::attach_branch_prof(llvm::Instruction* br, uint64_t taken_calls) {
  if (profile_calls_ == nullptr || profile_max_ == 0 || br == nullptr) {
    return;
  }
  const uint64_t cap = std::min(taken_calls, profile_max_);
  const uint32_t w_t = static_cast<uint32_t>(std::min<uint64_t>(cap + 1, 1000000));
  const uint32_t w_f = static_cast<uint32_t>(std::min<uint64_t>((profile_max_ - cap) + 1, 1000000));
  br->setMetadata(llvm::LLVMContext::MD_prof, llvm::MDBuilder(ctx_).createBranchWeights(w_t, w_f));
}

uint64_t Module_gen::kernel_calls_of(const std::string& name) const {
  if (profile_calls_ == nullptr) {
    return 0;
  }
  const auto it = profile_calls_->find(name);
  return it == profile_calls_->end() ? 0 : it->second;
}

void Module_gen::emit_dut(const Dut& d, bool explicit_clock) {
  const unsigned mode = explicit_clock ? 2 : 1;
  auto [it, first]    = dut_clock_modes_.try_emplace(d.stem, mode);
  if (!first && (it->second & mode) != 0) {
    return;
  }
  it->second |= mode;
  const auto fty = llvm::FunctionType::get(void_, {ptr_}, false);
  const auto mk  = [&](const std::string& name) {
    const bool exported = name.starts_with("sim_settle_") || name.starts_with("sim_dirty_");
    auto*      f
        = Function::Create(fty, exported ? llvm::GlobalValue::ExternalLinkage : llvm::GlobalValue::InternalLinkage, name, mod_);
    b_.SetInsertPoint(BasicBlock::Create(ctx_, "entry", f));
    return f;
  };
  // Activity gating: edge kernels own bits 0.., then fall, then settle (the order lnast_llvm numbered them in).
  // A native DUT kernel reads or modifies only its state allocation. This
  // also lets LLVM keep unrelated testbench locals across a kernel call.
  const auto kernel = [&](const std::string& name) {
    auto callee = mod_.getOrInsertFunction(name, kernel_ty_);
    llvm::cast<Function>(callee.getCallee())->setMemoryEffects(llvm::MemoryEffects::argMemOnly());
    return callee;
  };
  // The first word following DUT storage is reserved by the driver. Count
  // in the two additional per-instance words only in an instrumented image.
  const auto add_evaluations = [&](Function* self, size_t counter, size_t amount) {
    if (eval_counts && amount != 0) {
      auto* p = b_.CreateGEP(i64_, self->getArg(0), {ConstantInt::get(i64_, d.words + 1 + counter)});
      b_.CreateStore(b_.CreateAdd(b_.CreateLoad(i64_, p), ConstantInt::get(i64_, amount)), p);
    }
  };
  // sim.eval_counts also profiles every kernel: two words each (calls, cycle-counter ticks) after the two
  // aggregate counters, slot by kernel name (<sim dir>/eval_kernels.txt lists them in call order).
  std::map<std::string, size_t> profile_slot;
  if (eval_counts) {  // the slots follow the descriptor: edge, fall, settle kernels, then the two commits
    for (const auto* list : {&d.edge, &d.fall, &d.settle}) {
      for (const auto& name : *list) {
        profile_slot.try_emplace(name, profile_slot.size());
      }
    }
    profile_slot.try_emplace(d.commit.empty() ? std::string{"<commit>"} : d.commit, profile_slot.size());
    profile_slot.try_emplace(d.fall_commit.empty() ? std::string{"<fall_commit>"} : d.fall_commit, profile_slot.size());
  }
  const auto invoke = [&](Function* self, const std::string& name, llvm::FunctionCallee callee, Value* s) {
    auto* null_ptr = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptr_));
    if (!eval_counts) {
      b_.CreateCall(callee, {s, null_ptr});
      return;
    }
    const auto slot = profile_slot.try_emplace(name, profile_slot.size()).first;
    auto*      t0   = b_.CreateIntrinsic(i64_, llvm::Intrinsic::readcyclecounter, {});
    b_.CreateCall(callee, {s, null_ptr});
    auto*      t1   = b_.CreateIntrinsic(i64_, llvm::Intrinsic::readcyclecounter, {});
    const auto base = d.words + 1 + 2 + 2 * slot->second;
    auto*      n    = b_.CreateGEP(i64_, self->getArg(0), {ConstantInt::get(i64_, base)});
    auto*      tk   = b_.CreateGEP(i64_, self->getArg(0), {ConstantInt::get(i64_, base + 1)});
    b_.CreateStore(b_.CreateAdd(b_.CreateLoad(i64_, n), ConstantInt::get(i64_, 1)), n);
    b_.CreateStore(b_.CreateAdd(b_.CreateLoad(i64_, tk), b_.CreateSub(t1, t0)), tk);
  };
  size_t     bit  = 0;
  const auto call = [&](Function* self, const std::string& name, const Dut::Guard* guard = nullptr) {
    llvm::FunctionCallee callee = kernel(name);
    Value*               s      = self->getArg(0);
    if (guard != nullptr && guard->word >= 0) {  // 3f-fluid TG: a token-region kernel runs on its predicate alone
      bit += d.gate_bits != 0 ? 1 : 0;           // its dirty bit is nobody's business
      uint64_t gmask = 0;
      if (guard->shift < 64) {
        const uint32_t eff_w = std::min<uint32_t>(guard->width, 64 - guard->shift);
        gmask                = (eff_w >= 64 ? ~uint64_t{0} : ((uint64_t{1} << eff_w) - 1)) << guard->shift;
      }
      Value* w    = b_.CreateAnd(b_.CreateLoad(i64_, b_.CreateGEP(i64_, s, {ConstantInt::get(i64_, static_cast<uint64_t>(guard->word))})),
                                 ConstantInt::get(i64_, gmask));
      Value* on   = guard->neg ? b_.CreateICmpEQ(w, ConstantInt::get(i64_, 0)) : b_.CreateICmpNE(w, ConstantInt::get(i64_, 0));
      auto*  then = BasicBlock::Create(ctx_, "token", self);
      auto*  cont = BasicBlock::Create(ctx_, "next", self);
      attach_branch_prof(b_.CreateCondBr(on, then, cont), kernel_calls_of(name));
      b_.SetInsertPoint(then);
      add_evaluations(self, 1, 1);
      invoke(self, name, callee, s);
      b_.CreateBr(cont);
      b_.SetInsertPoint(cont);
      return;
    }
    if (d.gate_bits == 0) {
      add_evaluations(self, 1, 1);
      invoke(self, name, callee, s);
      return;
    }
    const size_t   word = d.gate_word + bit / 64;
    const uint64_t mask = uint64_t{1} << (bit % 64);
    ++bit;
    Value* gp   = b_.CreateGEP(i64_, s, {ConstantInt::get(i64_, word)});
    Value* w    = b_.CreateLoad(i64_, gp);
    Value* on   = b_.CreateICmpNE(b_.CreateAnd(w, ConstantInt::get(i64_, mask)), ConstantInt::get(i64_, 0));
    auto*  then = BasicBlock::Create(ctx_, "run", self);
    auto*  cont = BasicBlock::Create(ctx_, "next", self);
    attach_branch_prof(b_.CreateCondBr(on, then, cont), kernel_calls_of(name));
    b_.SetInsertPoint(then);
    Value* w2 = b_.CreateLoad(i64_, gp);
    b_.CreateStore(b_.CreateAnd(w2, ConstantInt::get(i64_, ~mask)), gp);
    add_evaluations(self, 1, 1);
    invoke(self, name, callee, s);
    b_.CreateBr(cont);
    b_.SetInsertPoint(cont);
  };
  const auto plain = [&](Function* self, const std::string& name) {
    invoke(self, name, kernel(name), self->getArg(0));
  };
  // A zero dirty word skips its entire group. Within a live group re-read every
  // bit in order: a kernel can mark a later kernel during this same phase.
  const auto phase = [&](Function* self, const std::vector<std::string>& functions, size_t first_bit,
                         const std::vector<Dut::Guard>* guards = nullptr) {
    add_evaluations(self, 0, functions.size());
    bit                = first_bit;
    const auto guarded = [&](size_t i) { return guards != nullptr && i < guards->size() && (*guards)[i].word >= 0; };
    if (eval_counts && d.gate_bits != 0 && functions.size() >= 64) {
      // Instrumented large gated phase: compact table-driven cttz dispatcher so
      // eval_counts compiles in milliseconds instead of emitting thousands of cycle-counter blocks.
      std::vector<llvm::Constant*> fn_ptrs;
      fn_ptrs.reserve(functions.size());
      std::vector<llvm::Constant*> slot_ids;
      if (eval_counts) {
        slot_ids.reserve(functions.size());
      }
      for (const auto& name : functions) {
        fn_ptrs.push_back(llvm::cast<llvm::Constant>(kernel(name).getCallee()));
        if (eval_counts) {
          const auto slot = profile_slot.try_emplace(name, profile_slot.size()).first;
          slot_ids.push_back(ConstantInt::get(i64_, slot->second));
        }
      }
      auto* fn_arr_ty = llvm::ArrayType::get(ptr_, fn_ptrs.size());
      auto* fn_table  = new llvm::GlobalVariable(mod_,
                                                 fn_arr_ty,
                                                 true,
                                                 llvm::GlobalValue::InternalLinkage,
                                                 llvm::ConstantArray::get(fn_arr_ty, fn_ptrs),
                                                 "sim_fns_" + dut_symbol(d.stem));
      llvm::GlobalVariable* slot_table = nullptr;
      if (eval_counts) {
        auto* slot_arr_ty = llvm::ArrayType::get(i64_, slot_ids.size());
        slot_table        = new llvm::GlobalVariable(mod_,
                                                     slot_arr_ty,
                                                     true,
                                                     llvm::GlobalValue::InternalLinkage,
                                                     llvm::ConstantArray::get(slot_arr_ty, slot_ids),
                                                     "sim_slots_" + dut_symbol(d.stem));
      }
      auto*                        entry_ty = llvm::ArrayType::get(i64_, 4);
      std::vector<llvm::Constant*> plan_entries;
      for (size_t i = 0; i < functions.size();) {
        if (guarded(i)) {
          const auto& g        = (*guards)[i];
          uint64_t    gmask    = 0;
          if (g.shift < 64) {
            const uint32_t eff_w = std::min<uint32_t>(g.width, 64 - g.shift);
            gmask                = (eff_w >= 64 ? ~uint64_t{0} : ((uint64_t{1} << eff_w) - 1)) << g.shift;
          }
          plan_entries.push_back(llvm::ConstantArray::get(
              entry_ty,
              {ConstantInt::get(i64_, gmask),
               ConstantInt::get(i64_, static_cast<uint64_t>(g.word)),
               ConstantInt::get(i64_, i),
               ConstantInt::get(i64_, g.neg ? 2 : 1)}));
          ++bit;
          ++i;
          continue;
        }
        size_t count = std::min(64 - bit % 64, functions.size() - i);
        for (size_t j = 1; j < count; ++j) {
          if (guarded(i + j)) {
            count = j;
            break;
          }
        }
        const size_t   lo   = bit % 64;
        const uint64_t mask = (~uint64_t{0} >> (64 - count)) << lo;
        const uint64_t word = d.gate_word + bit / 64;
        const uint64_t foff = static_cast<uint64_t>(i) - static_cast<uint64_t>(lo);
        plan_entries.push_back(llvm::ConstantArray::get(
            entry_ty,
            {ConstantInt::get(i64_, mask),
             ConstantInt::get(i64_, word),
             ConstantInt::get(i64_, foff),
             ConstantInt::get(i64_, 0)}));
        bit += count;
        i += count;
      }
      auto* plan_arr_ty = llvm::ArrayType::get(entry_ty, plan_entries.size());
      auto* plan_table  = new llvm::GlobalVariable(mod_,
                                                   plan_arr_ty,
                                                   true,
                                                   llvm::GlobalValue::InternalLinkage,
                                                   llvm::ConstantArray::get(plan_arr_ty, plan_entries),
                                                   "sim_plan_" + dut_symbol(d.stem));

      Value* s        = self->getArg(0);
      auto*  null_ptr = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ptr_));
      const auto emit_indirect_call = [&](Value* k_idx) {
        add_evaluations(self, 1, 1);
        Value* fp = b_.CreateLoad(ptr_, b_.CreateInBoundsGEP(ptr_, fn_table, {k_idx}));
        if (!eval_counts) {
          b_.CreateCall(kernel_ty_, fp, {s, null_ptr});
          return;
        }
        Value* slot = b_.CreateLoad(i64_, b_.CreateInBoundsGEP(i64_, slot_table, {k_idx}));
        auto*  t0   = b_.CreateIntrinsic(i64_, llvm::Intrinsic::readcyclecounter, {});
        b_.CreateCall(kernel_ty_, fp, {s, null_ptr});
        auto*  t1   = b_.CreateIntrinsic(i64_, llvm::Intrinsic::readcyclecounter, {});
        Value* base = b_.CreateAdd(ConstantInt::get(i64_, d.words + 1 + 2), b_.CreateShl(slot, ConstantInt::get(i64_, 1)));
        Value* n    = b_.CreateGEP(i64_, s, {base});
        Value* tk   = b_.CreateGEP(i64_, s, {b_.CreateAdd(base, ConstantInt::get(i64_, 1))});
        b_.CreateStore(b_.CreateAdd(b_.CreateLoad(i64_, n), ConstantInt::get(i64_, 1)), n);
        b_.CreateStore(b_.CreateAdd(b_.CreateLoad(i64_, tk), b_.CreateSub(t1, t0)), tk);
      };

      auto* pre      = b_.GetInsertBlock();
      auto* loop_hdr = BasicBlock::Create(ctx_, "disp.hdr", self);
      auto* is_dirty = BasicBlock::Create(ctx_, "disp.dirty", self);
      auto* bit_loop = BasicBlock::Create(ctx_, "disp.bit", self);
      auto* is_guard = BasicBlock::Create(ctx_, "disp.guard", self);
      auto* guard_do = BasicBlock::Create(ctx_, "disp.gdo", self);
      auto* loop_inc = BasicBlock::Create(ctx_, "disp.inc", self);
      auto* loop_end = BasicBlock::Create(ctx_, "disp.end", self);

      b_.CreateBr(loop_hdr);
      b_.SetInsertPoint(loop_hdr);
      auto* idx = b_.CreatePHI(i64_, 2, "p.idx");
      idx->addIncoming(ConstantInt::get(i64_, 0), pre);
      Value* ep       = b_.CreateInBoundsGEP(entry_ty, plan_table, {idx});
      Value* mask_v   = b_.CreateLoad(i64_, b_.CreateInBoundsGEP(i64_, ep, {ConstantInt::get(i64_, 0)}));
      Value* word_v   = b_.CreateLoad(i64_, b_.CreateInBoundsGEP(i64_, ep, {ConstantInt::get(i64_, 1)}));
      Value* foff_v   = b_.CreateLoad(i64_, b_.CreateInBoundsGEP(i64_, ep, {ConstantInt::get(i64_, 2)}));
      Value* kind_v   = b_.CreateLoad(i64_, b_.CreateInBoundsGEP(i64_, ep, {ConstantInt::get(i64_, 3)}));
      b_.CreateCondBr(b_.CreateICmpEQ(kind_v, ConstantInt::get(i64_, 0)), is_dirty, is_guard);

      b_.SetInsertPoint(is_dirty);
      Value* gp        = b_.CreateGEP(i64_, s, {word_v});
      Value* init_act  = b_.CreateAnd(b_.CreateLoad(i64_, gp), mask_v);
      b_.CreateCondBr(b_.CreateIsNotNull(init_act), bit_loop, loop_inc);

      b_.SetInsertPoint(bit_loop);
      auto* rem_phi = b_.CreatePHI(i64_, 2, "d.rem");
      auto* act_phi = b_.CreatePHI(i64_, 2, "d.act");
      rem_phi->addIncoming(mask_v, is_dirty);
      act_phi->addIncoming(init_act, is_dirty);
      Value* b_idx   = b_.CreateIntrinsic(i64_, llvm::Intrinsic::cttz, {act_phi, b_.getTrue()});
      Value* clr_msk = b_.CreateNot(b_.CreateShl(ConstantInt::get(i64_, 1), b_idx));
      b_.CreateStore(b_.CreateAnd(b_.CreateLoad(i64_, gp), clr_msk), gp);
      emit_indirect_call(b_.CreateAdd(foff_v, b_idx));
      Value* next_rem = b_.CreateAnd(rem_phi, b_.CreateShl(ConstantInt::get(i64_, ~uint64_t{1}), b_idx));
      Value* next_act = b_.CreateAnd(b_.CreateLoad(i64_, gp), next_rem);
      auto*  bit_back = b_.GetInsertBlock();
      rem_phi->addIncoming(next_rem, bit_back);
      act_phi->addIncoming(next_act, bit_back);
      b_.CreateCondBr(b_.CreateIsNotNull(next_act), bit_loop, loop_inc);

      b_.SetInsertPoint(is_guard);
      Value* gw     = b_.CreateLoad(i64_, b_.CreateGEP(i64_, s, {word_v}));
      Value* nz     = b_.CreateICmpNE(b_.CreateAnd(gw, mask_v), ConstantInt::get(i64_, 0));
      Value* is_neg = b_.CreateICmpEQ(kind_v, ConstantInt::get(i64_, 2));
      Value* run_g  = b_.CreateXor(nz, is_neg);
      b_.CreateCondBr(run_g, guard_do, loop_inc);

      b_.SetInsertPoint(guard_do);
      emit_indirect_call(foff_v);
      b_.CreateBr(loop_inc);

      b_.SetInsertPoint(loop_inc);
      Value* next_idx = b_.CreateAdd(idx, ConstantInt::get(i64_, 1));
      idx->addIncoming(next_idx, loop_inc);
      b_.CreateCondBr(b_.CreateICmpULT(next_idx, ConstantInt::get(i64_, plan_entries.size())), loop_hdr, loop_end);

      b_.SetInsertPoint(loop_end);
      return;
    }
    for (size_t i = 0; i < functions.size();) {
      if (guarded(i)) {  // 3f-fluid TG: outside any group test
        call(self, functions[i], &(*guards)[i]);
        ++i;
        continue;
      }
      size_t count = std::min(64 - bit % 64, functions.size() - i);
      for (size_t j = 1; j < count; ++j) {  // 3f-fluid TG: a group ends at a region kernel
        if (guarded(i + j)) {
          count = j;
          break;
        }
      }
      if (d.gate_bits != 0 && count > 1) {
        const size_t   lo     = bit % 64;
        const uint64_t mask   = (~uint64_t{0} >> (64 - count)) << lo;
        Value*         s      = self->getArg(0);
        Value*         gp     = b_.CreateGEP(i64_, s, {ConstantInt::get(i64_, d.gate_word + bit / 64)});
        Value*         w0     = b_.CreateLoad(i64_, gp);
        Value*         any    = b_.CreateAnd(w0, ConstantInt::get(i64_, mask));
        auto*          active = BasicBlock::Create(ctx_, "active", self);
        auto*          next   = BasicBlock::Create(ctx_, "next.group", self);
        uint64_t       grp_max = 0;
        if (profile_calls_ != nullptr) {
          for (size_t j = 0; j < count; ++j) {
            grp_max = std::max(grp_max, kernel_calls_of(functions[i + j]));
          }
        }
        attach_branch_prof(b_.CreateCondBr(b_.CreateIsNotNull(any), active, next), grp_max);
        b_.SetInsertPoint(active);
        Value* cur_w = w0;
        for (size_t j = 0; j < count; ++j) {
          const uint64_t bmask     = uint64_t{1} << (lo + j);
          const auto&    name      = functions[i++];
          ++bit;
          Value* on        = b_.CreateICmpNE(b_.CreateAnd(cur_w, ConstantInt::get(i64_, bmask)), ConstantInt::get(i64_, 0));
          auto*  then      = BasicBlock::Create(ctx_, "run", self);
          auto*  cont      = BasicBlock::Create(ctx_, "next", self);
          auto*  from_skip = b_.GetInsertBlock();
          attach_branch_prof(b_.CreateCondBr(on, then, cont), kernel_calls_of(name));
          b_.SetInsertPoint(then);
          b_.CreateStore(b_.CreateAnd(cur_w, ConstantInt::get(i64_, ~bmask)), gp);
          add_evaluations(self, 1, 1);
          invoke(self, name, kernel(name), s);
          if (j + 1 < count) {
            Value*         reloaded = b_.CreateLoad(i64_, gp);
            const uint64_t rem_mask = (~uint64_t{0} >> (64 - (count - 1 - j))) << (lo + j + 1);
            auto*          from_run = b_.GetInsertBlock();
            uint64_t       rem_max  = 0;
            if (profile_calls_ != nullptr) {
              for (size_t k = j + 1; k < count; ++k) {
                rem_max = std::max(rem_max, kernel_calls_of(functions[i + (k - j - 1)]));
              }
            }
            attach_branch_prof(b_.CreateCondBr(b_.CreateIsNotNull(b_.CreateAnd(reloaded, ConstantInt::get(i64_, rem_mask))), cont, next),
                               rem_max);
            b_.SetInsertPoint(cont);
            auto* phi = b_.CreatePHI(i64_, 2, "dw");
            phi->addIncoming(cur_w, from_skip);
            phi->addIncoming(reloaded, from_run);
            cur_w = phi;
          } else {
            b_.CreateBr(cont);
            b_.SetInsertPoint(cont);
          }
        }
        b_.CreateBr(next);
        b_.SetInsertPoint(next);
        continue;
      }
      for (size_t j = 0; j < count; ++j) {
        call(self, functions[i++]);
      }
    }
  };
  const size_t fall_bit   = d.edge.size();
  const size_t settle_bit = fall_bit + d.fall.size();
  const auto   edge       = [&](Function* fn, bool fall) {
    phase(fn, fall ? d.fall : d.edge, fall ? fall_bit : 0, fall ? nullptr : &d.edge_guards);  // 3f-fluid TG: guards
    const auto& commit = fall ? d.fall_commit : d.commit;
    if (!commit.empty()) {
      plain(fn, commit);
    }
  };
  const auto finish = [&](Function* fn) {
    phase(fn, d.settle, settle_bit);
    b_.CreateRetVoid();
  };
  if (explicit_clock) {
    Function* rise = mk("sim_rise_" + dut_symbol(d.stem));
    edge(rise, false);
    finish(rise);
    Function* fall = mk("sim_fall_" + dut_symbol(d.stem));
    edge(fall, true);
    finish(fall);
  } else {
    Function* step = mk("sim_step_" + dut_symbol(d.stem));
    edge(step, false);
    edge(step, true);
    finish(step);
  }
  if (!first) {
    return;
  }
  finish(mk("sim_settle_" + dut_symbol(d.stem)));
  Function* dirty = mk("sim_dirty_" + dut_symbol(d.stem));
  for (size_t w = 0; w < (d.gate_bits + 63) / 64; ++w) {
    const bool     part = w + 1 == (d.gate_bits + 63) / 64 && d.gate_bits % 64 != 0;
    const uint64_t m    = part ? (uint64_t{1} << (d.gate_bits % 64)) - 1 : ~uint64_t{0};
    b_.CreateStore(ConstantInt::get(i64_, m), b_.CreateGEP(i64_, dirty->getArg(0), {ConstantInt::get(i64_, d.gate_word + w)}));
  }
  b_.CreateRetVoid();
}

void Module_gen::emit_waveform_step(const Dut& d, Value* state, Value* level, Value* previous) {
  auto* owner = b_.GetInsertBlock()->getParent();
  auto* rise = BasicBlock::Create(ctx_, "clock.rise", owner);
  auto* check = BasicBlock::Create(ctx_, "clock.check", owner);
  auto* fall = BasicBlock::Create(ctx_, "clock.fall", owner);
  auto* hold = BasicBlock::Create(ctx_, "clock.hold", owner);
  auto* done = BasicBlock::Create(ctx_, "clock.done", owner);
  const auto dispatch = [&](BasicBlock* block, std::string_view phase) {
    b_.SetInsertPoint(block);
    const auto type = llvm::FunctionType::get(void_, {ptr_}, false);
    b_.CreateCall(mod_.getOrInsertFunction(std::string(phase) + dut_symbol(d.stem), type), {state});
    b_.CreateBr(done);
  };
  b_.CreateCondBr(b_.CreateAnd(b_.CreateIsNotNull(level), b_.CreateIsNull(previous)), rise, check);
  dispatch(rise, "sim_rise_");
  b_.SetInsertPoint(check);
  b_.CreateCondBr(b_.CreateAnd(b_.CreateIsNull(level), b_.CreateIsNotNull(previous)), fall, hold);
  dispatch(fall, "sim_fall_");
  dispatch(hold, "sim_settle_");
  b_.SetInsertPoint(done);
}

bool emit_object(llvm::Module& mod, const std::string& path, std::string& err, bool dump_bitcode,
                 std::optional<uint64_t> cache_salt) {
  auto machine = livehd::sim::object_machine(mod, err);
  if (!machine) {
    return false;
  }
  {
    std::string              why;
    llvm::raw_string_ostream os(why);
    if (llvm::verifyModule(mod, &os)) {
      err = "internal: the testbench IR does not verify: " + why;
      return false;
    }
  }
  // Bind reuse to the exact lowered module (including the target layout), the generator build
  // and the bytes on disk. A partial write or a stale sidecar is always a miss.
  const auto digest = [](llvm::StringRef bytes) {
    llvm::SHA256 hash;
    hash.update(bytes);
    const auto sum = hash.final();
    return std::string(reinterpret_cast<const char*>(sum.data()), sum.size());
  };
  std::string                key;
  llvm::SmallVector<char, 0> bitcode;
  if (cache_salt || dump_bitcode) {
    bitcode = livehd::sim::serialize_bitcode(mod);
    if (dump_bitcode) {
      const auto filename = fs::path(path).replace_extension(".bc").string();
      if (const auto ec = file_utils::write_file_atomic(filename, {bitcode.data(), bitcode.size()})) {
        err = std::format("could not write {}: {}", filename, ec.message());
        return false;
      }
    }
  }
  if (cache_salt) {
    key              = std::to_string(*cache_salt) + ":" + digest({bitcode.data(), bitcode.size()});
    const auto saved = file_utils::read_file(path + ".key").value_or(std::string{});
    if (saved.size() == key.size() + 32 && saved.starts_with(key)) {
      const auto bytes = file_utils::read_file(path).value_or(std::string{});
      if (!bytes.empty() && saved == key + digest(bytes)) {
        return true;
      }
    }
  }
  llvm::LoopAnalysisManager     lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager    cgam;
  llvm::ModuleAnalysisManager   mam;
  llvm::PassBuilder             pb(machine.get());
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O2);
  mpm.run(mod, mam);
  llvm::SmallVector<char, 0> buffer;
  llvm::raw_svector_ostream  os(buffer);
  if (!livehd::sim::emit_native_object(mod, *machine, os)) {
    err = "LLVM target cannot emit native testbench objects";
    return false;
  }
  if (const auto ec = file_utils::write_file_atomic(path, {buffer.data(), buffer.size()})) {
    err = std::format("could not write {}: {}", path, ec.message());
    return false;
  }
  if (cache_salt) {
    // The object is usable even if the optional reuse key cannot be saved.
    (void)file_utils::write_file_atomic(path + ".key", key + digest({buffer.data(), buffer.size()}));
  }
  return true;
}

}  // namespace livehd::sim::tb_llvm
