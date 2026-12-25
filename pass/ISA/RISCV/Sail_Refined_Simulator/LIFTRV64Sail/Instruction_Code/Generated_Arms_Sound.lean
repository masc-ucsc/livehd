/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the generated arms meet the contract

RV32's `Instruction_Code/Generated_Arms_Sound.lean` at RV64. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`. No
instruction is proved here: the instruction semantics are the compiler's theorem's (`Generated_Engine/Sound.lean`,
`genStepF_spec`).

- `stepOf_generated`: the generated code's step is `Generated_Engine.genStepF`. Arm by arm, the two call the same
  `gen_NAME` with the same fields from the same start; the contexts differ only in the counters, which the compiled
  code never reads (`fastIface` reads the context's `pc` and `k`), and the continuations agree on what each function
  hands them (its next pc, its registers and its pages are the start's but for the pending write, a branch's next
  pc, or the store's pages). So each arm is equal by unfolding its function, a load's or a store's once its access's
  test is split (`arm_eq`); FENCE gets `0 0` for the fields its function does not read. So `step_spec` is
  `genStepF_spec`.
- `generated_exec_result`, `generated_result_miss`: each `gen_NAME` is the compiler's code in continuation style
  (`gen_NAME.eq`), which is the direct code's `match` (`compileRunK_eq`); so an arm with any continuations is `elim`
  of the arm with `ExecResult`'s (`next_elim`, `jump_elim`, `store_elim`), and never `miss` (the contract's
  `exec_result`, `result_miss`).
- `generated_store_ok`: a generated store (SB, SH, SW, SD) writes with `wr8`/`wr16`/`wr32`/`wr64` at the translation
  for a write of `rget x a + W64.sx imm`, which is the arm's `ea` (`W64.sx` is `Fast_Engine.sx`, and `regIdx a.val`
  is `a`: `regIdx_val`), when `ramOK` admits it; so it writes only the 8-byte word of `ea`, for every instruction,
  decoded or not. Every other arm is never `store`.
- `generatedContract`: the generated arms meet the contract.
-/
import LIFTRV64Sail.Instruction_Code.Hand_Arms_Sound
import LIFTRV64Sail.Generated_Engine.Sound

namespace LIFTRV64Sail.Instruction_Code

open LIFT.ISem LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Fast_Arch_Proof LIFTRV32Sail.Fast_Arch_Proof
  LIFTRV64Sail.Generated_Engine

/-- Every generated function is the compiler's code of its term, in continuation style (`gen_NAME.eq`). -/
local macro "simp_gen" loc:(Lean.Parser.Tactic.location)? : tactic => `(tactic| simp only [gen_LUI.eq, gen_AUIPC.eq,
  gen_JAL.eq, gen_JALR.eq, gen_BEQ.eq, gen_BNE.eq, gen_BLT.eq, gen_BGE.eq, gen_BLTU.eq, gen_BGEU.eq, gen_LB.eq,
  gen_LH.eq, gen_LW.eq, gen_LD.eq, gen_LBU.eq, gen_LHU.eq, gen_LWU.eq, gen_SB.eq, gen_SH.eq, gen_SW.eq, gen_SD.eq,
  gen_ADDI.eq, gen_SLTI.eq, gen_SLTIU.eq, gen_XORI.eq, gen_ORI.eq, gen_ANDI.eq, gen_SLLI.eq, gen_SRLI.eq,
  gen_SRAI.eq, gen_ADD.eq, gen_SUB.eq, gen_SLL.eq, gen_SLT.eq, gen_SLTU.eq, gen_XOR.eq, gen_SRL.eq, gen_SRA.eq,
  gen_OR.eq, gen_AND.eq, gen_ADDIW.eq, gen_SLLIW.eq, gen_SRLIW.eq, gen_SRAIW.eq, gen_ADDW.eq, gen_SUBW.eq,
  gen_SLLW.eq, gen_SRLW.eq, gen_SRAW.eq, gen_MUL.eq, gen_MULH.eq, gen_MULHSU.eq, gen_MULHU.eq, gen_DIV.eq,
  gen_DIVU.eq, gen_REM.eq, gen_REMU.eq, gen_MULW.eq, gen_DIVW.eq, gen_DIVUW.eq, gen_REMW.eq, gen_REMUW.eq,
  gen_FENCE.eq] $[$loc]?)

/-! ## The step -/

open Lean Elab Tactic Meta in
/-- Split the first `if-then-else` of the goal (never a `match`), by Lean's own split of an `if`: the new
hypothesis decides every `if` on that condition, on both sides of an equation. -/
local elab "split_if" : tactic => liftMetaTactic fun g => do
  match ← splitIfTarget? g (useNewSemantics := true) with
  | some (s1, s2) => return [s1.mvarId, s2.mvarId]
  | none => throwError "split_if: no if-then-else to split"

/-- An arm of a load or a store: its function unfolded on both sides, and every access's test split, so that each
side's `match` on the access's result is decided (the state a load or store hands on is then the start's, or the
store's pages). -/
local macro "arm_eq " f:ident : tactic => `(tactic| (
  simp only [generatedExec]
  unfold $f
  try simp only [wrCsrF, CS.regs, Bool.cond_false]
  repeat' split_if
  all_goals with_unfolding_all rfl))

