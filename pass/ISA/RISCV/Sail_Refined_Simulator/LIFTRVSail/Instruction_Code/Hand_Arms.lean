/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the hand-written arms (`Fast_Engine`'s) as an instruction code

`handExec` is `Fast_Engine.stepF`'s arms on a decoded instruction (`Fast_Engine.DI`), in continuation style:
the same code, with each end of a step handed to the dispatch's continuation: `fin (pc + 4) (rset x rd
v)` is `nextWrite rd v`, a taken branch or a jump `go t` is `jump t`, JAL's and JALR's `fin t (rset x rd
nx)` is `jumpWrite t rd nx`, a store's `fin nx x pages'` is `store pages' ea`, the slow path is `slow`, and
the arm `.slow` (a word the decoder does not know, or no cache entry) is `miss`. With `Fast_Engine`'s own
ends of a step as the continuations it is `Fast_Engine.stepF`'s match, by `rfl`
(`Instruction_Code/Hand_Arms_Sound.lean`: `stepOf_hand`).
-/
import LIFTRVSail.Fast_Engine.Step

namespace LIFTRVSail.Instruction_Code

open LIFTRVSail.Fast_Engine

/-- `Fast_Engine.stepF`'s arms on the decoded instruction `d` at `pc`, in continuation style (see the
module's header). -/
@[inline] def handExec {β : Type} (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : UInt32 → UInt32 → β) (jump : UInt32 → β)
    (jumpWrite : UInt32 → UInt32 → UInt32 → β) (store : Pages → UInt32 → β) (slow : Unit → β)
    (miss : Unit → β) : β :=
    let nx := pc + 4
    let go (t : UInt32) : β := if jumpOK k t then jump t else slow ()
    match d with
    | .lui rd imm => nextWrite rd imm
    | .auipc rd imm => nextWrite rd (pc + imm)
    | .jal rd imm =>
      let t := pc + imm
      if jumpOK k t then jumpWrite t rd nx else slow ()
    | .jalr rd rs1 imm =>
      let t := (rget x rs1 + imm) &&& 0xFFFFFFFE
      if jumpOK k t then jumpWrite t rd nx else slow ()
    | .beq a b imm => if rget x a == rget x b then go (pc + imm) else next ()
    | .bne a b imm => if rget x a != rget x b then go (pc + imm) else next ()
    | .blt a b imm => if slt32 (rget x a) (rget x b) then go (pc + imm) else next ()
    | .bge a b imm => if slt32 (rget x a) (rget x b) then next () else go (pc + imm)
    | .bltu a b imm => if rget x a < rget x b then go (pc + imm) else next ()
    | .bgeu a b imm => if rget x a < rget x b then next () else go (pc + imm)
    | .lb rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then nextWrite rd (sext8 (rd8 pages ea)) else slow ()
    | .lh rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then nextWrite rd (sext16 (rd16 pages ea)) else slow ()
    | .lw rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then nextWrite rd (rd32 pages ea) else slow ()
    | .lbu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then nextWrite rd (rd8 pages ea).toUInt32 else slow ()
    | .lhu rd a imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then nextWrite rd (rd16 pages ea).toUInt32 else slow ()
    | .sb a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 0 then store (wr8 pages ea (rget x b).toUInt8) ea else slow ()
    | .sh a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 1 then store (wr16 pages ea (rget x b)) ea else slow ()
    | .sw a b imm =>
      let ea := rget x a + imm
      if ramOK k ea 3 then store (wr32 pages ea (rget x b)) ea else slow ()
    | .addi rd a imm => nextWrite rd (rget x a + imm)
    | .slti rd a imm => nextWrite rd (if slt32 (rget x a) imm then 1 else 0)
    | .sltiu rd a imm => nextWrite rd (if rget x a < imm then 1 else 0)
    | .xori rd a imm => nextWrite rd (rget x a ^^^ imm)
    | .ori rd a imm => nextWrite rd (rget x a ||| imm)
    | .andi rd a imm => nextWrite rd (rget x a &&& imm)
    | .slli rd a sh => nextWrite rd (rget x a <<< sh)
    | .srli rd a sh => nextWrite rd (rget x a >>> sh)
    | .srai rd a sh => nextWrite rd (sra32 (rget x a) sh)
    | .add rd a b => nextWrite rd (rget x a + rget x b)
    | .sub rd a b => nextWrite rd (rget x a - rget x b)
    | .sll rd a b => nextWrite rd (rget x a <<< rget x b)
    | .slt rd a b => nextWrite rd (if slt32 (rget x a) (rget x b) then 1 else 0)
    | .sltu rd a b => nextWrite rd (if rget x a < rget x b then 1 else 0)
    | .xor rd a b => nextWrite rd (rget x a ^^^ rget x b)
    | .srl rd a b => nextWrite rd (rget x a >>> rget x b)
    | .sra rd a b => nextWrite rd (sra32 (rget x a) (rget x b))
    | .or rd a b => nextWrite rd (rget x a ||| rget x b)
    | .and rd a b => nextWrite rd (rget x a &&& rget x b)
    | .mul rd a b => nextWrite rd (rget x a * rget x b)
    | .mulh rd a b => nextWrite rd (mulh32 (rget x a) (rget x b))
    | .mulhsu rd a b => nextWrite rd (mulhsu32 (rget x a) (rget x b))
    | .mulhu rd a b => nextWrite rd (mulhu32 (rget x a) (rget x b))
    | .div rd a b => nextWrite rd (div32 (rget x a) (rget x b))
    | .divu rd a b => nextWrite rd (divu32 (rget x a) (rget x b))
    | .rem rd a b => nextWrite rd (rem32 (rget x a) (rget x b))
    | .remu rd a b => nextWrite rd (remu32 (rget x a) (rget x b))
    | .fence => next ()
    | .slow => miss ()

end LIFTRVSail.Instruction_Code
