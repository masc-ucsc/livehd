/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the hand-written arms (`Fast_Engine`'s) as an instruction code

RV32's `Instruction_Code/Hand_Arms.lean` at RV64. `handExec` is `Fast_Engine.stepF`'s arms on a decoded instruction
(`Fast_Engine.DI`), in continuation style: the same code, with each end of a step handed to the dispatch's
continuation: `stepF`'s `r v rd` (`fin (pc + 4) (rset x rd v)`) is `nextWrite rd v`, a taken branch or a jump
`go t` is `jump t`, JAL's and JALR's `fin t (rset x rd nx)` is `jumpWrite t rd nx`, a store's `fin nx x pages'` is
`store pages' pa` with `pa` the store's physical address (its translation for a write, `xlW`), the slow path is
`slow`, and the arm `.slow` (a word the decoder does not know, or no cache entry) is `miss`. With `Fast_Engine`'s
own ends of a step as the continuations it is `Fast_Engine.stepF`'s match, by `rfl`
(`Instruction_Code/Hand_Arms_Sound.lean`: `stepOf_hand`).
-/
import LIFTRV64Sail.Fast_Engine.Step

namespace LIFTRV64Sail.Instruction_Code

open LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine

/-- `Fast_Engine.stepF`'s arms on the decoded instruction `d` at `pc`, in continuation style (see the module's
header). -/
@[inline] def handExec {β : Type} (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow : Unit → β)
    (miss : Unit → β) : β :=
    let h := k.hot
    let nx := pc + 4
    let go (t : UInt64) : β := if jumpOK h t then jump t else slow ()
    match d with
    | .lui rd imm => nextWrite rd (sx imm)
    | .auipc rd imm => nextWrite rd (pc + sx imm)
    | .jal rd imm =>
      let t := pc + sx imm
      if jumpOK h t then jumpWrite t rd nx else slow ()
    | .jalr rd rs1 imm =>
      let t := (rget x rs1 + sx imm) &&& 0xFFFFFFFFFFFFFFFE
      if jumpOK h t then jumpWrite t rd nx else slow ()
    | .beq a b imm => if rget x a == rget x b then go (pc + sx imm) else next ()
    | .bne a b imm => if rget x a != rget x b then go (pc + sx imm) else next ()
    | .blt a b imm => if slt64 (rget x a) (rget x b) then go (pc + sx imm) else next ()
    | .bge a b imm => if slt64 (rget x a) (rget x b) then next () else go (pc + sx imm)
    | .bltu a b imm => if rget x a < rget x b then go (pc + sx imm) else next ()
    | .bgeu a b imm => if rget x a < rget x b then next () else go (pc + sx imm)
    | .lb rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 0 then nextWrite rd (sext8 (rd8 pages pa.toUInt32)) else slow ()
    | .lh rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 1 then nextWrite rd (sext16 (rd16 pages pa.toUInt32)) else slow ()
    | .lw rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 3 then nextWrite rd (sx (rd32 pages pa.toUInt32)) else slow ()
    | .ld rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 7 then nextWrite rd (rd64 pages pa.toUInt32) else slow ()
    | .lbu rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 0 then nextWrite rd (rd8 pages pa.toUInt32).toUInt64 else slow ()
    | .lhu rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 1 then nextWrite rd (rd16 pages pa.toUInt32).toUInt64 else slow ()
    | .lwu rd a imm =>
      let pa := xlR h pages (rget x a + sx imm)
      if ramOK h pa 3 then nextWrite rd (rd32 pages pa.toUInt32).toUInt64 else slow ()
    | .sb a b imm =>
      let pa := xlW h pages (rget x a + sx imm)
      if ramOK h pa 0 then store (wr8 pages pa.toUInt32 (rget x b).toUInt8) pa else slow ()
    | .sh a b imm =>
      let pa := xlW h pages (rget x a + sx imm)
      if ramOK h pa 1 then store (wr16 pages pa.toUInt32 (rget x b).toUInt32) pa else slow ()
    | .sw a b imm =>
      let pa := xlW h pages (rget x a + sx imm)
      if ramOK h pa 3 then store (wr32 pages pa.toUInt32 (rget x b).toUInt32) pa else slow ()
    | .sd a b imm =>
      let pa := xlW h pages (rget x a + sx imm)
      if ramOK h pa 7 then store (wr64 pages pa.toUInt32 (rget x b)) pa else slow ()
    | .addi rd a imm => nextWrite rd (rget x a + sx imm)
    | .slti rd a imm => nextWrite rd (if slt64 (rget x a) (sx imm) then 1 else 0)
    | .sltiu rd a imm => nextWrite rd (if rget x a < sx imm then 1 else 0)
    | .xori rd a imm => nextWrite rd (rget x a ^^^ sx imm)
    | .ori rd a imm => nextWrite rd (rget x a ||| sx imm)
    | .andi rd a imm => nextWrite rd (rget x a &&& sx imm)
    | .slli rd a sh => nextWrite rd (rget x a <<< sh.toUInt64)
    | .srli rd a sh => nextWrite rd (rget x a >>> sh.toUInt64)
    | .srai rd a sh => nextWrite rd (sra64 (rget x a) sh.toUInt64)
    | .add rd a b => nextWrite rd (rget x a + rget x b)
    | .sub rd a b => nextWrite rd (rget x a - rget x b)
    | .sll rd a b => nextWrite rd (rget x a <<< rget x b)
    | .slt rd a b => nextWrite rd (if slt64 (rget x a) (rget x b) then 1 else 0)
    | .sltu rd a b => nextWrite rd (if rget x a < rget x b then 1 else 0)
    | .xor rd a b => nextWrite rd (rget x a ^^^ rget x b)
    | .srl rd a b => nextWrite rd (rget x a >>> rget x b)
    | .sra rd a b => nextWrite rd (sra64 (rget x a) (rget x b))
    | .or rd a b => nextWrite rd (rget x a ||| rget x b)
    | .and rd a b => nextWrite rd (rget x a &&& rget x b)
    | .addiw rd a imm => nextWrite rd (sx ((rget x a).toUInt32 + imm))
    | .slliw rd a sh => nextWrite rd (sx ((rget x a).toUInt32 <<< sh))
    | .srliw rd a sh => nextWrite rd (sx ((rget x a).toUInt32 >>> sh))
    | .sraiw rd a sh => nextWrite rd (sx (sra32 (rget x a).toUInt32 sh))
    | .addw rd a b => nextWrite rd (sx ((rget x a).toUInt32 + (rget x b).toUInt32))
    | .subw rd a b => nextWrite rd (sx ((rget x a).toUInt32 - (rget x b).toUInt32))
    | .sllw rd a b => nextWrite rd (sx ((rget x a).toUInt32 <<< (rget x b).toUInt32))
    | .srlw rd a b => nextWrite rd (sx ((rget x a).toUInt32 >>> (rget x b).toUInt32))
    | .sraw rd a b => nextWrite rd (sx (sra32 (rget x a).toUInt32 (rget x b).toUInt32))
    | .mul rd a b => nextWrite rd (rget x a * rget x b)
    | .mulh rd a b => nextWrite rd (mulh64 (rget x a) (rget x b))
    | .mulhsu rd a b => nextWrite rd (mulhsu64 (rget x a) (rget x b))
    | .mulhu rd a b => nextWrite rd (mulhu64 (rget x a) (rget x b))
    | .div rd a b => nextWrite rd (div64 (rget x a) (rget x b))
    | .divu rd a b => nextWrite rd (divu64 (rget x a) (rget x b))
    | .rem rd a b => nextWrite rd (rem64 (rget x a) (rget x b))
    | .remu rd a b => nextWrite rd (remu64 (rget x a) (rget x b))
    | .mulw rd a b => nextWrite rd (sx ((rget x a).toUInt32 * (rget x b).toUInt32))
    | .divw rd a b => nextWrite rd (sx (div32 (rget x a).toUInt32 (rget x b).toUInt32))
    | .divuw rd a b => nextWrite rd (sx (divu32 (rget x a).toUInt32 (rget x b).toUInt32))
    | .remw rd a b => nextWrite rd (sx (rem32 (rget x a).toUInt32 (rget x b).toUInt32))
    | .remuw rd a b => nextWrite rd (sx (remu32 (rget x a).toUInt32 (rget x b).toUInt32))
    | .fence => next ()
    | .slow => miss ()

end LIFTRV64Sail.Instruction_Code
