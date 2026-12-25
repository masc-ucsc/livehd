/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: the engines over the hand-written arms folded to the profile's `misa`

The decoder and the jump check read `misa`: the decoder decodes M only when `misa.M` is on
(`fastDecode … (k.misa &&& 0x1000 != 0)`), and the jump check lets a target with bit 1 set go only when
`misa.C` is on (`jumpOK`). Every engine reads it from `K` at every step, a load and a test.

Route 1's profile is RV32IMC (`ISA_Profile.lean`: `rv32imc`): `misa` is `profileMisa` (`0x40001104`:
MXL 1, I, M, C) at reset (`init_misa`), and only a CSR write on the slow path can change it. This
module gives each of the three engines over the hand-written arms (`fast`, `fast+cache`, `fast+block`) a loop
compiled for that value:
- the step with the decoder and the instruction code reading `misa` from `mi`, as `kd := k.withMisa mi`, and
  everything else from `k`: `Fast_Engine.stepFM` (the step dispatch's `stepF` is defined as it at
  `mi = k.misa`), and here `stepCFM` and `execBlockFM`, copies of the cache and block dispatches' compiled steps
  (`stepCF`, `execBlockF`) with `kd` passed to the instruction code, equal to them at `mi = k.misa`
  (`stepCFM_eq` by `rfl`, `execBlockFM_eq` by an induction over the same recursion). Called with the literal
  `profileMisa`, the compiler folds both reads (`kd` is read only through its fields, so it is never built);
- a loop that steps with them (`loopFP`, `loopCP`, `loopBP`), entered only when the state's `misa` is
  `profileMisa`, and left for the engine's own loop after any slow step that leaves another `misa` (a fast
  step never changes `K`: `stepFM_next_k`; so `misa` changes only on a slow step);
- the engine's run with that test at the start (`runFP`; `runCP` and `runBP`, which take it for the
  hand-written arms only and run the dispatch's own loop for the generated arms), equal to the engine's run
  (`run_eq_runFP`, `run_eq_runCP`, `run_eq_runBP`) as a `@[csimp]` theorem, so the compiled engines run these
  loops and every theorem about the engines holds of them with its statement unchanged. `Engine.lean`
  imports this module, so the engines' code is compiled after the theorems.

The three engines over the generated arms (`generated`, `generated+cache`, `generated+block`) keep their
unfolded loops: folded, they ran 2% to 6% slower on M0's workloads (0.98, 0.97 and 0.95 times the unfolded
loop, beyond the spread of the binary's placement). `runCP` and `runBP` decide by the code, a literal in each
engine (`Engine.lean`: `cacheDispatchEngine` and `blockDispatchEngine` are `@[inline]`), so the compiled
`generated+cache` and `generated+block` run `loopC .generated` and `loopB .generated`, and `generated` runs
`Generated_Engine.genRun` (no swap).

So a program that writes `misa` runs on: the step that writes it is a slow step, after which the folded
loop hands the state to the general loop. The counting loops (`runStats`, `lift_run stats`) keep the
general loop.

The proofs read only the steps' code (no instruction semantics), so this module imports no proof of the
route: it sits in the engines' import closure, which `fast_lockstep_test.sh` rebuilds on a mutant of
`Fast_Engine`. Kernel-only, gated in `LIFTRV32Sail/Audit.lean`.
-/
import LIFTRV32Sail.Cache_Dispatch.Step
import LIFTRV32Sail.Block_Dispatch.Step
import LIFTRV32Sail.ISA_Profile

namespace LIFTRV32Sail

/-- `misa` of a profile at reset, as Sail's `reset_misa` leaves it: MXL 1 (RV32), I, and M and C when the
profile enables them. -/
def Profile.misa (p : Profile) : UInt32 :=
  0x40000100 ||| (if p.ext.m then 0x1000 else 0) ||| (if p.ext.c then 4 else 0)

namespace Profile_Fold

open LIFT Fast_Engine Instruction_Code

/-- The `misa` the folded loops are compiled for: route 1's profile's, RV32IMC. -/
def profileMisa : UInt32 := rv32imc.misa

theorem profileMisa_eq : profileMisa = 0x40001104 := by decide

/-- `RV32_Arch_Model`'s start (Sail's reset) leaves `misa` at the profile's value. -/
theorem init_misa (entry : BitVec 32) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) :
    (RV32_Arch_Model.init entry tohost mem).csr.misa = profileMisa.toBitVec := by
  rw [profileMisa_eq]; rfl