/-- **The generated code's step is `Generated_Engine.genStepF`.** -/
theorem stepOf_generated (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K) :
    stepOf .generated pc x pages minstret mcycle mtime mip minc cnt k =
      genStepF pc x pages minstret mcycle mtime mip minc cnt k := by
  unfold stepOf genStepF genStepFK
  dsimp only
  by_cases hg : (noIrq mip k.hot && pc &&& 3 == 0) = true
  · simp only [hg, ↓reduceIte]
    by_cases hr : ramOK k.hot (xlF k.hot pages pc) 3 = true
    · simp only [hr, ↓reduceIte, execOf, decodeOf]
      generalize fastDecode (rd32 pages (xlF k.hot pages pc).toUInt32) k.hot.misaM = d
      cases d
      case lb => arm_eq gen_LB
      case lh => arm_eq gen_LH
      case lw => arm_eq gen_LW
      case ld => arm_eq gen_LD
      case lbu => arm_eq gen_LBU
      case lhu => arm_eq gen_LHU
      case lwu => arm_eq gen_LWU
      case sb => arm_eq gen_SB
      case sh => arm_eq gen_SH
      case sw => arm_eq gen_SW
      case sd => arm_eq gen_SD
      case fence =>
        simp only [generatedExec]
        unfold gen_FENCE
        with_unfolding_all rfl
      all_goals with_unfolding_all rfl
    · simp only [hr, Bool.false_eq_true, ↓reduceIte]
  · simp only [hg, Bool.false_eq_true, ↓reduceIte]

/-! ## The arms in continuation style are their direct form's `elim` -/

section Arms

variable {β : Type} {fm : List FForm} {Γ : List Ty} {t : Stmt LIFTRV64Sail.ISem.isemSig64 RV64_Arch_Model.ExceptionType Γ}
  {env : REnv Γ} {c : M} {s : CS} {next : Unit → β} {nextWrite : Reg → UInt64 → β} {jump : UInt64 → β}
  {jumpWrite : UInt64 → Reg → UInt64 → β} {store : Pages → UInt64 → β} {slow miss : Unit → β}

theorem next_elim : compileRunK fastIface β fm t env c s (retNext next nextWrite slow) slow =
    (compileRunK fastIface ExecResult fm t env c s (retNext (fun _ => .next) .nextWrite (fun _ => .slow))
      (fun _ => .slow)).elim next nextWrite jump jumpWrite store slow miss := by
  rw [compileRunK_eq, compileRunK_eq]
  rcases compileRun fastIface fm t env c s with _ | ⟨o, ⟨npc, x', pages', w, rd, v⟩⟩
  · rfl
  · cases o <;> simp only [retNext] <;> (try cases w) <;> rfl

theorem jump_elim : compileRunK fastIface β fm t env c s (retJump jump jumpWrite slow) slow =
    (compileRunK fastIface ExecResult fm t env c s (retJump .jump .jumpWrite (fun _ => .slow))
      (fun _ => .slow)).elim next nextWrite jump jumpWrite store slow miss := by
  rw [compileRunK_eq, compileRunK_eq]
  rcases compileRun fastIface fm t env c s with _ | ⟨o, ⟨npc, x', pages', w, rd, v⟩⟩
  · rfl
  · cases o <;> simp only [retJump] <;> (try cases w) <;> rfl

theorem store_elim (ea : UInt64) : compileRunK fastIface β fm t env c s (retStore ea store slow) slow =
    (compileRunK fastIface ExecResult fm t env c s (retStore ea .store (fun _ => .slow))
      (fun _ => .slow)).elim next nextWrite jump jumpWrite store slow miss := by
  rw [compileRunK_eq, compileRunK_eq]
  rcases compileRun fastIface fm t env c s with _ | ⟨o, s'⟩
  · rfl
  · cases o <;> rfl

/-- An arm that falls through ends in `next`, `nextWrite` or the slow path. -/
theorem next_kind : ∀ r, compileRunK fastIface ExecResult fm t env c s
    (retNext (fun _ => .next) .nextWrite (fun _ => .slow)) (fun _ => .slow) = r →
      r ≠ .miss ∧ ∀ pages' ea, r ≠ .store pages' ea := by
  intro r h
  rw [compileRunK_eq] at h
  rcases hr : compileRun fastIface fm t env c s with _ | ⟨o, ⟨npc, x', pages', w, rd, v⟩⟩ <;> rw [hr] at h
  · subst h; exact ⟨by simp, by simp⟩
  · cases o <;> simp only [retNext] at h <;> (try cases w) <;> subst h <;> exact ⟨by simp, by simp⟩

