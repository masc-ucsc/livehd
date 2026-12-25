/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the decoder, opcodes OP-IMM and OP

`DecOK a s w` (Sail's decoder on `w` returns the image of `RV32_Arch_Model`'s decoder, state unchanged) for
every word whose opcode is OP-IMM (0x13) or OP (0x33). Each theorem splits on the fields its opcode's patterns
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
macro "dlxB" : tactic => `(tactic| dec_leaf [*, h.cE_Zicfilp, h.cE_M, h.cE_Zmmul, h.cE_Zicsr, h.cE_Zifencei,
  h.virtual_memory_supported])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesB" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

/-- ADDI, SLTI, SLTIU, XORI, ORI, ANDI; SLLI, SRLI, SRAI when bits 31..26 and shamt[5] allow (else illegal). -/
theorem dec_OPIMM (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x13#7) : DecOK a s w := by
  f3casesB
  all_goals first
    | (dlxB; done)
    | (by_cases h26 : w.extractLsb 31 26 = 0#6
       · cases hb : w[25] <;> dlxB
       · by_cases h26' : w.extractLsb 31 26 = 0x10#6 <;> cases hb : w[25] <;> dlxB)

/-- The ten register operations by funct7 0 and 0x20; MUL, DIV, REM by funct7 1, following misa.M; else illegal. -/
theorem dec_OP (h : Rel a s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x33#7) : DecOK a s w := by
  f3casesB
  all_goals
    by_cases h7a : w.extractLsb 31 25 = 0#7
    · dlxB
    · by_cases h7b : w.extractLsb 31 25 = 0x20#7
      · dlxB
      · by_cases h7c : w.extractLsb 31 25 = 1#7
        · by_cases hM : RV32_Arch_Model._get_Misa_M a.csr.misa = 1#1 <;> dlxB
        · dlxB

end LIFTRV32Sail.Sail_Bridge
