/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, the bridge: the decoder theorem

For every 32-bit word whose low two bits are 0b11, Sail's decoder (`ext_decode`, which is `encdec_backwards`) returns
the image of `RV64_Arch_Model`'s (`RV64_Arch_Model.ext_decode`) and keeps the state. The state matters only through `DecRegs`
(`DecodeBase.lean`): Sail's decoder reads `misa` (for M, A and S) and Zicfilp's `currentlyEnabled`; `RV64_Arch_Model`'s
reads `misa`.

The proof splits on the 32 opcodes and applies the opcode's theorem (`DecodeA`, `DecodeB`, `DecodeC`, `DecodeD`).
`lift_decode64` (`Sail_Oracle/Decode.lean`, `tests/rv64_decode_test.sh`) compares the two decoders on 2.9 million
decodes; this is the theorem for all 2^30 words with low bits 0b11. The compressed decoder is `DecodeCmp.lean`'s.

To add a pattern (an instruction Sail's model gains): extend `RV64_Arch_Model.ext_decode` and `Instr.toSail`, then the
opcode's theorem; it splits on the fields its patterns compare (funct3, funct7, funct5, a register field) and
`dec64_leaf` evaluates both decoders on each case. A new `currentlyEnabled` the patterns ask goes into
`DecodeBase.lean` (proved from `DecRegs`) and into the opcode's leaf tactic.

Built by lake only: it imports the Sail model.
-/
import LIFTRV64Sail.Sail_Bridge.DecodeA
import LIFTRV64Sail.Sail_Bridge.DecodeB
import LIFTRV64Sail.Sail_Bridge.DecodeC
import LIFTRV64Sail.Sail_Bridge.DecodeD

namespace LIFTRV64Sail.Sail_Bridge

open PreSail LeanRV64IMAC.Functions

variable {m : RV64_Arch_Model.Machine} {s : St}

/-- Sail's `encdec_backwards` on every 32-bit instruction word is `RV64_Arch_Model`'s decoder. -/
theorem encdec_backwards_eq (h : DecRegs m s) (w : BitVec 32) (h11 : w.extractLsb 1 0 = 0b11#2) : DecOK m s w := by
  have hop : (w.extractLsb 6 0).extractLsb 1 0 = 3#2 := by
    rw [← h11]; bv_fields64
  rcases Dec.op_cases (w.extractLsb 6 0) hop with
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop |
    hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop | hop
  · exact Dec.dec_LOAD h w hop
  · exact Dec.dec_x07 h w hop
  · exact Dec.dec_x0B h w hop
  · exact Dec.dec_MISCMEM h w hop
  · exact Dec.dec_OPIMM h w hop
  · exact Dec.dec_AUIPC h w hop
  · exact Dec.dec_OPIMM32 h w hop
  · exact Dec.dec_x1F h w hop
  · exact Dec.dec_STORE h w hop
  · exact Dec.dec_x27 h w hop
  · exact Dec.dec_x2B h w hop
  · exact Dec.dec_AMO h w hop
  · exact Dec.dec_OP h w hop
  · exact Dec.dec_LUI h w hop
  · exact Dec.dec_OP32 h w hop
  · exact Dec.dec_x3F h w hop
  · exact Dec.dec_x43 h w hop
  · exact Dec.dec_x47 h w hop
  · exact Dec.dec_x4B h w hop
  · exact Dec.dec_x4F h w hop
  · exact Dec.dec_x53 h w hop
  · exact Dec.dec_x57 h w hop
  · exact Dec.dec_x5B h w hop
  · exact Dec.dec_x5F h w hop
  · exact Dec.dec_BRANCH h w hop
  · exact Dec.dec_JALR h w hop
  · exact Dec.dec_x6B h w hop
  · exact Dec.dec_JAL h w hop
  · exact Dec.dec_SYSTEM h w hop
  · exact Dec.dec_x77 h w hop
  · exact Dec.dec_x7B h w hop
  · exact Dec.dec_x7F h w hop

/-- **The decoder theorem.** Under `DecRegs`, Sail's `ext_decode` on a 32-bit instruction word returns the image of
`RV64_Arch_Model.ext_decode` and keeps the state. -/
theorem ext_decode_eq (h : DecRegs m s) (w : BitVec 32) (h11 : w.extractLsb 1 0 = 0b11#2) :
    LeanRV64IMAC.Functions.ext_decode w s = EStateM.Result.ok (Instr.toSail (RV64_Arch_Model.ext_decode m w)) s :=
  encdec_backwards_eq h w h11

end LIFTRV64Sail.Sail_Bridge
