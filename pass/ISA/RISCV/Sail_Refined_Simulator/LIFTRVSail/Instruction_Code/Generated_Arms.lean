/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the generated arms (G3's `gen_NAME`) as an instruction code

`generatedExec` runs a decoded instruction (`Fast_Engine.DI`, the decoder is `Fast_Engine`'s) on the functions
`isem_gen` generated from the `ISem` terms (`Generated_Engine/Funs.lean`), in continuation style, as
`Generated_Engine.genStepF`'s arms do: each arm calls its `gen_NAME` with the decoder's fields, from the start
`⟨pc + 4, x, pages, false, 0, 0⟩` (`Generated_Engine.start`), on the context `⟨pc, x, pages, 0, 0, 0, 0, false, false,
k⟩` (the compiled code reads only the context's `pc` and `k`, `Generated_Engine.fastIface`; the counters are
never read), and hands the outcome to one of three continuations:
- `retNext` (an arm that falls through to pc + 4): `nextWrite rd v` when a register write is pending,
  else `next`; anything but `retire` is the slow path;
- `retJump` (the branches, JAL, JALR): `jumpWrite t rd v` or `jump t` at the function's next pc;
- `retStore ea` (SB, SH, SW): `store pages ea` with the function's pages, `ea` the address the
  generated store computes.
An access the compiled code declines, and every trap, is the slow path; the decoder's unknown word
is `miss`. Nothing here is instruction semantics: the semantics are the terms' through the compiler.

Two arms pass other fields than `genStepF`'s, because a decoded instruction keeps no word: the
immediate shifts pass the decoder's shift amount `sh` (`rs2Of w`) where `genStepF` passes `w >>> 20`
(the generated code shifts by its low 5 bits, so the two are equal:
`Instruction_Code/Generated_Arms_Sound.lean`), and FENCE passes `0 0` for its fields (the generated
FENCE does not read them).
-/
import LIFTRVSail.Generated_Engine.Funs

namespace LIFTRVSail.Instruction_Code

open LIFT.ISem LIFTRVSail.Fast_Engine LIFTRVSail.Generated_Engine

/-- The continuation of an arm that falls through (pc + 4): on `retire`, `nextWrite` with the pending
register write, else `next`; on anything else, the slow path. -/
@[inline] def retNext {β : Type} (next : Unit → β) (nextWrite : UInt32 → UInt32 → β) (slow : Unit → β) :
    Outcome Arch_Model.ExceptionType 32 → CS → β
  | .retire, s' => bif s'.w then nextWrite s'.rd s'.v else next ()
  | _, _ => slow ()

/-- The continuation of a branch or a jump: on `retire`, `jumpWrite` or `jump` at the function's next
pc; on anything else, the slow path. -/
@[inline] def retJump {β : Type} (jump : UInt32 → β) (jumpWrite : UInt32 → UInt32 → UInt32 → β) (slow : Unit → β) :
    Outcome Arch_Model.ExceptionType 32 → CS → β
  | .retire, s' => bif s'.w then jumpWrite s'.npc s'.rd s'.v else jump s'.npc
  | _, _ => slow ()

/-- The continuation of a store at `ea`: on `retire`, `store` with the function's pages; on anything
else, the slow path. -/
@[inline] def retStore {β : Type} (ea : UInt32) (store : Pages → UInt32 → β) (slow : Unit → β) :
    Outcome Arch_Model.ExceptionType 32 → CS → β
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
/-- A store at `ea`: `f` from the start, on the context, with `retStore ea`. -/
local macro "armStore " f:term " at " ea:term : term =>
  `($f ⟨pc, x, pages, 0, 0, 0, 0, false, false, k⟩ ⟨pc + 4, x, pages, false, 0, 0⟩
    (retStore $ea store slow) slow)

-- the continuations are used through the arm macros, which the unused-variables linter does not see
set_option linter.unusedVariables false in
/-- G3's generated functions on the decoded instruction `d` at `pc`, in continuation style (see the
module's header). -/
@[inline] def generatedExec {β : Type} (d : DI) (pc : UInt32) (x : Array UInt32) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : UInt32 → UInt32 → β) (jump : UInt32 → β)
    (jumpWrite : UInt32 → UInt32 → UInt32 → β) (store : Pages → UInt32 → β) (slow : Unit → β)
    (miss : Unit → β) : β :=
    match d with
    | .lui rd imm => armNext (gen_LUI imm rd)
    | .auipc rd imm => armNext (gen_AUIPC imm rd)
    | .jal rd imm => armJump (gen_JAL imm rd)
    | .jalr rd rs1 imm => armJump (gen_JALR imm rs1 rd)
    | .beq a b imm => armJump (gen_BEQ imm b a)
    | .bne a b imm => armJump (gen_BNE imm b a)
    | .blt a b imm => armJump (gen_BLT imm b a)
    | .bge a b imm => armJump (gen_BGE imm b a)
    | .bltu a b imm => armJump (gen_BLTU imm b a)
    | .bgeu a b imm => armJump (gen_BGEU imm b a)
    | .lb rd a imm => armNext (gen_LB imm a rd)
    | .lh rd a imm => armNext (gen_LH imm a rd)
    | .lw rd a imm => armNext (gen_LW imm a rd)
    | .lbu rd a imm => armNext (gen_LBU imm a rd)
    | .lhu rd a imm => armNext (gen_LHU imm a rd)
    | .sb a b imm => armStore (gen_SB imm b a) at (rget x (regIdx a) + imm)
    | .sh a b imm => armStore (gen_SH imm b a) at (rget x (regIdx a) + imm)
    | .sw a b imm => armStore (gen_SW imm b a) at (rget x (regIdx a) + imm)
    | .addi rd a imm => armNext (gen_ADDI imm a rd)
    | .slti rd a imm => armNext (gen_SLTI imm a rd)
    | .sltiu rd a imm => armNext (gen_SLTIU imm a rd)
    | .xori rd a imm => armNext (gen_XORI imm a rd)
    | .ori rd a imm => armNext (gen_ORI imm a rd)
    | .andi rd a imm => armNext (gen_ANDI imm a rd)
    | .slli rd a sh => armNext (gen_SLLI sh a rd)
    | .srli rd a sh => armNext (gen_SRLI sh a rd)
    | .srai rd a sh => armNext (gen_SRAI sh a rd)
    | .add rd a b => armNext (gen_ADD b a rd)
    | .sub rd a b => armNext (gen_SUB b a rd)
    | .sll rd a b => armNext (gen_SLL b a rd)
    | .slt rd a b => armNext (gen_SLT b a rd)
    | .sltu rd a b => armNext (gen_SLTU b a rd)
    | .xor rd a b => armNext (gen_XOR b a rd)
    | .srl rd a b => armNext (gen_SRL b a rd)
    | .sra rd a b => armNext (gen_SRA b a rd)
    | .or rd a b => armNext (gen_OR b a rd)
    | .and rd a b => armNext (gen_AND b a rd)
    | .mul rd a b => armNext (gen_MUL b a rd)
    | .mulh rd a b => armNext (gen_MULH b a rd)
    | .mulhsu rd a b => armNext (gen_MULHSU b a rd)
    | .mulhu rd a b => armNext (gen_MULHU b a rd)
    | .div rd a b => armNext (gen_DIV b a rd)
    | .divu rd a b => armNext (gen_DIVU b a rd)
    | .rem rd a b => armNext (gen_REM b a rd)
    | .remu rd a b => armNext (gen_REMU b a rd)
    | .fence => armNext (gen_FENCE 0 0)
    | .slow => miss ()

end LIFTRVSail.Instruction_Code
