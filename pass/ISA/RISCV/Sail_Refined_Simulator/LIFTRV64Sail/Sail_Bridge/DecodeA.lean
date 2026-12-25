/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder, opcodes without funct7 splits

`DecOK m s w` (Sail's decoder on `w` returns the image of `RV64_Arch_Model`'s decoder, state unchanged) for every word
whose opcode is LUI, AUIPC, JAL, JALR, BRANCH, LOAD, STORE, or one this configuration does not decode. Each theorem
splits on the fields its opcode's patterns compare, until every comparison of both decoders is decided, and evaluates
both by `dec64_leaf` (`DecodeBase.lean`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.DecodeBase

set_option linter.unusedSimpArgs false
set_option maxHeartbeats 40000000
set_option maxRecDepth 100000

namespace LIFTRV64Sail.Sail_Bridge.Dec

open PreSail LeanRV64IMAC.Functions

variable {m : RV64_Arch_Model.Machine} {s : St}

set_option hygiene false in
/-- One case, with every hypothesis in scope and the `DecRegs` facts the decoder reads. -/
macro "dlxA" : tactic => `(tactic| dec64_leaf [*, cE_Zicfilp h, cE_M h, cE_Zmmul h, cE_Zicsr, cE_Zifencei,
  cE_Zaamo h, cE_Zalrsc h, cE_Zabha h, cE_Zacas h, virtual_memory_supported_eq h])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesA" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- LUI. -/
theorem dec_LUI (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x37#7) : DecOK m s w := by
  dlxA

/-- AUIPC. -/
theorem dec_AUIPC (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x17#7) : DecOK m s w := by
  dlxA

/-- JAL. -/
theorem dec_JAL (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x6F#7) : DecOK m s w := by
  dlxA

/-- JALR (funct3 0), else illegal. -/
theorem dec_JALR (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x67#7) : DecOK m s w := by
  f3casesA <;> dlxA

/-- The six branches; funct3 2 and 3 are illegal. -/
theorem dec_BRANCH (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x63#7) : DecOK m s w := by
  f3casesA <;> dlxA

/-- LB, LH, LW, LD, LBU, LHU, LWU; funct3 7 (an unsigned 8-byte load) is illegal. -/
theorem dec_LOAD (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x03#7) : DecOK m s w := by
  f3casesA <;> dlxA

/-- SB, SH, SW, SD; funct3 4 to 7 are illegal. -/
theorem dec_STORE (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x23#7) : DecOK m s w := by
  f3casesA <;> dlxA

/-- Opcode 0x07: illegal here (an extension that is off). -/
theorem dec_x07 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x07#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x0B: illegal here (an extension that is off). -/
theorem dec_x0B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x0B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x1F: illegal here (an extension that is off). -/
theorem dec_x1F (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x1F#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x27: illegal here (an extension that is off). -/
theorem dec_x27 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x27#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x2B: illegal here (an extension that is off). -/
theorem dec_x2B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x2B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x3F: illegal here (an extension that is off). -/
theorem dec_x3F (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x3F#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x43: illegal here (an extension that is off). -/
theorem dec_x43 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x43#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x47: illegal here (an extension that is off). -/
theorem dec_x47 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x47#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x4B: illegal here (an extension that is off). -/
theorem dec_x4B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x4B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x4F: illegal here (an extension that is off). -/
theorem dec_x4F (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x4F#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x53: illegal here (an extension that is off). -/
theorem dec_x53 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x53#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x57: illegal here (an extension that is off). -/
theorem dec_x57 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x57#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x5B: illegal here (an extension that is off). -/
theorem dec_x5B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x5B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x5F: illegal here (an extension that is off). -/
theorem dec_x5F (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x5F#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x6B: illegal here (an extension that is off). -/
theorem dec_x6B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x6B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x77: illegal here (an extension that is off). -/
theorem dec_x77 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x77#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x7B: illegal here (an extension that is off). -/
theorem dec_x7B (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x7B#7) : DecOK m s w := by
  dlxA

/-- Opcode 0x7F: illegal here (an extension that is off). -/
theorem dec_x7F (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x7F#7) : DecOK m s w := by
  dlxA

end LIFTRV64Sail.Sail_Bridge.Dec
