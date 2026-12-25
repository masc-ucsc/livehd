/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the decoder, opcodes MISC-MEM and SYSTEM

`DecOK a s w` (Sail's decoder on `w` returns the image of `RV32_Arch_Model`'s decoder, state unchanged) for
every word whose opcode is MISC-MEM (0x0F) or SYSTEM (0x73). Each theorem splits on the fields its opcode's patterns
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
macro "dlxC" : tactic => `(tactic| dec_leaf [*, h.cE_Zicfilp, h.cE_M, h.cE_Zmmul, h.cE_Zicsr, h.cE_Zifencei,
  h.virtual_memory_supported, ex19_0_iff, ex14_0_iff, word_iff'])

set_option hygiene false in
/-- A whole word: both decoders evaluate it. -/
macro "dlwC" : tactic => `(tactic| dec_leaf [h.cE_Zicfilp, h.cE_M, h.cE_Zmmul, h.cE_Zicsr, h.cE_Zifencei,
  h.virtual_memory_supported])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesC" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- FENCE, FENCE.TSO, FENCE_RESERVED (funct3 0); FENCEI_RESERVED, FENCE.I (funct3 1); else illegal. -/
theorem dec_MISCMEM (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x0F#7) : DecOK a s w := by
  by_cases hw : w = 0x8330000F#32
  · subst hw; dlwC
  f3casesC
  all_goals first
    | (dlxC; done)
    | (by_cases hi : w.extractLsb 31 20 = 0#12 <;> by_cases hrs : w.extractLsb 19 15 = 0#5 <;>
         by_cases hrd : w.extractLsb 11 7 = 0#5 <;> by_cases hfm0 : w.extractLsb 31 28 = 0#4 <;>
         by_cases hfm8 : w.extractLsb 31 28 = 8#4 <;> dlxC)

/-- ECALL, MRET, SRET, EBREAK, WFI (whole words); the CSR instructions (funct3 1, 2, 3, 5, 6, 7); else illegal (SFENCE.VMA too: no virtual memory). -/
theorem dec_SYSTEM (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x73#7) : DecOK a s w := by
  by_cases h1 : w = 0x00000073#32
  · subst h1; dlwC
  by_cases h2 : w = 0x30200073#32
  · subst h2; dlwC
  by_cases h3 : w = 0x10200073#32
  · subst h3; dlwC
  by_cases h4 : w = 0x00100073#32
  · subst h4; dlwC
  by_cases h5 : w = 0x10500073#32
  · subst h5; dlwC
  f3casesC
  all_goals first
    | (dlxC; done)
    | (by_cases hsf : w.extractLsb 31 25 = 9#7 <;> by_cases hrd : w.extractLsb 11 7 = 0#5 <;> dlxC)

end LIFTRV32Sail.Sail_Bridge
