/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the generated arms (`gen_NAME`) as an instruction code

RV32's `Instruction_Code/Generated_Arms.lean` at RV64. `generatedExec` runs a decoded instruction
(`Fast_Engine.DI`, the decoder is `Fast_Engine`'s) on the functions `isem_gen` generated from the `ISem` terms
(`Generated_Engine/Funs.lean`), in continuation style, as `Generated_Engine.genStepF`'s arms do: each arm calls its
`gen_NAME` with the decoder's fields, from the start `⟨pc + 4, x, pages, false, 0, 0⟩` (`Generated_Engine.start`),
on the context `⟨pc, x, pages, 0, 0, 0, 0, false, false, k⟩` (the compiled code reads only the context's `pc` and
`k`, `Generated_Engine.fastIface`; the counters are never read), and hands the outcome to one of three
continuations:
- `retNext` (an arm that falls through to pc + 4): `nextWrite rd v` when a register write is pending, else `next`;
  anything but `retire` is the slow path;
- `retJump` (the branches, JAL, JALR): `jumpWrite t rd v` or `jump t` at the function's next pc;
- `retStore ea` (SB, SH, SW, SD): `store pages ea` with the function's pages, `ea` the store's physical address
  (its translation for a write, `xlW`, of the address the decoder's fields give).
An access the compiled code declines, and every trap, is the slow path; the decoder's unknown word is `miss`.
Nothing here is instruction semantics: the semantics are the terms' through the compiler.

FENCE passes `0 0` for its fields, where `genStepF` passes the word's bits (a decoded instruction keeps no word;
the generated FENCE does not read them: `Instruction_Code/Generated_Arms_Sound.lean`). The shifts pass the decoder's
shift amount, as `genStepF` does.
-/
import LIFTRV64Sail.Generated_Engine.Funs

namespace LIFTRV64Sail.Instruction_Code

open LIFT.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Generated_Engine

/-- The continuation of an arm that falls through (pc + 4): on `retire`, `nextWrite` with the pending register
write, else `next`; on anything else, the slow path. -/
@[inline] def retNext {β : Type} (next : Unit → β) (nextWrite : Reg → UInt64 → β) (slow : Unit → β) :
    Outcome RV64_Arch_Model.ExceptionType 64 → CS → β
  | .retire, s' => bif s'.w then nextWrite s'.rd s'.v else next ()
  | _, _ => slow ()

/-- The continuation of a branch or a jump: on `retire`, `jumpWrite` or `jump` at the function's next pc; on
anything else, the slow path. -/
@[inline] def retJump {β : Type} (jump : UInt64 → β) (jumpWrite : UInt64 → Reg → UInt64 → β) (slow : Unit → β) :
    Outcome RV64_Arch_Model.ExceptionType 64 → CS → β
  | .retire, s' => bif s'.w then jumpWrite s'.npc s'.rd s'.v else jump s'.npc
  | _, _ => slow ()

/-- The continuation of a store at the physical address `ea`: on `retire`, `store` with the function's pages; on
anything else, the slow path. -/
@[inline] def retStore {β : Type} (ea : UInt64) (store : Pages → UInt64 → β) (slow : Unit → β) :
    Outcome RV64_Arch_Model.ExceptionType 64 → CS → β
  | .retire, s' => store s'.pages ea
  | _, _ => slow ()

set_option hygiene false in
/-- An arm that falls through: `f` from the start, on the context, with `retNext`. -/
local macro "armNext " f:term : term =>
  `($f ⟨pc, x, pages, 0, 0, 0, 0, false, false, k⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retNext next nextWrite slow) slow)

set_option hygiene false in
/-- A branch or a jump: `f` from the start, on the context, with `retJump`. -/
local macro "armJump " f:term : term =>
  `($f ⟨pc, x, pages, 0, 0, 0, 0, false, false, k⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retJump jump jumpWrite slow) slow)

