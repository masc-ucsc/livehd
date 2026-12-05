// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "llvm/ADT/SmallVector.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"

namespace livehd::sim {

inline llvm::SmallVector<char, 0> serialize_bitcode(const llvm::Module& module) {
  llvm::SmallVector<char, 0> buffer;
  llvm::raw_svector_ostream stream(buffer);
  llvm::WriteBitcodeToFile(module, stream);
  return buffer;
}

inline bool emit_native_object(llvm::Module& module, llvm::TargetMachine& machine, llvm::raw_pwrite_stream& output) {
  llvm::legacy::PassManager emit;
  if (machine.addPassesToEmitFile(emit, output, nullptr, llvm::CodeGenFileType::ObjectFile)) {
    return false;
  }
  emit.run(module);
  return true;
}

}  // namespace livehd::sim
