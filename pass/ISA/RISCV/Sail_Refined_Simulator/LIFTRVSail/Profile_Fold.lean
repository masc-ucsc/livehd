/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, LIFT-B: the engines folded to the profile's `misa`

The decoder and the jump check read `misa`: the decoder decodes M only when `misa.M` is on
(`fastDecode … (k.misa &&& 0x1000 != 0)`), the jump check lets a target with bit 1 set go only when
`misa.C` is on (`jumpOK`), and the generated code reads `misa` where the `ISem` terms do (the jumps'
alignment check). Every engine reads it from `K` at every step, a load and a test.

Route 1's profile is RV32IMC (`ISA_Profile.lean`: `rv32imc`): `misa` is `profileMisa` (`0x40001104`:
MXL 1, I, M, C) at reset (`init_misa`), and only a CSR write on the slow path can change it. This
module gives each of the six knob engines a loop compiled for that value:
- the step of each engine with the decoder and the instruction code reading `misa` from `mi`, as
  `kd := k.withMisa mi`, and everything else from `k`: `Fast_Engine.stepFM` and `Generated_Engine.genStepFM`
  (the step dispatch's `stepF` and `genStepF` are defined as them at `mi = k.misa`), and here `stepCFM` and
  `execBlockFM`, copies of the cache and block dispatches' compiled steps (`stepCF`, `execBlockF`) with `kd`
  passed to the instruction code, equal to them at `mi = k.misa` (`stepCFM_eq` by `rfl`, `execBlockFM_eq` by an
  induction over the same recursion). Called with the literal `profileMisa`, the compiler folds both reads (`kd`
  is read only through its fields, so it is never built);
- a loop that steps with them (`loopFP`, `genLoopFP`, `loopCP`, `loopBP`), entered only when the
  state's `misa` is `profileMisa`, and left for the engine's own loop after any slow step that leaves
  another `misa` (a fast step never changes `K`: `stepFM_next_k`, `genStepFM_next_k`; so `misa` changes only
  on a slow step);
- the engine's run with that test at the start (`runFP`, `genRunFP`, `runCP`, `runBP`), equal to the
  engine's run (`run_eq_runFP`, `genRun_eq_genRunFP`, `run_eq_runCP`, `run_eq_runBP`) as a `@[csimp]`
  theorem, so the compiled engines run the folded loops and every theorem about the engines holds of
  them with its statement unchanged. `Engine.lean` imports this module, so the engines' code is compiled
  after the theorems.

So a program that writes `misa` runs on: the step that writes it is a slow step, after which the folded
loop hands the state to the general loop. The counting loops (`runStats`, `lift_run stats`) keep the
general loop.

The proofs read only the steps' code (no instruction semantics), so this module imports no proof of the
route: it sits in the engines' import closure, which `fast_lockstep_test.sh` rebuilds on a mutant of
`Fast_Engine`. Kernel-only, gated in `LIFTRVSail/Audit.lean`.
-/
import LIFTRVSail.Generated_Engine.Step
import LIFTRVSail.Cache_Dispatch.Step
import LIFTRVSail.Block_Dispatch.Step
import LIFTRVSail.ISA_Profile

namespace LIFTRVSail

/-- `misa` of a profile at reset, as Sail's `reset_misa` leaves it: MXL 1 (RV32), I, and M and C when the
profile enables them. -/
def Profile.misa (p : Profile) : UInt32 :=
  0x40000100 ||| (if p.ext.m then 0x1000 else 0) ||| (if p.ext.c then 4 else 0)

namespace Profile_Fold

open LIFT Fast_Engine Instruction_Code

/-- The `misa` the folded loops are compiled for: route 1's profile's, RV32IMC. -/
def profileMisa : UInt32 := rv32imc.misa

theorem profileMisa_eq : profileMisa = 0x40001104 := by decide

/-- `Arch_Model`'s start (Sail's reset) leaves `misa` at the profile's value. -/
theorem init_misa (entry : BitVec 32) (tohost : Option (BitVec 64)) (mem : LIFT.Mem) :
    (Arch_Model.init entry tohost mem).csr.misa = profileMisa.toBitVec := by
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