/-! ## `fast`: the step dispatch over the hand-written arms -/

/-- A step that ends on `fin` keeps `k` (`fin` passes it through). -/
theorem fin_next_k {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : fin pc x pages minstret mcycle mtime mip cnt k = .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') :
    k' = k := by
  cases cnt
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm
  · exact (R.next.inj h).2.2.2.2.2.2.2.2.2.symm

/-- The slow path never ends in `next` (it ends in `nextS` or `stop`). -/
theorem slowF_ne_next {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K} :
    slowF pc x pages minstret mcycle mtime mip minc cnt k ≠ .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' := by
  unfold slowF
  split <;> intro h <;> cases h

theorem stepFM_eq (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) :
    stepFM k.misa pc x pages minstret mcycle mtime mip minc cnt k = stepF pc x pages minstret mcycle mtime mip minc cnt k :=
  rfl

/-- A step on the fast path keeps `K`: every arm that retires ends in `fin` with `k`, every other in the slow path. -/
theorem stepFM_next_k {mi pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64} {mip : UInt32}
    {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' : UInt64}
    {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepFM mi pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  unfold stepFM at h
  dsimp only at h
  split at h
  · generalize fastDecode (rd32 pages pc) ((k.withMisa mi).misa &&& 0x1000 != 0) = d at h
    cases d <;> dsimp only at h <;> (repeat' split at h) <;>
      first
      | exact fin_next_k h
      | exact absurd h slowF_ne_next
  · exact absurd h slowF_ne_next

theorem stepF_next_k {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64} {mip : UInt32}
    {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' : UInt64}
    {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : stepF pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k :=
  stepFM_next_k h

/-- **`fast`'s loop folded to the profile's `misa`**: `Fast_Engine.loop` with the step `stepFM profileMisa`; after a
slow step that leaves another `misa`, `Fast_Engine.loop` itself. -/
def loopFP (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match stepFM profileMisa pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => loopFP pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        if k.misa == profileMisa then loopFP pc x pages minstret mcycle mtime mip minc cnt k n
        else Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- From a state whose `misa` is the profile's, the folded loop is `Fast_Engine.loop`. -/
theorem loopFP_eq : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K), k.misa = profileMisa →
    loopFP pc x pages minstret mcycle mtime mip minc cnt k n =
      Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [loopFP, Fast_Engine.loop]
    split
    · rfl
    · have hs : stepFM profileMisa pc x pages minstret mcycle mtime mip minc cnt k =
          stepF pc x pages minstret mcycle mtime mip minc cnt k := by rw [← hk]; exact stepFM_eq ..
      rw [hs]
      generalize hr : stepF pc x pages minstret mcycle mtime mip minc cnt k = r
      cases r with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        have hk' := stepF_next_k hr
        subst hk'
        exact loopFP_eq n _ _ _ _ _ _ _ _ _ _ hk
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        split
        · exact loopFP_eq n _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)
        · rfl
      | stop => rfl

/-- `Fast_Engine.run` with the test of `misa` at the start: the folded loop when it is the profile's. -/
@[noinline] def runFP (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.misa == profileMisa then loopFP m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else Fast_Engine.loop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **`fast`'s run is the folded run**: the compiled `fast` engine runs `runFP`. -/
@[csimp] theorem run_eq_runFP : @Fast_Engine.run = @runFP := by
  funext m n
  unfold Fast_Engine.run runFP
  split
  · exact (loopFP_eq n _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
  · rfl

/-! ## The cache dispatch -/

section Dispatches

open LIFTRV Cache_Dispatch Block_Dispatch

/-- `Cache_Dispatch.stepCF` (the cache dispatch's compiled step) with the instruction code reading `misa` from
`mi` (`kd`); the miss (`missC`), the end of a step and the slow path keep `k`. -/
@[inline] def stepCFM (mi : UInt32) (code : CodeKnob) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : RC code :=
  let kd := k.withMisa mi
  if noIrq mip k && ramOK k pc 3 then
    let i := pageIdx pc
    if h : i < c.usize then
      let p := c.uget i (ar_lt h)
      let j := slotIdx pc
      if h2 : j < p.usize then
        execOf code (p.uget j (ar_lt h2)) pc x pages kd
          (finNext code pc x pages c minstret mcycle mtime mip cnt k)
          (fun rd v => finC code (pc + 4) (rset x rd v) pages c minstret mcycle mtime mip cnt k)
          (finJump code x pages c minstret mcycle mtime mip cnt k)
          (fun t rd v => finC code t (rset x rd v) pages c minstret mcycle mtime mip cnt k)
          (fun pages' ea => finC code (pc + 4) x pages' (cinval code c ea) minstret mcycle mtime mip cnt k)
          (fun _ => .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k))
          (fun _ => missC code pc x pages c minstret mcycle mtime mip minc cnt k)
      else missC code pc x pages c minstret mcycle mtime mip minc cnt k
    else missC code pc x pages c minstret mcycle mtime mip minc cnt k
  else .slow (slowF pc x pages minstret mcycle mtime mip minc cnt k)


theorem stepCFM_eq (code : CodeKnob) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) :
    stepCFM k.misa code pc x pages c minstret mcycle mtime mip minc cnt k =
      stepC code pc x pages c minstret mcycle mtime mip minc cnt k := by
  rw [stepC_eq_stepCF]; rfl

theorem stepCFM_of_eq {code : CodeKnob} {k : K} (hk : k.misa = profileMisa) (pc : UInt32) (x : Regs) (pages : Pages)
    (c : DC code) (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) :
    stepCFM profileMisa code pc x pages c minstret mcycle mtime mip minc cnt k =
      stepC code pc x pages c minstret mcycle mtime mip minc cnt k := by
  rw [← hk]; exact stepCFM_eq ..

/-- **The cache dispatch's loop folded to the profile's `misa`**: `Cache_Dispatch.loopC` with the step
`stepCFM profileMisa`; after a slow step that leaves another `misa`, `loopC` itself. -/
@[specialize code] def loopCP (code : CodeKnob) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    match stepCFM profileMisa code pc x pages c minstret mcycle mtime mip minc cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt => loopCP code pc x pages c minstret mcycle mtime mip minc cnt k n
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n)
      else if k.misa == profileMisa then loopCP code pc x pages #[] minstret mcycle mtime mip minc cnt k n
      else loopC code pc x pages #[] minstret mcycle mtime mip minc cnt k n
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

/-- From a state whose `misa` is the profile's, the folded loop is `loopC`. -/
theorem loopCP_eq (code : CodeKnob) : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K), k.misa = profileMisa →
    loopCP code pc x pages c minstret mcycle mtime mip minc cnt k n =
      loopC code pc x pages c minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, c, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [loopCP, loopC]
    rw [stepCFM_of_eq hk]
    generalize stepC code pc x pages c minstret mcycle mtime mip minc cnt k = res
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hk
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : k'.misa = profileMisa
          · simp only [hm, beq_self_eq_true, ↓reduceIte]
            exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, beq_iff_eq, ↓reduceIte]
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : k'.misa = profileMisa
          · simp only [hm, beq_self_eq_true, ↓reduceIte]
            exact loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, beq_iff_eq, ↓reduceIte]
      | stop => rfl

/-- `Cache_Dispatch.run` with the test of `misa` at the start for the hand-written arms: the folded loop when the
state's `misa` is the profile's. The generated arms run `loopC` (not folded). -/
@[inline] def runCP (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else match code with
    | .hand =>
      if m.k.misa == profileMisa then
        loopCP .hand m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
      else loopC .hand m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
    | .generated => loopC .generated m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **The cache dispatch's run is `runCP`**: the compiled `fast+cache` runs the folded loop, `generated+cache`
the cache dispatch's own loop. -/
@[csimp] theorem run_eq_runCP : @Cache_Dispatch.run = @runCP := by
  funext code m n
  unfold Cache_Dispatch.run runCP
  split
  · rfl
  · cases code with
    | hand =>
      dsimp only
      split
      · exact (loopCP_eq .hand n _ _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
      · rfl
    | generated => rfl

/-! ## The block dispatch -/

/-- `Block_Dispatch.execBlockF` (a run of blocks, compiled: the budget as a target slot) with the instruction code
reading `misa` from `mi` (`kd`, built in each instruction's step and read only through its fields); the recursion
keeps `k`. Specialized on `mi` as well as on the code, so the compiled run of blocks gets the literal `profileMisa`
and does not carry `mi` (specialized on the code alone, it carried `mi` as one more loop value). -/
@[specialize mi code] def execBlockFM (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) (p : Array (DecodedOf code))
    (lim : USize) (hl : lim ≤ p.usize) (j : USize) (pc : UInt32) (x : Regs) (pages : Pages) (q : UInt64)
    (hq : lim.toNat - j.toNat ≤ (budAt q j).toNat) : SR code :=
  let kd := k.withMisa mi
  if h : j < lim then
    match execI code (p.uget j (ar_lt (USize.lt_of_lt_of_le h hl))) pc x pages c kd with
    | .cont x pages => execBlockFM mi code k c p lim hl (j + 1) (pc + 4) x pages q (hq_cont h hq)
    | .jump t x =>
      let b' := budAt q j - 1
      if t &&& 3 == 0 then
        if t >>> 12 == pc >>> 12 then
          execBlockFM mi code k c p (limAt (pageEnd p) (slotIdx t) b')
            (USize.le_trans (limAt_le _ _ _) (pageEnd_le p)) (slotIdx t) t x pages ((slotIdx t).toUInt64 + b')
            (hq_tgt _ _ _)
        else withPage code c t (fun _ => ⟨t, x, pages, c, b'⟩)
          fun p e he => execBlockFM mi code k c p (limAt e (slotIdx t) b') (USize.le_trans (limAt_le _ _ _) he)
            (slotIdx t) t x pages ((slotIdx t).toUInt64 + b') (hq_tgt _ _ _)
      else ⟨t, x, pages, c, b'⟩
    | .exit pc x pages c => ⟨pc, x, pages, c, budAt q j - 1⟩
    | .slow => ⟨pc, x, pages, c, budAt q j⟩
  else ⟨pc, x, pages, c, budAt q j⟩
termination_by (budAt q j).toNat
decreasing_by
  · exact dec_cont h hq
  · exact dec_tgt h hq _
  · exact dec_tgt h hq _


@[inline] def enterBlockFM (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) (pc : UInt32) (x : Regs) (pages : Pages)
    (b : UInt64) : SR code :=
  if pc &&& 3 == 0 then
    withPage code c pc (fun _ => ⟨pc, x, pages, c, b⟩) fun p e he =>
      execBlockFM mi code k c p (limAt e (slotIdx pc) b) (USize.le_trans (limAt_le _ _ _) he) (slotIdx pc) pc x
        pages ((slotIdx pc).toUInt64 + b) (hq_tgt _ _ _)
  else ⟨pc, x, pages, c, b⟩


/-- `execBlockFM` is `execBlockF` with `k.withMisa mi`, from every target. -/
theorem execBlockFM_eq (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) : ∀ (n : Nat)
    (p : Array (DecodedOf code)) (lim : USize) (hl : lim ≤ p.usize) (j : USize) (pc : UInt32) (x : Regs)
    (pages : Pages) (q : UInt64) (hq : lim.toNat - j.toNat ≤ (budAt q j).toNat), (budAt q j).toNat = n →
      execBlockFM mi code k c p lim hl j pc x pages q hq =
        execBlockF code (k.withMisa mi) c p lim hl j pc x pages q hq := by
  intro n
  induction n using Nat.strongRecOn with
  | _ n ih =>
  intro p lim hl j pc x pages q hq hn
  unfold execBlockFM execBlockF
  dsimp only
  by_cases h : j < lim
  · simp only [h, ↓reduceDIte]
    generalize execI code (p.uget j (ar_lt (USize.lt_of_lt_of_le h hl))) pc x pages c (k.withMisa mi) = res
    cases res with
    | cont x' pages' => exact ih _ (hn ▸ dec_cont h hq) _ _ _ _ _ _ _ _ _ rfl
    | jump t x' =>
      dsimp only
      split
      · split
        · exact ih _ (hn ▸ dec_tgt h hq _) _ _ _ _ _ _ _ _ _ rfl
        · unfold withPage
          dsimp only
          split
          · exact ih _ (hn ▸ dec_tgt h hq _) _ _ _ _ _ _ _ _ _ rfl
          · rfl
      · rfl
    | exit pc' x' pages' c' => rfl
    | slow => rfl
  · simp only [h, ↓reduceDIte]

theorem enterBlockFM_eq (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) (pc : UInt32) (x : Regs)
    (pages : Pages) (b : UInt64) :
    enterBlockFM mi code k c pc x pages b = enterBlockF code (k.withMisa mi) c pc x pages b := by
  unfold enterBlockFM enterBlockF
  split
  · unfold withPage
    dsimp only
    split
    · exact execBlockFM_eq mi code k c _ _ _ _ _ _ _ _ _ _ rfl
    · rfl
  · rfl

theorem enterBlockFM_of_eq {code : CodeKnob} {k : K} (hk : k.misa = profileMisa) (c : DC code) (pc : UInt32)
    (x : Regs) (pages : Pages) (b : UInt64) :
    enterBlockFM profileMisa code k c pc x pages b = enterBlock code k c pc x pages b := by
  rw [enterBlockFM_eq, K.withMisa_of_eq hk, enterBlock_eq_enterBlockF]

/-- **The block dispatch's loop folded to the profile's `misa`**: `Block_Dispatch.loopB` with the runs of blocks
`enterBlockFM profileMisa` and the step `stepCFM profileMisa`; after a slow step that leaves another `misa`,
`loopB` itself. -/
@[specialize code] def loopBP (code : CodeKnob) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K) (n : Nat) :
    M × Fast_Engine.Stop × Nat :=
  match n with
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    let B := budget n mip mtime k
    let r := enterBlockFM profileMisa code k c pc x pages B
    let i := (B - r.b).toNat
    let C := adv k i ⟨minstret, mcycle, mtime, mip, minc, cnt⟩
    match stepCFM profileMisa code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k with
    | .next pc x pages c minstret mcycle mtime mip minc cnt =>
      loopBP code pc x pages c minstret mcycle mtime mip minc cnt k (n - i)
    | .slow (.next pc x pages minstret mcycle mtime mip minc cnt k)
    | .slow (.nextS pc x pages minstret mcycle mtime mip minc cnt k) =>
      if k.htif.done && n - i != 0 then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n - i)
      else if k.misa == profileMisa then loopBP code pc x pages #[] minstret mcycle mtime mip minc cnt k (n - i)
      else loopB code pc x pages #[] minstret mcycle mtime mip minc cnt k (n - i)
    | .slow (.stop pc x pages minstret mcycle mtime mip minc cnt k) =>
      (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n - i + 1)
termination_by n
decreasing_by all_goals omega

/-- From a state whose `misa` is the profile's, the folded loop is `loopB`. -/
theorem loopBP_eq (code : CodeKnob) : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Pages) (c : DC code)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : K), k.misa = profileMisa →
    loopBP code pc x pages c minstret mcycle mtime mip minc cnt k n =
      loopB code pc x pages c minstret mcycle mtime mip minc cnt k n := by
  intro n
  induction n using Nat.strongRecOn with
  | ind n ih =>
  intro pc x pages c minstret mcycle mtime mip minc cnt k hk
  cases n with
  | zero => rw [loopBP, loopB]
  | succ n =>
    rw [loopBP, loopB]
    rw [enterBlockFM_of_eq hk, stepCFM_of_eq hk]
    generalize enterBlock code k c pc x pages (budget n mip mtime k) = r
    generalize budget n mip mtime k = B
    generalize adv k (B - r.b).toNat ⟨minstret, mcycle, mtime, mip, minc, cnt⟩ = C
    generalize stepC code r.pc r.x r.pages r.c C.minstret C.mcycle C.mtime C.mip C.minc C.cnt k = res
    cases res with
    | next pc' x' pages' c' minstret' mcycle' mtime' mip' minc' cnt' =>
      exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ hk
    | slow r' =>
      cases r' with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : k'.misa = profileMisa
          · simp only [hm, beq_self_eq_true, ↓reduceIte]
            exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, beq_iff_eq, ↓reduceIte]
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        by_cases hd : (k'.htif.done && n - (B - r.b).toNat != 0) = true
        · simp only [hd, ↓reduceIte]
        · simp only [hd, Bool.false_eq_true, ↓reduceIte]
          by_cases hm : k'.misa = profileMisa
          · simp only [hm, beq_self_eq_true, ↓reduceIte]
            exact ih _ (by omega) _ _ _ _ _ _ _ _ _ _ _ hm
          · simp only [hm, beq_iff_eq, ↓reduceIte]
      | stop pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' => rfl

/-- `Block_Dispatch.run` with the test of `misa` at the start for the hand-written arms: the folded loop when the
state's `misa` is the profile's. The generated arms run `loopB` (not folded). -/
@[inline] def runBP (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else match code with
    | .hand =>
      if m.k.misa == profileMisa then
        loopBP .hand m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
      else loopB .hand m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
    | .generated => loopB .generated m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **The block dispatch's run is `runBP`**: the compiled `fast+block` runs the folded loop, `generated+block`
the block dispatch's own loop. -/
@[csimp] theorem run_eq_runBP : @Block_Dispatch.run = @runBP := by
  funext code m n
  unfold Block_Dispatch.run runBP
  split
  · rfl
  · cases code with
    | hand =>
      dsimp only
      split
      · exact (loopBP_eq .hand n _ _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
      · rfl
    | generated => rfl

end Dispatches

end Profile_Fold

end LIFTRV32Sail
