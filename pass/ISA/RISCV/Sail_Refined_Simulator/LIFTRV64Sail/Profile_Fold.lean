/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the engines folded to Bare translation and the profile's `misa`

Every step of the six knob engines reads four fields of `K.hot` that rarely change: the translation flags
`bareF` and `bareD` (fetches and data accesses are not translated: Machine mode with no `mstatus.MPRV`, or `satp`
Bare) and misa's M and C bits (`misaM`: the decoder decodes M; `misaC`: a jump to a 2-aligned target does not
fault). Each translation (`xlF`, `xlR`, `xlW`, `Fast_Engine/State.lean`) is a test of a flag with the software TLB's
lookup on the other side, so the compiled loops keep the TLB's arrays live and test a flag at every fetch, load and
store, even in Bare mode; `generated`'s loads also make their TLB fill's test (`wrCsrF`), whose two sides meet in a
join point that takes the compiled code's state as a heap record.

This module gives `fast`, `generated` and the cache dispatch (`fast+cache`, `generated+cache`) a loop compiled for
the values the profile runs with at reset in Machine mode:
- `foldK k` is `k` with those four fields set to `true` (`Hot.fold`); `foldOK k` says that `k` has them all `true`,
  and then `foldK k = k` (`foldK_eq`);
- the steps take the `K` they read apart from the `K` they pass on (`Fast_Engine.stepFK`,
  `Generated_Engine.genStepFK`, `Cache_Dispatch.stepCFK`): called with `foldK k`, the compiler reads the four fields
  as literals, so `xlF`, `xlR` and `xlW` are the identity, the TLB fill's test (`wrCsrF`) is the literal `true` and
  `generated`'s loads keep the compiled code's state in machine registers, and the decoder and the jump test have
  no misa test (`foldK k` is read only through its fields, so it is never built);
- a loop that steps with them (`loopFP`, `loopGP`, `loopCP`), entered only when `foldOK` holds, and left for the
  engine's own loop after any slow step that leaves it false (a fast step never changes `K`: `stepFK_next_k`,
  `genStepFK_next_k`; the cache's fast steps do not return a `K`);
- each engine's run with that test at the start (`runFP`, `runGP`, `runCP`), equal to the engine's run
  (`run_eq_runFP`, `genRun_eq_runGP`, `run_eq_runCP`) as a `@[csimp]` theorem, so the compiled engines run these
  loops and every theorem about the engines holds of them with its statement unchanged. `Engine.lean` imports this
  module, so the engines' code is compiled after the theorems.

