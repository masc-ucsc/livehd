/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder, opcodes MISC-MEM and SYSTEM

`DecOK m s w` (Sail's decoder on `w` returns the image of `RV64_Arch_Model`'s decoder, state unchanged) for every word
whose opcode is MISC-MEM (0x0F) or SYSTEM (0x73). Sail compares whole words here (FENCE.TSO, ECALL, MRET, SRET,
EBREAK, WFI, FENCE.I) and fields that span several of `RV64_Arch_Model`'s (bits 19..0 of FENCE, 14..0 of SFENCE.VMA). Each
proof decides the whole words first, then splits on funct3 and the fields the remaining patterns compare, and
evaluates both decoders by `dec64_leaf` (`DecodeBase.lean`).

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
/-- One case, with every hypothesis in scope, the `DecRegs` facts the decoder reads, and the splits of fields that
span several of `RV64_Arch_Model`'s. -/
macro "dlxC" : tactic => `(tactic| dec64_leaf [*, cE_Zicfilp h, cE_M h, cE_Zmmul h, cE_Zicsr, cE_Zifencei,
  cE_Zaamo h, cE_Zalrsc h, cE_Zabha h, cE_Zacas h, virtual_memory_supported_eq h, ex19_0_iff, ex14_0_iff, word_iff'])

set_option hygiene false in
/-- A whole word: both decoders evaluate it. -/
macro "dlwC" : tactic => `(tactic| dec64_leaf [cE_Zicfilp h, cE_M h, cE_Zmmul h, cE_Zicsr, cE_Zifencei,
  cE_Zaamo h, cE_Zalrsc h, cE_Zabha h, cE_Zacas h, virtual_memory_supported_eq h])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesC" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- FENCE, FENCE.TSO, FENCE_RESERVED (funct3 0); FENCEI_RESERVED, FENCE.I (funct3 1); else illegal. -/
theorem dec_MISCMEM (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x0F#7) : DecOK m s w := by
  by_cases hw : w = 0x8330000F#32
  · subst hw; dlwC
  f3casesC
  all_goals first
    | (dlxC; done)
    | (by_cases hi : w.extractLsb 31 20 = 0#12 <;> by_cases hrs : w.extractLsb 19 15 = 0#5 <;>
         by_cases hrd : w.extractLsb 11 7 = 0#5 <;> by_cases hfm0 : w.extractLsb 31 28 = 0#4 <;>
         by_cases hfm8 : w.extractLsb 31 28 = 8#4 <;> dlxC)

/-- ECALL, MRET, SRET, EBREAK, WFI (whole words); SFENCE.VMA (funct7 9, funct3 0, rd 0) when virtual memory is
supported (`misa.S`); the CSR instructions (funct3 1, 2, 3, 5, 6, 7); else illegal. -/
theorem dec_SYSTEM (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x73#7) : DecOK m s w := by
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
    | (by_cases hsf : w.extractLsb 31 25 = 9#7 <;> by_cases hrd : w.extractLsb 11 7 = 0#5 <;>
         cases hvm : RV64_Arch_Model.virtual_memory_supported m <;> dlxC)

end LIFTRV64Sail.Sail_Bridge.Dec