/-- A branch or a jump ends in `jump`, `jumpWrite` or the slow path. -/
theorem jump_kind : ∀ r, compileRunK fastIface ExecResult fm t env c s
    (retJump .jump .jumpWrite (fun _ => .slow)) (fun _ => .slow) = r →
      r ≠ .miss ∧ ∀ pages' ea, r ≠ .store pages' ea := by
  intro r h
  rw [compileRunK_eq] at h
  rcases hr : compileRun fastIface fm t env c s with _ | ⟨o, ⟨npc, x', pages', w, rd, v⟩⟩ <;> rw [hr] at h
  · subst h; exact ⟨by simp, by simp⟩
  · cases o <;> simp only [retJump] at h <;> (try cases w) <;> subst h <;> exact ⟨by simp, by simp⟩

/-- A store ends in `store` or the slow path. -/
theorem store_kind (ea : UInt64) : compileRunK fastIface ExecResult fm t env c s
    (retStore ea .store (fun _ => .slow)) (fun _ => .slow) ≠ .miss := by
  rw [compileRunK_eq]
  rcases compileRun fastIface fm t env c s with _ | ⟨o, s'⟩
  · simp
  · cases o <;> simp [retStore]

end Arms

theorem generated_exec_result {β : Type} (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt64 → β) (jump : UInt64 → β)
    (jumpWrite : UInt64 → Reg → UInt64 → β) (store : Pages → UInt64 → β) (slow miss : Unit → β) :
    generatedExec d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf .generated d pc x pages k).elim next nextWrite jump jumpWrite store slow miss := by
  cases d <;> simp only [resultOf, execOf, generatedExec] <;> (try simp_gen) <;>
    first | exact next_elim | exact jump_elim | exact store_elim _ | rfl

theorem generated_result_miss (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) :
    resultOf .generated d pc x pages k = .miss ↔ d = .slow := by
  cases d <;> simp only [resultOf, execOf, generatedExec, reduceCtorEq, iff_false] <;> (try simp_gen) <;>
    first | exact (next_kind _ rfl).1 | exact (jump_kind _ rfl).1 | exact store_kind _ |
      exact ⟨fun _ => rfl, fun _ => rfl⟩

/-! ## A generated store writes its own 8-byte word -/

/-- The register number of a decoded register's value is the register (its value is below 32). -/
theorem regIdx_val (a : Reg) : regIdx a.val = a := by
  cases a with
  | mk v hv =>
    simp only [regIdx, Reg.ofLow]
    congr 1
    apply UInt32.toNat_inj.mp
    rw [UInt32.toNat_and, show (31 : UInt32).toNat = 2 ^ 5 - 1 from rfl, Nat.and_two_pow_sub_one_eq_mod]
    exact Nat.mod_eq_of_lt hv

set_option hygiene false in
/-- A generated store arm: its function unfolded, its alignment test and its access's `ramOK` test split; only the
write is `store`, with the pages its `wr` gives at the arm's `ea`. -/
local macro "store_arm " f:ident mask:term:max ok:ident : tactic => `(tactic| (
  simp only [resultOf, execOf, generatedExec] at h
  unfold $f at h
  simp only [CS.regs, Bool.cond_false, regIdx_val] at h
  split at h
  · simp [retStore] at h
  · by_cases hr : ramOK k.hot (xlW k.hot pages (rget x a + W64.sx imm)) $mask = true
    · simp only [hr, ↓reduceIte, retStore, ExecResult.store.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      exact $ok _ hp _ _ _ hr
    · simp only [hr, Bool.false_eq_true, ↓reduceIte, reduceCtorEq] at h))

/-- **A store of the generated code writes its own 8-byte word**, for every instruction. -/
theorem generated_store_ok (d : DI) (pc : UInt64) (x : Regs) (pages : Pages) (k : K) (pages' : Pages) (ea : UInt64)
    (h : resultOf .generated d pc x pages k = .store pages' ea) (hp : PagesOK pages) :
    PagesOK pages' ∧ ∀ y, y / 8 ≠ ea.toNat / 8 → byteAt pages' y = byteAt pages y := by
  cases d
  case sb a b imm => store_arm gen_SB 0 wr8_word_ok
  case sh a b imm => store_arm gen_SH 1 wr16_word_ok
  case sw a b imm => store_arm gen_SW 3 wr32_word_ok
  case sd a b imm => store_arm gen_SD 7 wr64_word_ok
  all_goals simp only [resultOf, execOf, generatedExec] at h
  all_goals first
    | exact absurd h (by simp)
    | (simp_gen at h; first | exact absurd h ((next_kind _ rfl).2 _ _) | exact absurd h ((jump_kind _ rfl).2 _ _))

/-- **The generated arms meet the contract.** -/
theorem generatedContract : Contract .generated where
  exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss :=
    generated_exec_result d pc x pages k next nextWrite jump jumpWrite store slow miss
  result_miss d pc x pages k := generated_result_miss d pc x pages k
  isUnknown_iff d := by cases d <;> simp [isUnknownOf, unknownOf]
  store_ok w pc x pages k pages' ea h hp := generated_store_ok _ pc x pages k pages' ea h hp
  step_spec m h := by
    rw [stepOf_generated]
    exact genStepF_spec m h

end LIFTRV64Sail.Instruction_Code
