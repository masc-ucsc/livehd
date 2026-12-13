/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, G4: the generated arms meet the contract

Kernel-only, gated in `LIFTRVSail/Audit.lean`. No instruction is proved here: the instruction semantics
are G3's (`Generated_Engine/Sound.lean`, `genStepF_spec`, from the compiler's theorem).

- `stepOf_generated`: the generated code's step is `Generated_Engine.genStepF`. Arm by arm, the two call the
  same `gen_NAME` from the same start; the contexts differ only in the counters, which the compiled
  code never reads (`fastIface` reads the context's `pc` and `k`), and the continuations agree on what
  each function hands them (its next pc, its registers and its pages are the start's but for the
  pending write, or the store's pages). So each arm is equal by unfolding its function, but two: the
  immediate shifts get the decoder's `sh` (`rs2Of w`, the word's bits 24..20) for `w >>> 20`, equal
  because the generated code shifts by the low 5 bits (`shl_rs2`, `shr_rs2`, `ashr32_rs2`), and FENCE gets
  `0 0` for fields its function does not read. So `step_spec` is `genStepF_spec`.
- `exec_result`, `result_miss`, `store_ok`: each `gen_NAME` is the compiler's code in continuation style
  (`gen_NAME.eq`), which is the direct code's `match` (`compileRunK_eq`); so an arm with any continuations
  is `elim` of the arm with `ExecResult`'s (`next_elim`, `jump_elim`, `store_elim`), never `miss`, and only
  a store arm is `store`, with the pages of its `wr8`/`wr16`/`wr32` at its address.
-/
import LIFTRVSail.Instruction_Code.Hand_Arms_Sound
import LIFTRVSail.Generated_Engine.Sound

namespace LIFTRVSail.Instruction_Code

open LIFT.ISem LIFTRVSail.Fast_Engine LIFTRVSail.Fast_Arch_Proof LIFTRVSail.Generated_Engine

/-- Every generated function is the compiler's code of its term, in continuation style (`gen_NAME.eq`). -/
local macro "simp_gen" loc:(Lean.Parser.Tactic.location)? : tactic => `(tactic| simp only [gen_LUI.eq, gen_AUIPC.eq, gen_JAL.eq, gen_JALR.eq, gen_BEQ.eq, gen_BNE.eq, gen_BLT.eq, gen_BGE.eq, gen_BLTU.eq, gen_BGEU.eq, gen_LB.eq, gen_LH.eq, gen_LW.eq, gen_LBU.eq, gen_LHU.eq, gen_SB.eq, gen_SH.eq, gen_SW.eq, gen_ADDI.eq, gen_SLTI.eq, gen_SLTIU.eq, gen_XORI.eq, gen_ORI.eq, gen_ANDI.eq, gen_SLLI.eq, gen_SRLI.eq, gen_SRAI.eq, gen_ADD.eq, gen_SUB.eq, gen_SLL.eq, gen_SLT.eq, gen_SLTU.eq, gen_XOR.eq, gen_SRL.eq, gen_SRA.eq, gen_OR.eq, gen_AND.eq, gen_MUL.eq, gen_MULH.eq, gen_MULHSU.eq, gen_MULHU.eq, gen_DIV.eq, gen_DIVU.eq, gen_REM.eq, gen_REMU.eq, gen_FENCE.eq] $[$loc]?)

/-! ## The shift amounts -/

theorem and31_mod32 (b : UInt32) : (b &&& 31) % 32 = b % 32 := by
  apply UInt32.toNat_inj.mp
  rw [UInt32.toNat_mod, UInt32.toNat_mod, UInt32.toNat_and]
  have e : (31 : UInt32).toNat = 2 ^ 5 - 1 := rfl
  have e2 : (32 : UInt32).toNat = 32 := rfl
  rw [e, e2, Nat.and_two_pow_sub_one_eq_mod]
  simp only [Nat.reducePow, Nat.mod_mod]

theorem shl_rs2 (a w : UInt32) : a <<< rs2Of w = a <<< (w >>> 20) := by
  rw [UInt32.shiftLeft_eq_shiftLeft_mod a (rs2Of w), rs2Of, and31_mod32, ← UInt32.shiftLeft_eq_shiftLeft_mod]

theorem shr_rs2 (a w : UInt32) : a >>> rs2Of w = a >>> (w >>> 20) := by
  rw [UInt32.shiftRight_eq_shiftRight_mod a (rs2Of w), rs2Of, and31_mod32, ← UInt32.shiftRight_eq_shiftRight_mod]

theorem ashr32_rs2 (a w : UInt32) : ashr32 a (rs2Of w) = ashr32 a (w >>> 20) := by
  unfold ashr32 rs2Of
  rw [UInt32.and_assoc]
  rfl

/-! ## The step -/

/-- **The generated code's step is `Generated_Engine.genStepF`.** -/
theorem stepOf_generated (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K) :
    stepOf .generated pc x pages minstret mcycle mtime mip minc cnt k =
      genStepF pc x pages minstret mcycle mtime mip minc cnt k := by
  unfold stepOf genStepF genStepFM
  dsimp only [K.withMisa_self]
  by_cases hg : (noIrq mip k && ramOK k pc 3) = true
  · simp only [hg, ↓reduceIte]
    have hspec := decode_spec (rd32 pages pc) (k.misa &&& 0x1000 != 0) _ rfl
    simp only [execOf, decodeOf]
    generalize fastDecode (rd32 pages pc) (k.misa &&& 0x1000 != 0) = d at hspec ⊢
    cases d
    case slli rd a sh =>
      obtain ⟨-, -, -, -, -, rfl⟩ := hspec
      simp only [generatedExec]
      unfold gen_SLLI
      rw [shl_rs2]
      with_unfolding_all rfl
    case srli rd a sh =>
      obtain ⟨-, -, -, -, -, rfl⟩ := hspec
      simp only [generatedExec]
      unfold gen_SRLI
      rw [shr_rs2]
      with_unfolding_all rfl
    case srai rd a sh =>
      obtain ⟨-, -, -, -, -, rfl⟩ := hspec
      simp only [generatedExec]
      unfold gen_SRAI
      rw [ashr32_rs2]
      with_unfolding_all rfl
    case sb a b imm =>
      simp only [generatedExec]
      unfold gen_SB
      by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 0 = true <;>
        simp only [hr, CS.regs, Bool.cond_false, Bool.false_eq_true, ↓reduceIte] <;> with_unfolding_all rfl
    case sh a b imm =>
      simp only [generatedExec]
      unfold gen_SH
      by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 1 = true <;>
        simp only [hr, CS.regs, Bool.cond_false, Bool.false_eq_true, ↓reduceIte] <;> with_unfolding_all rfl
    case sw a b imm =>
      simp only [generatedExec]
      unfold gen_SW
      by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 3 = true <;>
        simp only [hr, CS.regs, Bool.cond_false, Bool.false_eq_true, ↓reduceIte] <;> with_unfolding_all rfl
    case fence =>
      simp only [generatedExec]
      unfold gen_FENCE
      with_unfolding_all rfl
    all_goals with_unfolding_all rfl
  · simp only [hg, Bool.false_eq_true, ↓reduceIte]

/-! ## The arms in continuation style are their direct form's `elim` -/

section Arms

variable {β : Type} {fm : List FForm} {Γ : List Ty} {t : Stmt LIFTRV.isemSig Arch_Model.ExceptionType Γ}
  {env : REnv Γ} {c : M} {s : CS} {next : Unit → β} {nextWrite : Reg → UInt32 → β} {jump : UInt32 → β}
  {jumpWrite : UInt32 → Reg → UInt32 → β} {store : Pages → UInt32 → β} {slow miss : Unit → β}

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

theorem store_elim (ea : UInt32) : compileRunK fastIface β fm t env c s (retStore ea store slow) slow =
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
theorem store_kind (ea : UInt32) : compileRunK fastIface ExecResult fm t env c s
    (retStore ea .store (fun _ => .slow)) (fun _ => .slow) ≠ .miss := by
  rw [compileRunK_eq]
  rcases compileRun fastIface fm t env c s with _ | ⟨o, s'⟩
  · simp
  · cases o <;> simp [retStore]

end Arms

theorem generated_exec_result {β : Type} (d : DI) (pc : UInt32) (x : Regs) (pages : Pages) (k : K)
    (next : Unit → β) (nextWrite : Reg → UInt32 → β) (jump : UInt32 → β)
    (jumpWrite : UInt32 → Reg → UInt32 → β) (store : Pages → UInt32 → β) (slow miss : Unit → β) :
    generatedExec d pc x pages k next nextWrite jump jumpWrite store slow miss =
      (resultOf .generated d pc x pages k).elim next nextWrite jump jumpWrite store slow miss := by
  cases d <;> simp only [resultOf, execOf, generatedExec] <;> (try simp_gen) <;>
    first | exact next_elim | exact jump_elim | exact store_elim _ | rfl

theorem generated_result_miss (d : DI) (pc : UInt32) (x : Regs) (pages : Pages) (k : K) :
    resultOf .generated d pc x pages k = .miss ↔ d = .slow := by
  cases d <;> simp only [resultOf, execOf, generatedExec, reduceCtorEq, iff_false] <;> (try simp_gen) <;>
    first | exact (next_kind _ rfl).1 | exact (jump_kind _ rfl).1 | exact store_kind _ |
      exact ⟨fun _ => rfl, fun _ => rfl⟩

theorem generated_store_ok (d : DI) (pc : UInt32) (x : Regs) (pages : Pages) (k : K)
    (pages' : Pages) (ea : UInt32)
    (h : resultOf .generated d pc x pages k = .store pages' ea) (hp : PagesOK pages) :
    PagesOK pages' ∧ ∀ y, y / 4 ≠ ea.toNat / 4 → viewMem pages' y = viewMem pages y := by
  cases d
  case sb a b imm =>
    simp only [resultOf, execOf, generatedExec] at h
    unfold gen_SB at h
    by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 0 = true <;>
      simp only [hr, CS.regs, Bool.cond_false, Bool.false_eq_true, ↓reduceIte, retStore, reduceCtorEq,
        ExecResult.store.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    exact wr8_word_ok _ hp _ _
  case sh a b imm =>
    simp only [resultOf, execOf, generatedExec] at h
    unfold gen_SH at h
    by_cases ha : ((rget x (regIdx a.val) + imm) % 2 == 0) = true
    · by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 1 = true <;>
        simp only [ha, hr, CS.regs, Bool.cond_false, Bool.not_true, Bool.false_eq_true, ↓reduceIte, retStore,
          reduceCtorEq, ExecResult.store.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      exact wr16_word_ok _ hp _ _ _ hr
    · simp only [ha, CS.regs, Bool.cond_false, Bool.not_false, ↓reduceIte, retStore, reduceCtorEq] at h
  case sw a b imm =>
    simp only [resultOf, execOf, generatedExec] at h
    unfold gen_SW at h
    by_cases ha : ((rget x (regIdx a.val) + imm) % 4 == 0) = true
    · by_cases hr : ramOK k (rget x (regIdx a.val) + imm) 3 = true <;>
        simp only [ha, hr, CS.regs, Bool.cond_false, Bool.not_true, Bool.false_eq_true, ↓reduceIte, retStore,
          reduceCtorEq, ExecResult.store.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      exact wr32_word_ok _ hp _ _ _ hr
    · simp only [ha, CS.regs, Bool.cond_false, Bool.not_false, ↓reduceIte, retStore, reduceCtorEq] at h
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
  store_ok d pc x pages k pages' ea h hp := generated_store_ok d pc x pages k pages' ea h hp
  step_spec m h := by
    rw [stepOf_generated]
    exact genStepF_spec m h

end LIFTRVSail.Instruction_Code
