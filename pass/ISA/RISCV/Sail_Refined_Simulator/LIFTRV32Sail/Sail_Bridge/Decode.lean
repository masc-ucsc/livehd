/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the decoder lemma

For every 32-bit word whose low two bits are 0b11, Sail's decoder (`ext_decode`, which is
`encdec_backwards`) returns the image of `RV32_Arch_Model`'s (`RV32_Arch_Model.ext_decode`) and keeps the state. The
state matters only through `Rel`: Sail's decoder reads `misa` (for M), the privilege and the
Zicfilp registers (`currentlyEnabled`), and `RV32_Arch_Model`'s reads `misa.M`.

The proof splits on the 32 opcodes and applies the opcode's theorem (`DecodeA`, `DecodeB`,
`DecodeC`). `lift_lockstep decode` compared the two decoders on 1,448,577 words; this is the
theorem for all 2^30 words with low bits 0b11.
-/
import LIFTRV32Sail.Sail_Bridge.DecodeA
import LIFTRV32Sail.Sail_Bridge.DecodeB
import LIFTRV32Sail.Sail_Bridge.DecodeC

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- Sail's `encdec_backwards` on every 32-bit instruction word is `RV32_Arch_Model`'s decoder. -/
theorem encdec_backwards_eq (h : Rel a s) (w : BitVec 32) (h11 : w.extractLsb 1 0 = 0b11#2) : DecOK a s w := by
  have hop : (w.extractLsb 6 0).extractLsb 1 0 = 3#2 := by
    rw [← h11]; bv_fields
  rcases op_cases (w.extractLsb 6 0) hop with
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop |
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop
  · exact dec_LOAD h w hop
  · exact dec_x07 h w hop
  · exact dec_x0B h w hop
  · exact dec_MISCMEM h w hop
  · exact dec_OPIMM h w hop
  · exact dec_AUIPC h w hop
  · exact dec_x1B h w hop
  · exact dec_x1F h w hop
  · exact dec_STORE h w hop
  · exact dec_x27 h w hop
  · exact dec_x2B h w hop
  · exact dec_x2F h w hop
  · exact dec_OP h w hop
  · exact dec_LUI h w hop
  · exact dec_x3B h w hop
  · exact dec_x3F h w hop
  · exact dec_x43 h w hop
  · exact dec_x47 h w hop
  · exact dec_x4B h w hop
  · exact dec_x4F h w hop
  · exact dec_x53 h w hop
  · exact dec_x57 h w hop
  · exact dec_x5B h w hop
  · exact dec_x5F h w hop
  · exact dec_BRANCH h w hop
  · exact dec_JALR h w hop
  · exact dec_x6B h w hop
  · exact dec_JAL h w hop
  · exact dec_SYSTEM h w hop
  · exact dec_x77 h w hop
  · exact dec_x7B h w hop
  · exact dec_x7F h w hop

/-- **The decoder lemma.** Under `Rel`, Sail's `ext_decode` on a 32-bit instruction word returns
the image of `RV32_Arch_Model.ext_decode` and keeps the state. -/
theorem ext_decode_eq (h : Rel a s) (w : BitVec 32) (h11 : w.extractLsb 1 0 = 0b11#2) :
    LeanRV32IMC.Functions.ext_decode w s = EStateM.Result.ok (Instr.toSail (RV32_Arch_Model.ext_decode a w)) s :=
  encdec_backwards_eq h w h11

end LIFTRV32Sail.Sail_Bridge
