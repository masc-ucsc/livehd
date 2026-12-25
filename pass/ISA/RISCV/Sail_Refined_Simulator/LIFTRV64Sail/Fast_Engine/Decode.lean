/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64, `Fast_Engine`: the decoder of the fast path

`fastDecode` reads an instruction word as machine words and gives a `DI`: one constructor per instruction the fast
path runs (RV64I without SYSTEM, the word forms, LD, LWU, SD, M and its word forms when M is on, and the plain
FENCE), with its register numbers and its immediate. Every other word gives `DI.slow`, and the step then goes
through `RV64_Arch_Model` (the slow path): A, C, CSR and system instructions, FENCE.TSO, FENCE.I, illegal words.

`fastDecode` follows the RV64 `RV64_Arch_Model.ext_decode` (`RV64_Arch_Model/Decode.lean`) test for test: the same tests on
the opcode and the funct fields, in machine words. M (and Zmmul, which follows it here) needs `misa.M` (the `mOn`
argument). The fields are in RV32's form (`LIFTRV32Sail/Fast_Engine/Decode.lean`): registers as `Reg`, immediates as
`UInt32` sign-extended to 32 bits (the step sign-extends them to 64), so code generated for RV32's fields takes
RV64's in the same form. The shift amount of SLLI, SRLI and SRAI is the 6-bit field; that of SLLIW, SRLIW and SRAIW
the 5-bit field.

Nothing is proved here yet; the `#guard`s below check a few words against `RV64_Arch_Model.ext_decode`'s cases.
-/
import LIFTRV64Sail.Fast_Engine.State

namespace LIFTRV64Sail.Fast_Engine

/-- An instruction of the fast path, decoded. Registers are `Reg`s (0..31, with the bound); immediates are
sign-extended to 32 bits; `sh` is a shift amount (0..63, or 0..31 for the word shifts). -/
inductive DI where
  | lui (rd : Reg) (imm : UInt32)
  | auipc (rd : Reg) (imm : UInt32)
  | jal (rd : Reg) (imm : UInt32)
  | jalr (rd rs1 : Reg) (imm : UInt32)
  | beq (rs1 rs2 : Reg) (imm : UInt32)
  | bne (rs1 rs2 : Reg) (imm : UInt32)
  | blt (rs1 rs2 : Reg) (imm : UInt32)
  | bge (rs1 rs2 : Reg) (imm : UInt32)
  | bltu (rs1 rs2 : Reg) (imm : UInt32)
  | bgeu (rs1 rs2 : Reg) (imm : UInt32)
  | lb (rd rs1 : Reg) (imm : UInt32)
  | lh (rd rs1 : Reg) (imm : UInt32)
  | lw (rd rs1 : Reg) (imm : UInt32)
  | ld (rd rs1 : Reg) (imm : UInt32)
  | lbu (rd rs1 : Reg) (imm : UInt32)
  | lhu (rd rs1 : Reg) (imm : UInt32)
  | lwu (rd rs1 : Reg) (imm : UInt32)
  | sb (rs1 rs2 : Reg) (imm : UInt32)
  | sh (rs1 rs2 : Reg) (imm : UInt32)
  | sw (rs1 rs2 : Reg) (imm : UInt32)
  | sd (rs1 rs2 : Reg) (imm : UInt32)
  | addi (rd rs1 : Reg) (imm : UInt32)
  | slti (rd rs1 : Reg) (imm : UInt32)
  | sltiu (rd rs1 : Reg) (imm : UInt32)
  | xori (rd rs1 : Reg) (imm : UInt32)
  | ori (rd rs1 : Reg) (imm : UInt32)
  | andi (rd rs1 : Reg) (imm : UInt32)
  | slli (rd rs1 : Reg) (sh : UInt32)
  | srli (rd rs1 : Reg) (sh : UInt32)
  | srai (rd rs1 : Reg) (sh : UInt32)
  | add (rd rs1 rs2 : Reg)
  | sub (rd rs1 rs2 : Reg)
  | sll (rd rs1 rs2 : Reg)
  | slt (rd rs1 rs2 : Reg)
  | sltu (rd rs1 rs2 : Reg)
  | xor (rd rs1 rs2 : Reg)
  | srl (rd rs1 rs2 : Reg)
  | sra (rd rs1 rs2 : Reg)
  | or (rd rs1 rs2 : Reg)
  | and (rd rs1 rs2 : Reg)
  | addiw (rd rs1 : Reg) (imm : UInt32)
  | slliw (rd rs1 : Reg) (sh : UInt32)
  | srliw (rd rs1 : Reg) (sh : UInt32)
  | sraiw (rd rs1 : Reg) (sh : UInt32)
  | addw (rd rs1 rs2 : Reg)
  | subw (rd rs1 rs2 : Reg)
  | sllw (rd rs1 rs2 : Reg)
  | srlw (rd rs1 rs2 : Reg)
  | sraw (rd rs1 rs2 : Reg)
  | mul (rd rs1 rs2 : Reg)
  | mulh (rd rs1 rs2 : Reg)
  | mulhsu (rd rs1 rs2 : Reg)
  | mulhu (rd rs1 rs2 : Reg)
  | div (rd rs1 rs2 : Reg)
  | divu (rd rs1 rs2 : Reg)
  | rem (rd rs1 rs2 : Reg)
  | remu (rd rs1 rs2 : Reg)
  | mulw (rd rs1 rs2 : Reg)
  | divw (rd rs1 rs2 : Reg)
  | divuw (rd rs1 rs2 : Reg)
  | remw (rd rs1 rs2 : Reg)
  | remuw (rd rs1 rs2 : Reg)
  | fence
  /-- anything else: the slow path -/
  | slow
  deriving Inhabited, Repr, BEq