The block dispatch is not folded: it translates only at a run's entry and at a jump to another page, and folded,
`fast+block` ran as fast as unfolded (0.92 to 1.06 times on M0's four loops) and `generated+block` 0.68 to 0.72 times
on count and crc (its compiled run of blocks passed each arm's result through a second jump table), although 1.45
times on sort (whose loads then build no record).

So a program that turns translation on, or writes `misa`, runs on: the step that does it is a slow step, after which
the folded loop hands the state to the engine's own loop. The counting loops (`runStats`, `lift_run64 stats`) keep the
engines' own loops.

The proofs read only the steps' code and the compiler's continuation lemma (`compileRunK_eq`), no instruction
semantics, so this module imports no proof of the route. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`.
-/
import LIFTRV64Sail.Generated_Engine.Step
import LIFTRV64Sail.Cache_Dispatch.Step

namespace LIFTRV64Sail.Profile_Fold

open LIFT LIFTRV LIFTRV64Sail.Fast_Engine LIFTRV32Sail.Fast_Engine LIFTRV64Sail.Instruction_Code

/-! ## The fold -/

/-- `h` with fetches and data accesses untranslated and misa's M and C on. -/
@[inline] def Hot.fold (h : Hot) : Hot := { h with bareF := true, bareD := true, misaM := true, misaC := true }

/-- `k` with its fast fields folded (`Hot.fold`). -/
@[inline] def foldK (k : K) : K := { k with hot := Hot.fold k.hot }

/-- `k`'s fast fields are the folded ones: no translation, M and C on. -/
@[inline] def foldOK (k : K) : Bool := k.hot.bareF && k.hot.bareD && k.hot.misaM && k.hot.misaC

/-- When `foldOK k`, the folded `k` is `k`. -/
theorem foldK_eq {k : K} (hk : foldOK k = true) : foldK k = k := by
  rcases k with ⟨a, ⟨mie, irqOff, mincB, mcycB, mtimecmp, misaC, misaM, misaA, hlo, hhi, done, bareF, bareD, tags, pas, sp⟩⟩
  simp only [foldOK, Bool.and_eq_true] at hk
  obtain ⟨⟨⟨h1, h2⟩, h3⟩, h4⟩ := hk
  subst h1 h2 h3 h4
  rfl

/-! ## `fast` -/

/-- A step that ends on `fin` keeps `k` (`fin` passes it through). -/
theorem fin_next_k {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64} {cnt : Bool} {k : K}
    {pc' : UInt64} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' mip' : UInt64} {minc' cnt' : Bool} {k' : K}
    (h : fin pc x pages minstret mcycle mtime mip cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  unfold fin at h
  cases cnt
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm

/-- The slow path never ends in `next` (it ends in `nextS`). -/
theorem slowF_ne_next {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64} {minc cnt : Bool}
    {k : K} {pc' : UInt64} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' mip' : UInt64} {minc' cnt' : Bool}
    {k' : K} :
    slowF pc x pages minstret mcycle mtime mip minc cnt k ≠ .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' := by
  unfold slowF
  intro h; cases h

/-- A step of `fast` on the fast path keeps `K`: every arm that retires ends in `fin` with `k`, every other in the
slow path. -/
theorem stepFK_next_k {kd : K} {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64}
    {minc cnt : Bool} {k : K} {pc' : UInt64} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' mip' : UInt64}
    {minc' cnt' : Bool} {k' : K}
    (h : stepFK kd pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  unfold stepFK at h
  dsimp only at h
  split at h
  · split at h
    · generalize fastDecode _ _ = d at h
      cases d <;> dsimp only at h <;> (repeat' split at h) <;>
        first
        | exact fin_next_k h
        | exact absurd h slowF_ne_next
    · exact absurd h slowF_ne_next
  · exact absurd h slowF_ne_next

/-- **`fast`'s loop folded**: `Fast_Engine.loop` with the step `stepFK (foldK k)`; after a slow step that leaves
`foldOK` false, `Fast_Engine.loop` itself. -/
def loopFP (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) :
    Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match stepFK (foldK k) pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loopFP pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        if foldOK k then loopFP pc x pages minstret mcycle mtime mip minc cnt k n
        else Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n

/-- From a state with `foldOK`, the folded loop is `Fast_Engine.loop`. -/
theorem loopFP_eq : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K), foldOK k = true →
    loopFP pc x pages minstret mcycle mtime mip minc cnt k n =
      Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [loopFP, Fast_Engine.loop]
    split
    · rfl
    · have hs : stepFK (foldK k) pc x pages minstret mcycle mtime mip minc cnt k =
          stepF pc x pages minstret mcycle mtime mip minc cnt k := by rw [foldK_eq hk]; rfl
      rw [hs]
      generalize hr : stepF pc x pages minstret mcycle mtime mip minc cnt k = r
      cases r with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        have hk' := stepFK_next_k hr
        subst hk'
        exact loopFP_eq n _ _ _ _ _ _ _ _ _ _ hk
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        split
        · exact loopFP_eq n _ _ _ _ _ _ _ _ _ _ ‹_›
        · rfl

/-- `Fast_Engine.run` with the test of `foldOK` at the start: the folded loop when it holds. -/
@[noinline] def runFP (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if foldOK m.k then loopFP m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else Fast_Engine.loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **`fast`'s run is the folded run**: the compiled `fast` engine runs `runFP`. -/
@[csimp] theorem run_eq_runFP : @Fast_Engine.run = @runFP := by
  funext m n
  unfold Fast_Engine.run runFP
  split
  · exact (loopFP_eq n _ _ _ _ _ _ _ _ _ _ ‹_›).symm
  · rfl

/-! ## `generated` -/

open Generated_Engine in
/-- A step of `generated` on the fast path keeps `K`: a generated function ends in its continuation (the step's
`done` or `doneR`, both `fin` with `k`) or in the slow path (`compileRunK_eq`). -/
theorem genStepFK_next_k {kd : K} {pc : UInt64} {x : Regs} {pages : Pages} {minstret mcycle mtime mip : UInt64}
    {minc cnt : Bool} {k : K} {pc' : UInt64} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' mip' : UInt64}
    {minc' cnt' : Bool} {k' : K}
    (h : genStepFK kd pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  unfold genStepFK at h
  dsimp only at h
  split at h
  · split at h
    · generalize fastDecode _ _ = d at h
      cases d <;>
        simp only [gen_LUI.eq, gen_AUIPC.eq, gen_JAL.eq, gen_JALR.eq, gen_BEQ.eq, gen_BNE.eq, gen_BLT.eq,
          gen_BGE.eq, gen_BLTU.eq, gen_BGEU.eq, gen_LB.eq, gen_LH.eq, gen_LW.eq, gen_LD.eq, gen_LBU.eq, gen_LHU.eq,
          gen_LWU.eq, gen_SB.eq, gen_SH.eq, gen_SW.eq, gen_SD.eq, gen_ADDI.eq, gen_SLTI.eq, gen_SLTIU.eq,
          gen_XORI.eq, gen_ORI.eq, gen_ANDI.eq, gen_SLLI.eq, gen_SRLI.eq, gen_SRAI.eq, gen_ADD.eq, gen_SUB.eq,
          gen_SLL.eq, gen_SLT.eq, gen_SLTU.eq, gen_XOR.eq, gen_SRL.eq, gen_SRA.eq, gen_OR.eq, gen_AND.eq,
          gen_ADDIW.eq, gen_SLLIW.eq, gen_SRLIW.eq, gen_SRAIW.eq, gen_ADDW.eq, gen_SUBW.eq, gen_SLLW.eq,
          gen_SRLW.eq, gen_SRAW.eq, gen_FENCE.eq, gen_MUL.eq, gen_MULH.eq, gen_MULHSU.eq, gen_MULHU.eq,
          gen_DIV.eq, gen_DIVU.eq, gen_REM.eq, gen_REMU.eq, gen_MULW.eq, gen_DIVW.eq, gen_DIVUW.eq, gen_REMW.eq,
          gen_REMUW.eq, LIFT.ISem.compileRunK_eq] at h <;>
        (repeat' split at h) <;>
        first
        | exact absurd h slowF_ne_next
        | exact fin_next_k h
        | (unfold retK at h
           split at h <;> (try simp only [Bool.cond_eq_ite] at h) <;> (try split at h) <;>
             first
             | exact fin_next_k h
             | exact absurd h slowF_ne_next)
    · exact absurd h slowF_ne_next
  · exact absurd h slowF_ne_next

open Generated_Engine in
/-- **`generated`'s loop folded**: `Generated_Engine.genLoop` with the step `genStepFK (foldK k)`; after a slow step
that leaves `foldOK` false, `genLoop` itself. -/
def loopGP (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) :
    Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.hot.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match genStepFK (foldK k) pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loopGP pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        if foldOK k then loopGP pc x pages minstret mcycle mtime mip minc cnt k n
        else genLoop pc x pages minstret mcycle mtime mip minc cnt k n

open Generated_Engine in
/-- From a state with `foldOK`, the folded loop is `genLoop`. -/
theorem loopGP_eq : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (minstret mcycle mtime mip : UInt64)
    (minc cnt : Bool) (k : K), foldOK k = true →
    loopGP pc x pages minstret mcycle mtime mip minc cnt k n = genLoop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [loopGP, genLoop]
    split
    · rfl
    · have hs : genStepFK (foldK k) pc x pages minstret mcycle mtime mip minc cnt k =
          genStepF pc x pages minstret mcycle mtime mip minc cnt k := by rw [foldK_eq hk]; rfl
      rw [hs]
      generalize hr : genStepF pc x pages minstret mcycle mtime mip minc cnt k = r
      cases r with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        have hk' := genStepFK_next_k hr
        subst hk'
        exact loopGP_eq n _ _ _ _ _ _ _ _ _ _ hk
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        split
        · exact loopGP_eq n _ _ _ _ _ _ _ _ _ _ ‹_›
        · rfl

open Generated_Engine in
/-- `Generated_Engine.genRun` with the test of `foldOK` at the start: the folded loop when it holds. -/
@[noinline] def runGP (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if foldOK m.k then loopGP m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **`generated`'s run is the folded run**: the compiled `generated` engine runs `runGP`. -/
@[csimp] theorem genRun_eq_runGP : @Generated_Engine.genRun = @runGP := by
  funext m n
  unfold Generated_Engine.genRun runGP
  split
  · exact (loopGP_eq n _ _ _ _ _ _ _ _ _ _ ‹_›).symm
  · rfl

/-! ## The cache dispatch -/

section Dispatches

open Cache_Dispatch

theorem stepCFK_of_eq {code : CodeKnob} {k : K} (hk : foldOK k = true) (pc : UInt64) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) :
    stepCFK (foldK k) code pc x pages c minstret mcycle mtime mip minc cnt k =
      stepC code pc x pages c minstret mcycle mtime mip minc cnt k := by
  rw [foldK_eq hk, stepC_eq_stepCF]; rfl

/-- **The cache dispatch's loop folded**: `Cache_Dispatch.loopC` with the step `stepCFK (foldK k)`; after a slow
step that leaves `foldOK` false, `loopC` itself. -/
@[specialize code] def loopCP (code : CodeKnob) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    match stepCFK (foldK k) code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt => loopCP code pc x pages c minstret mcycle mtime mip minc cnt k n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.hot.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n)
      else if foldOK k then loopCP code pc x pages #[] minstret mcycle mtime mip minc cnt k n
      else loopC code pc x pages #[] minstret mcycle mtime mip minc cnt k n

/-- From a state with `foldOK`, the folded loop is `loopC`. -/
theorem loopCP_eq (code : CodeKnob) : ∀ (n : Nat) (pc : UInt64) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime mip : UInt64) (minc cnt : Bool) (k : K), foldOK k = true →
    loopCP code pc x pages c minstret mcycle mtime mip minc cnt k n =
      loopC code pc x pages c minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, c, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [loopCP, loopC]
    rw [stepCFK_of_eq hk]
    generalize stepC code pc x pages c minstret mcycle mtime mip minc cnt k = res
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hk
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : foldOK k' = true
          · simp only [hm, ↓reduceIte]
            exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, Bool.false_eq_true, ↓reduceIte]
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.hot.done && n != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : foldOK k' = true
          · simp only [hm, ↓reduceIte]
            exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, Bool.false_eq_true, ↓reduceIte]

/-- `Cache_Dispatch.run` with the test of `foldOK` at the start: the folded loop when it holds. -/
@[inline] def runCP (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.hot.done && n != 0 then (m, .done, n)
  else if foldOK m.k then loopCP code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else loopC code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **The cache dispatch's run is `runCP`**: the compiled `fast+cache` and `generated+cache` run the folded loop. -/
@[csimp] theorem run_eq_runCP : @Cache_Dispatch.run = @runCP := by
  funext code m n
  unfold Cache_Dispatch.run runCP
  split
  · rfl
  · split
    · exact (loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ ‹_›).symm
    · rfl

end Dispatches

end LIFTRV64Sail.Profile_Fold