/-! ## `generated`: the step dispatch over the generated arms -/

section Generated

open LIFT.ISem LIFTRV Generated_Engine

theorem genStepFM_eq (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) :
    genStepFM k.misa pc x pages minstret mcycle mtime mip minc cnt k =
      Generated_Engine.genStepF pc x pages minstret mcycle mtime mip minc cnt k :=
  rfl

/-- A generated function's arm that ends on the fast path ends in `fin` with `k`: the compiled code calls the
arm's continuation (`retK`: `fin` with `k`) or the slow path. -/
theorem armK_next_k {fm : List FForm} {Γ : List Ty} {t : Stmt isemSig Arch_Model.ExceptionType Γ} {env : REnv Γ}
    {c : M} {s : CS} {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64} {mip : UInt32}
    {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' : UInt64}
    {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : compileRunK fastIface R fm t env c s
      (retK (fun npc x pages => fin npc x pages minstret mcycle mtime mip cnt k)
        (fun npc x pages rd v => fin npc (rset x rd v) pages minstret mcycle mtime mip cnt k)
        (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k))
      (fun _ => slowF pc x pages minstret mcycle mtime mip minc cnt k) =
        .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  rw [compileRunK_eq] at h
  split at h
  · rename_i o s' _
    cases o
    · rcases s' with ⟨_, _, _, _ | _, _, _⟩ <;> exact fin_next_k h
    all_goals exact absurd h slowF_ne_next
  · exact absurd h slowF_ne_next

/-- A step of `generated` on the fast path keeps `K`. -/
theorem genStepFM_next_k {mi pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64}
    {mip : UInt32} {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages}
    {minstret' mcycle' mtime' : UInt64} {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : genStepFM mi pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k := by
  unfold genStepFM at h
  dsimp only at h
  split at h
  · generalize fastDecode (rd32 pages pc) ((k.withMisa mi).misa &&& 0x1000 != 0) = d at h
    cases d <;> first
      | exact absurd h slowF_ne_next
      | (simp only [
      gen_LUI.eq, gen_AUIPC.eq, gen_JAL.eq, gen_JALR.eq, gen_BEQ.eq, gen_BNE.eq, gen_BLT.eq, gen_BGE.eq,
      gen_BLTU.eq, gen_BGEU.eq, gen_LB.eq, gen_LH.eq, gen_LW.eq, gen_LBU.eq, gen_LHU.eq, gen_SB.eq,
      gen_SH.eq, gen_SW.eq, gen_ADDI.eq, gen_SLTI.eq, gen_SLTIU.eq, gen_XORI.eq, gen_ORI.eq, gen_ANDI.eq,
      gen_SLLI.eq, gen_SRLI.eq, gen_SRAI.eq, gen_ADD.eq, gen_SUB.eq, gen_SLL.eq, gen_SLT.eq, gen_SLTU.eq,
      gen_XOR.eq, gen_SRL.eq, gen_SRA.eq, gen_OR.eq, gen_AND.eq, gen_FENCE.eq, gen_MUL.eq, gen_MULH.eq,
      gen_MULHSU.eq, gen_MULHU.eq, gen_DIV.eq, gen_DIVU.eq, gen_REM.eq, gen_REMU.eq] at h
         exact armK_next_k h)
  · exact absurd h slowF_ne_next

theorem genStepF_next_k {pc : UInt32} {x : Regs} {pages : Pages} {minstret mcycle mtime : UInt64} {mip : UInt32}
    {minc cnt : Bool} {k : K} {pc' : UInt32} {x' : Regs} {pages' : Pages} {minstret' mcycle' mtime' : UInt64}
    {mip' : UInt32} {minc' cnt' : Bool} {k' : K}
    (h : Generated_Engine.genStepF pc x pages minstret mcycle mtime mip minc cnt k =
      .next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k') : k' = k :=
  genStepFM_next_k h

/-- **`generated`'s loop folded to the profile's `misa`** (as `loopFP`). -/
def genLoopFP (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64) (mip : UInt32)
    (minc cnt : Bool) (k : K) : Nat → M × Fast_Engine.Stop × Nat
  | 0 => (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .fuel, 0)
  | n + 1 =>
    if k.htif.done then (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .done, n + 1)
    else match genStepFM profileMisa pc x pages minstret mcycle mtime mip minc cnt k with
      | .next pc x pages minstret mcycle mtime mip minc cnt k => genLoopFP pc x pages minstret mcycle mtime mip minc cnt k n
      | .nextS pc x pages minstret mcycle mtime mip minc cnt k =>
        if k.misa == profileMisa then genLoopFP pc x pages minstret mcycle mtime mip minc cnt k n
        else Generated_Engine.genLoop pc x pages minstret mcycle mtime mip minc cnt k n
      | .stop pc x pages minstret mcycle mtime mip minc cnt k =>
        (⟨pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k⟩, .unsupported, n + 1)

theorem genLoopFP_eq : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Pages) (minstret mcycle mtime : UInt64)
    (mip : UInt32) (minc cnt : Bool) (k : K), k.misa = profileMisa →
    genLoopFP pc x pages minstret mcycle mtime mip minc cnt k n =
      Generated_Engine.genLoop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, hk => by
    simp only [genLoopFP, Generated_Engine.genLoop]
    split
    · rfl
    · have hs : genStepFM profileMisa pc x pages minstret mcycle mtime mip minc cnt k =
          Generated_Engine.genStepF pc x pages minstret mcycle mtime mip minc cnt k := by
        rw [← hk]; exact genStepFM_eq ..
      rw [hs]
      generalize hr : Generated_Engine.genStepF pc x pages minstret mcycle mtime mip minc cnt k = r
      cases r with
      | next pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        have hk' := genStepF_next_k hr
        subst hk'
        exact genLoopFP_eq n _ _ _ _ _ _ _ _ _ _ hk
      | nextS pc' x' pages' minstret' mcycle' mtime' mip' minc' cnt' k' =>
        dsimp only
        split
        · exact genLoopFP_eq n _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)
        · rfl
      | stop => rfl

/-- `Generated_Engine.genRun` with the test of `misa` at the start. -/
@[noinline] def genRunFP (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.misa == profileMisa then genLoopFP m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else Generated_Engine.genLoop m.pc m.x m.pages m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **`generated`'s run is the folded run.** -/
@[csimp] theorem genRun_eq_genRunFP : @Generated_Engine.genRun = @genRunFP := by
  funext m n
  unfold Generated_Engine.genRun genRunFP
  split
  · exact (genLoopFP_eq n _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
  · rfl

end Generated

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

/-- `Cache_Dispatch.run` with the test of `misa` at the start. -/
@[inline] def runCP (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else if m.k.misa == profileMisa then
    loopCP code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else loopC code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **The cache dispatch's run is the folded run**: the compiled `fast+cache` and `generated+cache` run `runCP`. -/
@[csimp] theorem run_eq_runCP : @Cache_Dispatch.run = @runCP := by
  funext code m n
  unfold Cache_Dispatch.run runCP
  split
  · rfl
  · split
    · exact (loopCP_eq code n _ _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
    · rfl

/-! ## The block dispatch -/

/-- `Block_Dispatch.execBlockF` (a run of blocks, compiled) with the instruction code reading `misa` from `mi`
(`kd`, built in each instruction's step and read only through its fields); the recursion keeps `k`. -/
@[specialize code] def execBlockFM (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) (p : Array (DecodedOf code)) (e : USize)
    (he : e ≤ p.usize) (lim : USize) (hl : lim ≤ e) (j : USize) (pc : UInt32) (x : Regs) (pages : Pages)
    (r : UInt64) : SR code :=
  let kd := k.withMisa mi
  if h : j < lim then
    match execI code (p.uget j (lt_of_lt_pageEnd (USize.lt_of_lt_of_le h hl) he)) pc x pages c kd with
    | .cont x pages => execBlockFM mi code k c p e he lim hl (j + 1) (pc + 4) x pages r
    | .jump t x =>
      let b' := r + (lim - j - 1).toUInt64
      if t &&& 3 == 0 then
        if t >>> 12 == pc >>> 12 then
          execBlockFM mi code k c p e he (limOf e (slotIdx t) b').1 (limOf_le e _ b') (slotIdx t) t x pages
            (limOf e (slotIdx t) b').2
        else withPage code c t (fun _ => ⟨t, x, pages, c, b'⟩)
          fun p e he => execBlockFM mi code k c p e he (limOf e (slotIdx t) b').1 (limOf_le e _ b') (slotIdx t) t x
            pages (limOf e (slotIdx t) b').2
      else ⟨t, x, pages, c, b'⟩
    | .exit pc x pages c => ⟨pc, x, pages, c, r + (lim - j - 1).toUInt64⟩
    | .slow => ⟨pc, x, pages, c, r + (lim - j).toUInt64⟩
  else ⟨pc, x, pages, c, r⟩
termination_by r.toNat + (lim.toNat - j.toNat)
decreasing_by
  · exact dec_cont h
  · exact dec_jump h _ _
  · exact dec_jump h _ _


@[inline] def enterBlockFM (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) (pc : UInt32) (x : Regs) (pages : Pages)
    (b : UInt64) : SR code :=
  if pc &&& 3 == 0 then
    withPage code c pc (fun _ => ⟨pc, x, pages, c, b⟩) fun p e he =>
      execBlockFM mi code k c p e he (limOf e (slotIdx pc) b).1 (limOf_le e _ b) (slotIdx pc) pc x pages
        (limOf e (slotIdx pc) b).2
  else ⟨pc, x, pages, c, b⟩


/-- `execBlockFM` is `execBlockF` with `k.withMisa mi`, from every split of the budget. -/
theorem execBlockFM_eq (mi : UInt32) (code : CodeKnob) (k : K) (c : DC code) : ∀ (n : Nat)
    (p : Array (DecodedOf code)) (e : USize) (he : e ≤ p.usize) (lim : USize) (hl : lim ≤ e) (j : USize)
    (pc : UInt32) (x : Regs) (pages : Pages) (r : UInt64), r.toNat + (lim.toNat - j.toNat) = n →
      execBlockFM mi code k c p e he lim hl j pc x pages r =
        execBlockF code (k.withMisa mi) c p e he lim hl j pc x pages r := by
  intro n
  induction n using Nat.strongRecOn with
  | _ n ih =>
  intro p e he lim hl j pc x pages r hn
  unfold execBlockFM execBlockF
  dsimp only
  by_cases h : j < lim
  · simp only [h, ↓reduceDIte]
    generalize execI code (p.uget j (lt_of_lt_pageEnd (USize.lt_of_lt_of_le h hl) he)) pc x pages c
      (k.withMisa mi) = res
    cases res with
    | cont x' pages' => exact ih _ (hn ▸ dec_cont h) _ _ _ _ _ _ _ _ _ _ rfl
    | jump t x' =>
      dsimp only
      split
      · split
        · exact ih _ (hn ▸ dec_jump h _ _) _ _ _ _ _ _ _ _ _ _ rfl
        · unfold withPage
          dsimp only
          split
          · exact ih _ (hn ▸ dec_jump h _ _) _ _ _ _ _ _ _ _ _ _ rfl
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
    · exact execBlockFM_eq mi code k c _ _ _ _ _ _ _ _ _ _ _ rfl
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

/-- `Block_Dispatch.run` with the test of `misa` at the start. -/
@[inline] def runBP (code : CodeKnob) (m : M) (n : Nat) : M × Fast_Engine.Stop × Nat :=
  if m.k.htif.done && n != 0 then (m, .done, n)
  else if m.k.misa == profileMisa then
    loopBP code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n
  else loopB code m.pc m.x m.pages #[] m.minstret m.mcycle m.mtime m.mip m.minc m.cnt m.k n

/-- **The block dispatch's run is the folded run**: the compiled `fast+block` and `generated+block` run `runBP`. -/
@[csimp] theorem run_eq_runBP : @Block_Dispatch.run = @runBP := by
  funext code m n
  unfold Block_Dispatch.run runBP
  split
  · rfl
  · split
    · exact (loopBP_eq code n _ _ _ _ _ _ _ _ _ _ _ (beq_iff_eq.mp ‹_›)).symm
    · rfl

end Dispatches

end Profile_Fold

end LIFTRVSail