/-! ## Fields and immediates (RV32's) -/

@[inline] def opOf (w : UInt32) : UInt32 := w &&& 0x7f
@[inline] def rdOf (w : UInt32) : UInt32 := (w >>> 7) &&& 31
@[inline] def f3Of (w : UInt32) : UInt32 := (w >>> 12) &&& 7
@[inline] def rs1Of (w : UInt32) : UInt32 := (w >>> 15) &&& 31
@[inline] def rs2Of (w : UInt32) : UInt32 := (w >>> 20) &&& 31
@[inline] def f7Of (w : UInt32) : UInt32 := w >>> 25
/-- Bits 31..26 (the funct6 of RV64's immediate shifts). -/
@[inline] def f6Of (w : UInt32) : UInt32 := w >>> 26
/-- The 6-bit shift amount of RV64's immediate shifts: bits 25..20. -/
@[inline] def sh6Of (w : UInt32) : UInt32 := (w >>> 20) &&& 63

/-- The register fields as register numbers, with their bound (a 5-bit field is below 32). -/
abbrev rdR (w : UInt32) : Reg := ⟨rdOf w, and31_lt _⟩
abbrev rs1R (w : UInt32) : Reg := ⟨rs1Of w, and31_lt _⟩
abbrev rs2R (w : UInt32) : Reg := ⟨rs2Of w, and31_lt _⟩

@[simp] theorem rdR_val (w : UInt32) : (rdR w).val = rdOf w := rfl
@[simp] theorem rs1R_val (w : UInt32) : (rs1R w).val = rs1Of w := rfl
@[simp] theorem rs2R_val (w : UInt32) : (rs2R w).val = rs2Of w := rfl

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

/-- The decoder of the fast path (the RV64 `RV64_Arch_Model.ext_decode`'s tests, in machine words). `mOn` is M's
`currentlyEnabled` (`misa.M`). -/
@[inline] def fastDecode (w : UInt32) (mOn : Bool) : DI :=
  let op := opOf w
  let rd := rdR w
  let f3 := f3Of w
  let rs1 := rs1R w
  let rs2 := rs2R w
  let f7 := f7Of w
  if op == 0x13 then
    if f3 == 0 then .addi rd rs1 (immI w)
    else if f3 == 2 then .slti rd rs1 (immI w)
    else if f3 == 3 then .sltiu rd rs1 (immI w)
    else if f3 == 4 then .xori rd rs1 (immI w)
    else if f3 == 6 then .ori rd rs1 (immI w)
    else if f3 == 7 then .andi rd rs1 (immI w)
    else if f3 == 1 then (if f6Of w == 0 then .slli rd rs1 (sh6Of w) else .slow)
    else if f6Of w == 0 then .srli rd rs1 (sh6Of w)
    else if f6Of w == 0x10 then .srai rd rs1 (sh6Of w)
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
    else if f3 == 3 then .ld rd rs1 (immI w)
    else if f3 == 4 then .lbu rd rs1 (immI w)
    else if f3 == 5 then .lhu rd rs1 (immI w)
    else if f3 == 6 then .lwu rd rs1 (immI w)
    else .slow
  else if op == 0x23 then
    if f3 == 0 then .sb rs1 rs2 (immS w)
    else if f3 == 1 then .sh rs1 rs2 (immS w)
    else if f3 == 2 then .sw rs1 rs2 (immS w)
    else if f3 == 3 then .sd rs1 rs2 (immS w)
    else .slow
  else if op == 0x63 then
    if f3 == 0 then .beq rs1 rs2 (immB w)
    else if f3 == 1 then .bne rs1 rs2 (immB w)
    else if f3 == 4 then .blt rs1 rs2 (immB w)
    else if f3 == 5 then .bge rs1 rs2 (immB w)
    else if f3 == 6 then .bltu rs1 rs2 (immB w)
    else if f3 == 7 then .bgeu rs1 rs2 (immB w)
    else .slow
  else if op == 0x1b then
    if f3 == 0 then .addiw rd rs1 (immI w)
    else if f3 == 1 then (if f7 == 0 then .slliw rd rs1 (rs2Of w) else .slow)
    else if f3 == 5 then
      if f7 == 0 then .srliw rd rs1 (rs2Of w)
      else if f7 == 0x20 then .sraiw rd rs1 (rs2Of w)
      else .slow
    else .slow
  else if op == 0x3b then
    if f7 == 0 then
      if f3 == 0 then .addw rd rs1 rs2
      else if f3 == 1 then .sllw rd rs1 rs2
      else if f3 == 5 then .srlw rd rs1 rs2
      else .slow
    else if f7 == 0x20 then
      if f3 == 0 then .subw rd rs1 rs2
      else if f3 == 5 then .sraw rd rs1 rs2
      else .slow
    else if f7 == 1 && mOn then
      if f3 == 0 then .mulw rd rs1 rs2
      else if f3 == 4 then .divw rd rs1 rs2
      else if f3 == 5 then .divuw rd rs1 rs2
      else if f3 == 6 then .remw rd rs1 rs2
      else if f3 == 7 then .remuw rd rs1 rs2
      else .slow
    else .slow
  else if op == 0x37 then .lui rd (w &&& 0xFFFFF000)
  else if op == 0x17 then .auipc rd (w &&& 0xFFFFF000)
  else if op == 0x6f then .jal rd (immJ w)
  else if op == 0x67 then (if f3 == 0 then .jalr rd rs1 (immI w) else .slow)
  else if op == 0x0f then (if w &&& 0xF00FFFFF == 0x0000000F then .fence else .slow)
  else .slow

/-! ## Checks on a few words (`RV64_Arch_Model.ext_decode`'s cases) -/

-- addi x1, x2, -1; slli x3, x4, 63; srai x3, x4, 33 (funct6 0b010000); slli with bit 26 set is illegal
#guard fastDecode 0xFFF10093 true == .addi ⟨1, by decide⟩ ⟨2, by decide⟩ 0xFFFFFFFF
#guard fastDecode 0x03F21193 true == .slli ⟨3, by decide⟩ ⟨4, by decide⟩ 63
#guard fastDecode 0x42125193 true == .srai ⟨3, by decide⟩ ⟨4, by decide⟩ 33
#guard fastDecode 0x04021193 true == .slow
-- ld x5, -8(x6); lwu x5, 4(x6); sd x7, 16(x8); load funct3 7 is illegal
#guard fastDecode 0xFF833283 true == .ld ⟨5, by decide⟩ ⟨6, by decide⟩ 0xFFFFFFF8
#guard fastDecode 0x00436283 true == .lwu ⟨5, by decide⟩ ⟨6, by decide⟩ 4
#guard fastDecode 0x00743823 true == .sd ⟨8, by decide⟩ ⟨7, by decide⟩ 16
#guard fastDecode 0x00037283 true == .slow
-- addiw x1, x1, 1; slliw x1, x1, 31; sraiw x1, x1, 3; slliw with bit 25 set is illegal
#guard fastDecode 0x0010809B true == .addiw ⟨1, by decide⟩ ⟨1, by decide⟩ 1
#guard fastDecode 0x01F0909B true == .slliw ⟨1, by decide⟩ ⟨1, by decide⟩ 31
#guard fastDecode 0x4030D09B true == .sraiw ⟨1, by decide⟩ ⟨1, by decide⟩ 3
#guard fastDecode 0x0200909B true == .slow
-- addw, subw, sraw; mulw and divuw with M on, illegal with M off; funct3 1 of M's word forms is illegal
#guard fastDecode 0x003100BB true == .addw ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x403100BB true == .subw ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x403150BB true == .sraw ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x023100BB true == .mulw ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x023150BB true == .divuw ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x023100BB false == .slow
#guard fastDecode 0x023110BB true == .slow
-- mulh with M on and off; fence; fence.tso, fence.i, ecall, an AMO and a compressed parcel take the slow path
#guard fastDecode 0x023110B3 true == .mulh ⟨1, by decide⟩ ⟨2, by decide⟩ ⟨3, by decide⟩
#guard fastDecode 0x023110B3 false == .slow
#guard fastDecode 0x0FF0000F true == .fence
#guard fastDecode 0x8330000F true == .slow
#guard fastDecode 0x0000100F true == .slow
#guard fastDecode 0x00000073 true == .slow
#guard fastDecode 0x0020B2AF true == .slow
#guard fastDecode 0x00004501 true == .slow

end LIFTRV64Sail.Fast_Engine
