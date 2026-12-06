// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "descriptor.hpp"

// iassert.hpp defines a macro named I, which LLVM headers use as an identifier.
// Hide it so the include order (clang-format regroups includes) does not matter.
#pragma push_macro("I")
#undef I
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#pragma pop_macro("I")

namespace livehd::sim::tb_llvm {

struct Kernel_profile {
  std::map<std::string, uint64_t> calls;
  uint64_t max_calls = 0;
};

Kernel_profile read_kernel_profile(const std::filesystem::path& directory);

class Module_gen {
public:
  explicit Module_gen(bool counts, const std::map<std::string, uint64_t>* prof = nullptr, uint64_t prof_max = 0);

  llvm::LLVMContext& ctx() { return ctx_; }
  llvm::Module& mod() { return mod_; }
  llvm::IntegerType* ity(unsigned w) { return llvm::IntegerType::get(ctx_, w); }
  llvm::IRBuilder<>& b() { return b_; }

  // Ordinary stepping, explicit edges, settle, and dirty-bit initialization.
  void emit_dut(const Dut& d, bool explicit_clock);
  void emit_waveform_step(const Dut& d, llvm::Value* state, llvm::Value* level, llvm::Value* previous);

  const bool eval_counts;
  llvm::Type* i64_ = nullptr;
  llvm::Type* i1_ = nullptr;
  llvm::Type* ptr_ = nullptr;
  llvm::Type* void_ = nullptr;

private:
  void attach_branch_prof(llvm::Instruction* br, uint64_t taken_calls);
  uint64_t kernel_calls_of(const std::string& name) const;

  const std::map<std::string, uint64_t>* profile_calls_;
  uint64_t profile_max_;
  llvm::FunctionType* kernel_ty_ = nullptr;
  llvm::LLVMContext ctx_;
  llvm::Module mod_;
  llvm::IRBuilder<> b_;
  std::map<std::string, unsigned> dut_clock_modes_;
};

std::string dut_symbol(std::string_view stem);
bool emit_object(llvm::Module& mod, const std::string& path, std::string& error, bool dump_bitcode, std::optional<uint64_t> cache_salt);

}  // namespace livehd::sim::tb_llvm
