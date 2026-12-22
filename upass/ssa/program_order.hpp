// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <memory>
#include <vector>

#include "lnast.hpp"

namespace upass {

// Same-cycle ordering of a Pyrope scalar register (the `ordering` attribute,
// shared with memories):
//   "program" (default): a read returns the last value written before it in
//                        program order, like a `mut`; the flop output when no
//                        write precedes it.
//   "old":               every read is the flop output, wherever it sits.
//
// Every later pass (SSA, constprop, tolg) treats a register name as the flop
// output, position independent. This step keeps that contract: a register read
// after a write gets a companion variable `<reg>__next` that starts as the
// register, follows each of its writes, and serves the reads a write precedes.
// A register with no such read is left alone, so its hardware does not change.
//
// Runs once per lambda body, before SSA. Running it again is a no-op. A
// Verilog-origin body has non-blocking semantics and is never touched.
void lower_program_order(const std::shared_ptr<Lnast>& lnast, const std::vector<std::shared_ptr<Lnast>>* all_units);

}  // namespace upass
