/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the decoder, opcodes without funct7 splits

`DecOK a s w` (Sail's decoder on `w` returns the image of `RV32_Arch_Model`'s decoder, state unchanged) for
every word whose opcode is LUI, AUIPC, JAL, JALR, BRANCH, LOAD, STORE, or one this configuration does not decode. Each theorem splits on the fields its opcode's patterns
compare, until every comparison of both decoders is decided, and evaluates both by `dec_leaf`
(`DecodeBase.lean`).
-/
import LIFTRV32Sail.Sail_Bridge.DecodeBase

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 40000000
set_option maxRecDepth 100000

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option hygiene false in
/-- One case, with every hypothesis in scope and the `Rel` facts the decoder reads. -/
macro "dlxA" : tactic => `(tactic| dec_leaf [*, h.cE_Zicfilp, h.cE_M, h.cE_Zmmul, h.cE_Zicsr, h.cE_Zifencei,
  h.virtual_memory_supported])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesA" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- LUI. -/
theorem dec_LUI (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x37#7) : DecOK a s w := by
  dlxA

/-- AUIPC. -/
theorem dec_AUIPC (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x17#7) : DecOK a s w := by
  dlxA

/-- JAL. -/
theorem dec_JAL (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x6F#7) : DecOK a s w := by
  dlxA

/-- JALR (funct3 0), else illegal. -/
theorem dec_JALR (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x67#7) : DecOK a s w := by
  f3casesA <;> dlxA

/-- The six branches; funct3 2 and 3 are illegal. -/
theorem dec_BRANCH (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x63#7) : DecOK a s w := by
  f3casesA <;> dlxA

/-- LB, LH, LW, LBU, LHU; the RV64 widths are illegal. -/
theorem dec_LOAD (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x03#7) : DecOK a s w := by
  f3casesA <;> dlxA

/-- SB, SH, SW; SD is RV64, illegal. -/
theorem dec_STORE (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x23#7) : DecOK a s w := by
  f3casesA <;> dlxA

/-- Opcode 0x07: illegal here (an extension that is off, or RV64). -/
theorem dec_x07 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x07#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x0B: illegal here (an extension that is off, or RV64). -/
theorem dec_x0B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x0B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x1B: illegal here (an extension that is off, or RV64). -/
theorem dec_x1B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x1B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x1F: illegal here (an extension that is off, or RV64). -/
theorem dec_x1F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x1F#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x27: illegal here (an extension that is off, or RV64). -/
theorem dec_x27 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x27#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x2B: illegal here (an extension that is off, or RV64). -/
theorem dec_x2B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x2B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x2F: illegal here (an extension that is off, or RV64). -/
theorem dec_x2F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x2F#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x3B: illegal here (an extension that is off, or RV64). -/
theorem dec_x3B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x3B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x3F: illegal here (an extension that is off, or RV64). -/
theorem dec_x3F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x3F#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x43: illegal here (an extension that is off, or RV64). -/
theorem dec_x43 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x43#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x47: illegal here (an extension that is off, or RV64). -/
theorem dec_x47 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x47#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x4B: illegal here (an extension that is off, or RV64). -/
theorem dec_x4B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x4B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x4F: illegal here (an extension that is off, or RV64). -/
theorem dec_x4F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x4F#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x53: illegal here (an extension that is off, or RV64). -/
theorem dec_x53 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x53#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x57: illegal here (an extension that is off, or RV64). -/
theorem dec_x57 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x57#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x5B: illegal here (an extension that is off, or RV64). -/
theorem dec_x5B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x5B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x5F: illegal here (an extension that is off, or RV64). -/
theorem dec_x5F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x5F#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x6B: illegal here (an extension that is off, or RV64). -/
theorem dec_x6B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x6B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x77: illegal here (an extension that is off, or RV64). -/
theorem dec_x77 (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x77#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x7B: illegal here (an extension that is off, or RV64). -/
theorem dec_x7B (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x7B#7) : DecOK a s w := by
  dlxA

/-- Opcode 0x7F: illegal here (an extension that is off, or RV64). -/
theorem dec_x7F (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x7F#7) : DecOK a s w := by
  dlxA

end LIFTRV32Sail.Sail_Bridge