set_option hygiene false in
/-- A store at the physical address `ea`: `f` from the start, on the context, with `retStore ea`. -/
local macro "armStore " f:term " at " ea:term : term =>
  `($f ⟨pc, x, pages, 0, 0, 0, 0, false, false, k⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retStore $ea store slow) slow)

-- the continuations are used through the arm macros, which the unused-variables linter does not see
set_option linter.unusedVariables false in
/-- The generated functions on the decoded instruction `d` at `pc`, in continuation style (see the module's
header). -/
@[inline] def generatedExec {β : Type} (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow : Unit → β)
    (miss : Unit → β) : β :=
    match d with
    | .lui rd imm => armNext (gen_LUI imm rd.val)
    | .auipc rd imm => armNext (gen_AUIPC imm rd.val)
    | .jal rd imm => armJump (gen_JAL imm rd.val)
    | .jalr rd rs1 imm => armJump (gen_JALR imm rs1.val rd.val)
    | .beq a b imm => armJump (gen_BEQ imm b.val a.val)
    | .bne a b imm => armJump (gen_BNE imm b.val a.val)
    | .blt a b imm => armJump (gen_BLT imm b.val a.val)
    | .bge a b imm => armJump (gen_BGE imm b.val a.val)
    | .bltu a b imm => armJump (gen_BLTU imm b.val a.val)
    | .bgeu a b imm => armJump (gen_BGEU imm b.val a.val)
    | .lb rd a imm => armNext (gen_LB imm a.val rd.val)
    | .lh rd a imm => armNext (gen_LH imm a.val rd.val)
    | .lw rd a imm => armNext (gen_LW imm a.val rd.val)
    | .ld rd a imm => armNext (gen_LD imm a.val rd.val)
    | .lbu rd a imm => armNext (gen_LBU imm a.val rd.val)
    | .lhu rd a imm => armNext (gen_LHU imm a.val rd.val)
    | .lwu rd a imm => armNext (gen_LWU imm a.val rd.val)
    | .sb a b imm => armStore (gen_SB imm b.val a.val) at (xlW k.hot pages (rget x a + sx imm))
    | .sh a b imm => armStore (gen_SH imm b.val a.val) at (xlW k.hot pages (rget x a + sx imm))
    | .sw a b imm => armStore (gen_SW imm b.val a.val) at (xlW k.hot pages (rget x a + sx imm))
    | .sd a b imm => armStore (gen_SD imm b.val a.val) at (xlW k.hot pages (rget x a + sx imm))
    | .addi rd a imm => armNext (gen_ADDI imm a.val rd.val)
    | .slti rd a imm => armNext (gen_SLTI imm a.val rd.val)
    | .sltiu rd a imm => armNext (gen_SLTIU imm a.val rd.val)
    | .xori rd a imm => armNext (gen_XORI imm a.val rd.val)
    | .ori rd a imm => armNext (gen_ORI imm a.val rd.val)
    | .andi rd a imm => armNext (gen_ANDI imm a.val rd.val)
    | .slli rd a sh => armNext (gen_SLLI sh a.val rd.val)
    | .srli rd a sh => armNext (gen_SRLI sh a.val rd.val)
    | .srai rd a sh => armNext (gen_SRAI sh a.val rd.val)
    | .add rd a b => armNext (gen_ADD b.val a.val rd.val)
    | .sub rd a b => armNext (gen_SUB b.val a.val rd.val)
    | .sll rd a b => armNext (gen_SLL b.val a.val rd.val)
    | .slt rd a b => armNext (gen_SLT b.val a.val rd.val)
    | .sltu rd a b => armNext (gen_SLTU b.val a.val rd.val)
    | .xor rd a b => armNext (gen_XOR b.val a.val rd.val)
    | .srl rd a b => armNext (gen_SRL b.val a.val rd.val)
    | .sra rd a b => armNext (gen_SRA b.val a.val rd.val)
    | .or rd a b => armNext (gen_OR b.val a.val rd.val)
    | .and rd a b => armNext (gen_AND b.val a.val rd.val)
    | .addiw rd a imm => armNext (gen_ADDIW imm a.val rd.val)
    | .slliw rd a sh => armNext (gen_SLLIW sh a.val rd.val)
    | .srliw rd a sh => armNext (gen_SRLIW sh a.val rd.val)
    | .sraiw rd a sh => armNext (gen_SRAIW sh a.val rd.val)
    | .addw rd a b => armNext (gen_ADDW b.val a.val rd.val)
    | .subw rd a b => armNext (gen_SUBW b.val a.val rd.val)
    | .sllw rd a b => armNext (gen_SLLW b.val a.val rd.val)
    | .srlw rd a b => armNext (gen_SRLW b.val a.val rd.val)
    | .sraw rd a b => armNext (gen_SRAW b.val a.val rd.val)
    | .mul rd a b => armNext (gen_MUL b.val a.val rd.val)
    | .mulh rd a b => armNext (gen_MULH b.val a.val rd.val)
    | .mulhsu rd a b => armNext (gen_MULHSU b.val a.val rd.val)
    | .mulhu rd a b => armNext (gen_MULHU b.val a.val rd.val)
    | .div rd a b => armNext (gen_DIV b.val a.val rd.val)
    | .divu rd a b => armNext (gen_DIVU b.val a.val rd.val)
    | .rem rd a b => armNext (gen_REM b.val a.val rd.val)
    | .remu rd a b => armNext (gen_REMU b.val a.val rd.val)
    | .mulw rd a b => armNext (gen_MULW b.val a.val rd.val)
    | .divw rd a b => armNext (gen_DIVW b.val a.val rd.val)
    | .divuw rd a b => armNext (gen_DIVUW b.val a.val rd.val)
    | .remw rd a b => armNext (gen_REMW b.val a.val rd.val)
    | .remuw rd a b => armNext (gen_REMUW b.val a.val rd.val)
    | .fence => armNext (gen_FENCE 0 0)
    | .slow => miss ()

end LIFTRV64Sail.Instruction_Code
