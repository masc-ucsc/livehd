/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder, opcode AMO

`DecOK m s w` (Sail's decoder on `w` returns the image of `RV64_Arch_Model`'s decoder, state unchanged) for every word
whose opcode is AMO (0x2F). Sail tries three patterns: the AMOs (funct5 one of ten operations, funct3 a width of 1 to
16 bytes, then `amo_encoding_valid`: Zaamo, or Zacas for AMOCAS, and Zabha below 4 bytes, both off here), LR (funct5
0b00010, `rs2` 0) and SC (funct5 0b00011), each of 4 or 8 bytes and following Zalrsc. The theorem splits on funct3;
for the widths Sail's AMO pattern accepts (funct3 0 to 4) on funct5, on `rs2 = 0`, and on `misa.A`, until every
comparison of both decoders is decided, and evaluates both by `dec64_leaf` (`DecodeBase.lean`).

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
macro "dlxD" : tactic => `(tactic| dec64_leaf [*, cE_Zicfilp h, cE_M h, cE_Zmmul h, cE_Zicsr, cE_Zifencei,
  cE_Zaamo h, cE_Zalrsc h, cE_Zabha h, cE_Zacas h, virtual_memory_supported_eq h])

set_option hygiene false in
/-- The 8 values of funct3. -/
macro "f3casesD" : tactic => `(tactic| rcases bv3_cases (w.extractLsb 14 12) with hf | hf | hf | hf | hf | hf | hf | hf)

set_option hygiene false in
/-- The 32 values of funct5. -/
macro "f5casesD" : tactic => `(tactic| rcases bv5_cases (w.extractLsb 31 27) with
  h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 |
  h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5 | h5)

/-- AMOSWAP, AMOADD, AMOXOR, AMOAND, AMOOR, AMOMIN, AMOMAX, AMOMINU, AMOMAXU (word and doubleword) following
Zaamo; LR and SC (word and doubleword) following Zalrsc; else illegal (AMOCAS: Zacas is off; bytes and half-words:
Zabha is off). -/
theorem dec_AMO (h : DecRegs m s) (w : BitVec 32) (hop : w.extractLsb 6 0 = 0x2F#7) : DecOK m s w := by
  f3casesD
  all_goals first
    | (dlxD; done)
    | (f5casesD <;> first
        | (dlxD; done)
        | (rcases bv1_cases (RV64_Arch_Model._get_Misa_A m.csr.misa) with hA | hA <;> dlxD; done)
        | (by_cases hrs : w.extractLsb 24 20 = 0#5 <;>
            rcases bv1_cases (RV64_Arch_Model._get_Misa_A m.csr.misa) with hA | hA <;> dlxD))

end LIFTRV64Sail.Sail_Bridge.Dec
