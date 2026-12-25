/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder, opcodes OP-IMM, OP-IMM-32, OP and OP-32

`DecOK m s w` (Sail's decoder on `w` returns the image of `RV64_Arch_Model`'s decoder, state unchanged) for every word
whose opcode is OP-IMM (0x13), OP-IMM-32 (0x1B), OP (0x33) or OP-32 (0x3B). Each theorem splits on funct3, then on
the values of funct7 (or of bits 31..26, for the 6-bit shift amounts) the patterns compare, and on `misa.M` where
the M patterns ask, until every comparison of both decoders is decided, and evaluates both by `dec64_leaf`
(`DecodeBase.lean`).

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
macro "dlxB" : tactic => `(tactic| dec64_leaf [*, cE_Zicfilp h, cE_M h, cE_Zmmul h, cE_Zicsr, cE_Zifencei,
  cE_Zaamo h, cE_Zalrsc h, cE_Zabha h, cE_Zacas h, virtual_memory_supported_eq h])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesB" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- funct7 is 0, 0x20, 1, or another value. -/
theorem f7_cases (x : BitVec 7) : x = 0#7 ∨ x = 0x20#7 ∨ x = 1#7 ∨ (x ≠ 0#7 ∧ x ≠ 0x20#7 ∧ x ≠ 1#7) := by
  by_cases h0 : x = 0#7
  · exact Or.inl h0
  · by_cases h1 : x = 0x20#7
    · exact Or.inr (Or.inl h1)
    · by_cases h2 : x = 1#7
      · exact Or.inr (Or.inr (Or.inl h2))
      · exact Or.inr (Or.inr (Or.inr ⟨h0, h1, h2⟩))

set_option hygiene false in
/-- The values of funct7 the patterns compare, and `misa.M` where the M patterns ask. -/
macro "f7casesB" : tactic => `(tactic| (
  rcases f7_cases (w.extractLsb 31 25) with h7 | h7 | h7 | ⟨h7a, h7b, h7c⟩ <;>
  first
    | (dlxB; done)
    | (rcases bv1_cases (RV64_Arch_Model._get_Misa_M m.csr.misa) with hM | hM <;> dlxB)))

/-- ADDI, SLTI, SLTIU, XORI, ORI, ANDI; SLLI, SRLI, SRAI (6-bit shift amounts) when bits 31..26 allow, else
illegal. -/
theorem dec_OPIMM (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x13#7) : DecOK m s w := by
  f3casesB
  all_goals first
    | (dlxB; done)
    | (by_cases h26 : w.extractLsb 31 26 = 0#6
       · dlxB
       · by_cases h26' : w.extractLsb 31 26 = 0x10#6 <;> dlxB)

/-- ADDIW (funct3 0); SLLIW, SRLIW, SRAIW (5-bit shift amounts) when funct7 allows; else illegal. -/
theorem dec_OPIMM32 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x1B#7) : DecOK m s w := by
  f3casesB
  all_goals first
    | (dlxB; done)
    | (by_cases h7a : w.extractLsb 31 25 = 0#7
       · dlxB
       · by_cases h7b : w.extractLsb 31 25 = 0x20#7 <;> dlxB)

/-- The ten register operations by funct7 0 and 0x20; MUL, MULH, MULHSU, MULHU, DIV, DIVU, REM, REMU by funct7 1,
following `misa.M`; else illegal. -/
theorem dec_OP (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x33#7) : DecOK m s w := by
  f3casesB <;> f7casesB

/-- ADDW, SUBW, SLLW, SRLW, SRAW by funct7 0 and 0x20; MULW, DIVW, DIVUW, REMW, REMUW by funct7 1, following
`misa.M`; else illegal. -/
theorem dec_OP32 (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x3B#7) : DecOK m s w := by
  f3casesB <;> f7casesB

end LIFTRV64Sail.Sail_Bridge.Dec
