/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Fast_Engine`: the decoder of the fast path

`fastDecode` reads an instruction word as machine words and gives a `DI`: one constructor per
instruction the fast path runs (RV32I without SYSTEM, M, and the plain FENCE), with its register
numbers and its immediate already sign-extended. Every other word gives `DI.slow`, and the step
then goes through `Arch_Model` (the slow path). The `match` that dispatches on a `DI` compiles to a jump
table.

`fastDecode` follows `Arch_Model.ext_decode` (`Arch_Model/Decode.lean`): the same tests on the opcode and the
funct fields, in machine words. M needs `misa.M` (the `mOn` argument), as in `Arch_Model`. The proofs
(`Fast_Arch_Proof/ArchFast.lean`) show that each `DI` it gives is the instruction `Arch_Model.ext_decode` gives.
-/

namespace LIFTRVSail.Fast_Engine

/-- An instruction of the fast path, decoded. Registers are 0..31; immediates are sign-extended to
32 bits; for the immediate shifts, `sh` is the shift amount (0..31). -/
inductive DI where
  | lui (rd imm : UInt32)
  | auipc (rd imm : UInt32)
  | jal (rd imm : UInt32)
  | jalr (rd rs1 imm : UInt32)
  | beq (rs1 rs2 imm : UInt32)
  | bne (rs1 rs2 imm : UInt32)
  | blt (rs1 rs2 imm : UInt32)
  | bge (rs1 rs2 imm : UInt32)
  | bltu (rs1 rs2 imm : UInt32)
  | bgeu (rs1 rs2 imm : UInt32)
  | lb (rd rs1 imm : UInt32)
  | lh (rd rs1 imm : UInt32)
  | lw (rd rs1 imm : UInt32)
  | lbu (rd rs1 imm : UInt32)
  | lhu (rd rs1 imm : UInt32)
  | sb (rs1 rs2 imm : UInt32)
  | sh (rs1 rs2 imm : UInt32)
  | sw (rs1 rs2 imm : UInt32)
  | addi (rd rs1 imm : UInt32)
  | slti (rd rs1 imm : UInt32)
  | sltiu (rd rs1 imm : UInt32)
  | xori (rd rs1 imm : UInt32)
  | ori (rd rs1 imm : UInt32)
  | andi (rd rs1 imm : UInt32)
  | slli (rd rs1 sh : UInt32)
  | srli (rd rs1 sh : UInt32)
  | srai (rd rs1 sh : UInt32)
  | add (rd rs1 rs2 : UInt32)
  | sub (rd rs1 rs2 : UInt32)
  | sll (rd rs1 rs2 : UInt32)
  | slt (rd rs1 rs2 : UInt32)
  | sltu (rd rs1 rs2 : UInt32)
  | xor (rd rs1 rs2 : UInt32)
  | srl (rd rs1 rs2 : UInt32)
  | sra (rd rs1 rs2 : UInt32)
  | or (rd rs1 rs2 : UInt32)
  | and (rd rs1 rs2 : UInt32)
  | mul (rd rs1 rs2 : UInt32)
  | mulh (rd rs1 rs2 : UInt32)
  | mulhsu (rd rs1 rs2 : UInt32)
  | mulhu (rd rs1 rs2 : UInt32)
  | div (rd rs1 rs2 : UInt32)
  | divu (rd rs1 rs2 : UInt32)
  | rem (rd rs1 rs2 : UInt32)
  | remu (rd rs1 rs2 : UInt32)
  | fence
  /-- anything else: the slow path -/
  | slow
  deriving Inhabited, Repr

/-! ## Fields and immediates -/

@[inline] def opOf (w : UInt32) : UInt32 := w &&& 0x7f
@[inline] def rdOf (w : UInt32) : UInt32 := (w >>> 7) &&& 31
@[inline] def f3Of (w : UInt32) : UInt32 := (w >>> 12) &&& 7
@[inline] def rs1Of (w : UInt32) : UInt32 := (w >>> 15) &&& 31
@[inline] def rs2Of (w : UInt32) : UInt32 := (w >>> 20) &&& 31
@[inline] def f7Of (w : UInt32) : UInt32 := w >>> 25

/-- Bits 31..20, sign-extended (I format). -/
@[inline] def immI (w : UInt32) : UInt32 := (w.toInt32 >>> 20).toUInt32
/-- Bits 31..25 and 11..7, sign-extended (S format). -/
@[inline] def immS (w : UInt32) : UInt32 :=
  let hi : UInt32 := (w.toInt32 >>> 20).toUInt32
  (hi &&& (0xFFFFFFE0 : UInt32)) ||| ((w >>> 7) &&& (0x1F : UInt32))
/-- The B-format offset: bits 31, 7, 30..25, 11..8, then 0, sign-extended. -/
@[inline] def immB (w : UInt32) : UInt32 :=
  let hi : UInt32 := (w.toInt32 >>> 19).toUInt32
  (hi &&& (0xFFFFF000 : UInt32)) ||| ((w <<< 4) &&& (0x800 : UInt32)) ||| ((w >>> 20) &&& (0x7E0 : UInt32)) |||
    ((w >>> 7) &&& (0x1E : UInt32))
/-- The J-format offset: bits 31, 19..12, 20, 30..21, then 0, sign-extended. -/
@[inline] def immJ (w : UInt32) : UInt32 :=
  let hi : UInt32 := (w.toInt32 >>> 11).toUInt32
  (hi &&& (0xFFF00000 : UInt32)) ||| (w &&& (0xFF000 : UInt32)) ||| ((w >>> 9) &&& (0x800 : UInt32)) |||
    ((w >>> 20) &&& (0x7FE : UInt32))

/-- The decoder of the fast path (`Arch_Model.ext_decode`'s tests, in machine words). `mOn` is `misa.M`. -/
@[inline] def fastDecode (w : UInt32) (mOn : Bool) : DI :=
  let op := opOf w
  let rd := rdOf w
  let f3 := f3Of w
  let rs1 := rs1Of w
  let rs2 := rs2Of w
  let f7 := f7Of w
  if op == 0x13 then
    if f3 == 0 then .addi rd rs1 (immI w)
    else if f3 == 2 then .slti rd rs1 (immI w)
    else if f3 == 3 then .sltiu rd rs1 (immI w)
    else if f3 == 4 then .xori rd rs1 (immI w)
    else if f3 == 6 then .ori rd rs1 (immI w)
    else if f3 == 7 then .andi rd rs1 (immI w)
    else if f3 == 1 then (if f7 == 0 then .slli rd rs1 rs2 else .slow)
    else if f7 == 0 then .srli rd rs1 rs2
    else if f7 == 0x20 then .srai rd rs1 rs2
    else .slow
  else if op == 0x33 then
    if f7 == 0 then
      if f3 == 0 then .add rd rs1 rs2
      else if f3 == 1 then .sll rd rs1 rs2
      else if f3 == 2 then .slt rd rs1 rs2
      else if f3 == 3 then .sltu rd rs1 rs2
      else if f3 == 4 then .xor rd rs1 rs2
      else if f3 == 5 then .srl rd rs1 rs2
      else if f3 == 6 then .or rd rs1 rs2
      else .and rd rs1 rs2
    else if f7 == 0x20 then
      if f3 == 0 then .sub rd rs1 rs2
      else if f3 == 5 then .sra rd rs1 rs2
      else .slow
    else if f7 == 1 && mOn then
      if f3 == 0 then .mul rd rs1 rs2
      else if f3 == 1 then .mulh rd rs1 rs2
      else if f3 == 2 then .mulhsu rd rs1 rs2
      else if f3 == 3 then .mulhu rd rs1 rs2
      else if f3 == 4 then .div rd rs1 rs2
      else if f3 == 5 then .divu rd rs1 rs2
      else if f3 == 6 then .rem rd rs1 rs2
      else .remu rd rs1 rs2
    else .slow
  else if op == 0x03 then
    if f3 == 0 then .lb rd rs1 (immI w)
    else if f3 == 1 then .lh rd rs1 (immI w)
    else if f3 == 2 then .lw rd rs1 (immI w)
    else if f3 == 4 then .lbu rd rs1 (immI w)
    else if f3 == 5 then .lhu rd rs1 (immI w)
    else .slow
  else if op == 0x23 then
    if f3 == 0 then .sb rs1 rs2 (immS w)
    else if f3 == 1 then .sh rs1 rs2 (immS w)
    else if f3 == 2 then .sw rs1 rs2 (immS w)
    else .slow
  else if op == 0x63 then
    if f3 == 0 then .beq rs1 rs2 (immB w)
    else if f3 == 1 then .bne rs1 rs2 (immB w)
    else if f3 == 4 then .blt rs1 rs2 (immB w)
    else if f3 == 5 then .bge rs1 rs2 (immB w)
    else if f3 == 6 then .bltu rs1 rs2 (immB w)
    else if f3 == 7 then .bgeu rs1 rs2 (immB w)
    else .slow
  else if op == 0x37 then .lui rd (w &&& 0xFFFFF000)
  else if op == 0x17 then .auipc rd (w &&& 0xFFFFF000)
  else if op == 0x6f then .jal rd (immJ w)
  else if op == 0x67 then (if f3 == 0 then .jalr rd rs1 (immI w) else .slow)
  else if op == 0x0f then (if w &&& 0xF00FFFFF == 0x0000000F then .fence else .slow)
  else .slow

end LIFTRVSail.Fast_Engine
