/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: each engine's contract, and the selector's

Kernel-only, gated in `LIFTRV32Sail/Audit.lean`.

- `archRef_runN`: the reference's loop (`IsaRef.runN archRef`, LIFT's `runByStep` on `RV32_Arch_Model`'s driver
  step) is M2.3's `Fast_Engine.archRunN`.
- `fastEngine_sound`: `fast` has the contract (`IsaEngine.SoundWith archRef Fast_Arch_Proof.Inv`): its load is
  `archStart` on the view (M2.3's `view_init`), its run is `RV32_Arch_Model`'s driver loop on the view and
  keeps the invariant (M2.3's `step_view` and `loop_eq_runN`, through LIFT's `runByStep_view`), and
  its counting run `Fast_Engine.runStats` runs as `Fast_Engine.run` (`runStats_run`).
- `archEngine_sound`: `arch` has the contract, with no invariant: its load is `archStart` on the view (the empty
  page table's memory is the image's, `Arch_Engine.overlay_empty`), and its step is `RV32_Arch_Model`'s driver step
  on the view (`archStep_view`: its step `Arch_Engine.driverStepFP` is the driver step with the bytes of the store
  of the instruction it decoded, `Arch_Engine.driverStepFP_fst`; the fold of those bytes keeps the memory for every
  table and every step, `Arch_Engine.fold_mem`; and `compactX a = a`).
- `generatedEngine_sound` (milestone G3): `generated` has the contract, with `Fast_Engine`'s invariant: its step is
  `RV32_Arch_Model`'s driver step on the view (`Generated_Engine.genStep_view`, from the compiler's theorem, `semOf.sound` and
  the slow path's lemma, `Generated_Engine/Sound.lean`), its loop is `runByStep` on that step (`Generated_Engine.genLoop_eq`),
  and its counting run is its run (`Generated_Engine.genRunStats_run`).
- `cacheDispatchEngine_sound` (G4): the cache dispatch over any instruction code with the contract has the
  contract, with `Fast_Engine`'s invariant: its run is the step dispatch's (`Cache_Dispatch.run_eq`: M5b's
  simulation under `CacheOK`, stated once, `Cache_Dispatch/Sound.lean`), `runByStep` on the code's step,
  `RV32_Arch_Model`'s driver step on the view. `cachedEngine_sound` (milestone M5b) and `generatedCacheEngine_sound`
  are its instances at the hand-written and the generated arms; `cachedEngine_run`: `cached`'s run is
  `fast`'s, `generatedCacheEngine_run`: `generated+cache`'s is `generated`'s.
- `blockDispatchEngine_sound` (G4): the block dispatch over any code with the contract has the contract:
  its run is the cache dispatch's for every state (`Block_Dispatch.run_eq_cache`: a run of blocks is that
  many fast steps of the cache dispatch's loop, M5c's simulation stated once, `Block_Dispatch/Sound.lean`),
  so the step dispatch's. `blockEngine_sound` (milestone M5c) and `generatedBlockEngine_sound` are its
  instances; `blockEngine_run`: `block`'s run is `fast`'s, `generatedBlockEngine_run`: `generated+block`'s is
  `generated`'s.
- `knobEngine_sound` (G4): every engine the knobs compose (`knobEngine kn`, `Engine_Knobs.lean`) has the
  contract: `fast` and `generated` for the step dispatch, the cache and block dispatches' instances for the
  others; `knobEngine_load_inv`: its loaded state has the invariant.
- `fastEngine_run_view`, `archEngine_run_view`, `generatedEngine_run_view`, `cachedEngine_run_view`,
  `blockEngine_run_view`: each engine's run in the form of M2.3's `Fast_Engine.runN_view`:
  `(view (run s n).1, (run s n).2) = Fast_Engine.archRunN n (view s)`.
- `selectEngine_sound`, `selectEngine_run`: every engine the selector returns (`arch`, or a knob engine by
  its spelling) has the contract, and `lift_run engine:<name>` runs `RV32_Arch_Model`'s
  driver loop from `archStart`, assuming the loaded pages are well formed (`PagesOK`: the knob engines
  need it for their invariant, `arch` does not).
- `selectEngine_loaded`, `selectEngine_run_image`: the same with no assumption. The loader is proved
  (`Fast_Arch_Proof/Loader.lean`: `pagesOf_ok`), so every loaded state has its engine's invariant, and the
  start is `RV32_Arch_Model.init` on the image's memory (`archStart_image`, `imageMem`).
- `selectEngine_core_sound`: every engine the selector returns, as a core engine (`Sim.Engine_Core`, one
  step at a time), has the core's contract against `archRef.toEngineReference` and stops exactly as it
  does, from every loaded image.
-/
import LIFTRV32Sail.Engine
import LIFT.Engine_Core_Instance
import LIFTRV32Sail.Fast_Arch_Proof.ArchFast
import LIFTRV32Sail.Fast_Arch_Proof.Loader
import LIFTRV32Sail.Generated_Engine.Sound
import LIFTRV32Sail.Cached_Engine.Sound
import LIFTRV32Sail.Cache_Dispatch.Sound
import LIFTRV32Sail.Block_Engine.Sound
import LIFTRV32Sail.Block_Dispatch.Sound
import LIFTRV32Sail.Fast_Arch_Proof.Ckpt
import LIFTRV32Sail.Arch_Engine.Fold

namespace LIFTRV32Sail

open LIFT LIFTRV

/-! ## The reference -/

/-- The reference's loop is M2.3's `Fast_Engine.archRunN`. -/
theorem archRef_runN : ∀ (n : Nat) (s : RefState), archRef.runN n s = Fast_Engine.archRunN n s
  | 0, _ => rfl
  | n + 1, (a, c) => by
    simp only [IsaRef.runN, runByStep, Fast_Engine.archRunN, archRef]
    by_cases hd : a.htif.done = true
    · simp only [hd, ite_true]
    · simp only [hd]
      cases RV32_Arch_Model.driverStep a c with
      | none => rfl
      | some s' => exact archRef_runN n s'

/-! ## `fast` -/

/-- `Fast_Engine.runN` is LIFT's `runByStep` on `Fast_Engine.step`. -/
theorem Fast_Engine.runN_eq_runByStep : ∀ (n : Nat) (m : Fast_Engine.M),
    Fast_Engine.runN n m = runByStep Fast_Engine.step (fun m => m.k.htif.done) n m
  | 0, _ => rfl
  | n + 1, m => by
    simp only [Fast_Engine.runN, runByStep]
    split
    · rfl
    · cases Fast_Engine.step m with
      | none => rfl
      | some m' => exact Fast_Engine.runN_eq_runByStep n m'

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem Fast_Engine.loopStats_loop : ∀ (n : Nat) (pc : UInt32) (x : Regs) (pages : Fast_Engine.Pages)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : Fast_Engine.K) (slow : Nat),
    ((Fast_Engine.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).1,
      (Fast_Engine.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.1,
      (Fast_Engine.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      Fast_Engine.loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    simp only [Fast_Engine.loopStats, Fast_Engine.loop]
    split
    · rfl
    · cases Fast_Engine.stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k => exact Fast_Engine.loopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k => exact Fast_Engine.loopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | stop pc x pages minstret mcycle mtime mip minc cnt k => rfl

/-- `Fast_Engine.runStats` runs as `Fast_Engine.run`. -/
theorem Fast_Engine.runStats_run (m : Fast_Engine.M) (n : Nat) :
    ((Fast_Engine.runStats m n).1, (Fast_Engine.runStats m n).2.1, (Fast_Engine.runStats m n).2.2.1) = Fast_Engine.run m n :=
  Fast_Engine.loopStats_loop n _ _ _ _ _ _ _ _ _ _ 0

/-- **The knob engines' checkpoints** (`lift-ckpt v1`, milestone M6): their `save?` and `restore?` are
`Fast_Engine.Ckpt.save` and `restore`, and a restored checkpoint is the state saved
(`Fast_Arch_Proof.restore_save`), so the contract's `ckpt` field holds with that state. -/
theorem ckpt_fast_state {sv : Fast_Engine.M → ByteArray} {rs : ByteArray → Except String Fast_Engine.M}
    (hsv : some Fast_Engine.Ckpt.save = some sv) (hrs : some Fast_Engine.Ckpt.restore = some rs)
    (s : Fast_Engine.M) (hs : Fast_Arch_Proof.Inv s) :
    ∃ s', rs (sv s) = .ok s' ∧ Fast_Arch_Proof.Inv s' ∧ Fast_Engine.view s' = Fast_Engine.view s := by
  cases hsv; cases hrs
  exact ⟨s, Fast_Arch_Proof.restore_save s hs, hs, rfl⟩

/-- `fast`'s run is `Fast_Engine.runN`. -/
theorem fastEngine_run (m : Fast_Engine.M) (n : Nat) : fastEngine.run m n = Fast_Engine.runN n m :=
  Fast_Engine.loop_eq_runN n m

/-- **`fast` has the contract**, with `Fast_Engine`'s invariant (M2.3). -/
theorem fastEngine_sound : fastEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [fastEngine_run, Fast_Engine.runN_eq_runByStep]
    exact runByStep_view Fast_Engine.step (fun m => m.k.htif.done) Fast_Engine.view archRef Fast_Arch_Proof.Inv
      (fun m h => Fast_Engine.step_view m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Fast_Engine.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])).1 = Fast_Engine.run m n
    rw [← Fast_Engine.runStats_run m n]
  ckpt _ _ hsv hrs s hs := ckpt_fast_state hsv hrs s hs

/-- `fast`'s run in M2.3's form: `n` steps are `n` steps of `RV32_Arch_Model`'s driver loop on the view. -/
theorem fastEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (fastEngine.view (fastEngine.run m n).1, (fastEngine.run m n).2) =
      Fast_Engine.archRunN n (fastEngine.view m) := by
  rw [(fastEngine_sound.run m h n).2, archRef_runN]

/-- `fast`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem fastEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (fastEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## `arch` -/

/-- Compacting the registers changes nothing. -/
theorem compactX_eq (a : RV32_Arch_Model.Machine) : compactX a = a := by
  simp [compactX]

/-- `arch`'s loaded state stands for the reference's start: the empty page table's memory is the image's. -/
theorem archView_load (img : HDLProof.Run.Image) (tohost : Option Nat) :
    archView (archLoad img tohost) = archStart img tohost := by
  simp only [archView, archLoad, Arch_Engine.overlay_empty]

/-- **`archStep` is `RV32_Arch_Model`'s driver step on the view**, from every state: its step `driverStepFP` is the
driver step (`Arch_Engine.driverStepFP_fst`), the fold of the step's bytes keeps the memory (`Arch_Engine.fold_mem`)
and compacting the registers changes nothing (`compactX_eq`). -/
theorem archStep_view (s : ArchState) :
    (archStep s).map archView = RV32_Arch_Model.driverStep (archView s).1 (archView s).2 := by
  have hc : (archView s).2 = s.cnt := rfl
  have ha : (archView s).1.mem = Arch_Engine.overlay s.pages s.m.mem := rfl
  rw [hc, ← Arch_Engine.driverStepFP_fst]
  unfold archStep
  dsimp only
  generalize (archView s).1 = a at ha ⊢
  rcases hD : Arch_Engine.driverStepFP a s.cnt with ⟨_ | ⟨a', n'⟩, fp⟩
  · rfl
  · have hm := Arch_Engine.fold_mem s.pages s.m.mem a a' s.cnt n' fp ha hD
    show some (archView ⟨Arch_Engine.fold s.pages s.m.mem fp a', { compactX a' with mem := s.m.mem }, n'⟩) =
      some (a', n')
    simp only [archView, hm, compactX_eq]

/-- **`arch` has the contract**, with no invariant. -/
theorem archEngine_sound : archEngine.SoundWith archRef (fun _ => True) :=
  IsaEngine.ofStep_sound "arch" archLoad archStep (fun s => s.m.htif.done) archView archCommitLine archRef
    (fun _ => True) archView_load
    (fun s _ => ⟨fun _ _ => trivial, archStep_view s⟩) (fun _ => rfl)

/-- `arch`'s run in M2.3's form: it is `RV32_Arch_Model`'s driver loop. -/
theorem archEngine_run_view (s : ArchState) (n : Nat) :
    (archEngine.view (archEngine.run s n).1, (archEngine.run s n).2) = Fast_Engine.archRunN n (archEngine.view s) := by
  rw [(archEngine_sound.run s trivial n).2, archRef_runN]

/-! ## `generated` -/

/-- `generated`'s run is LIFT's `runByStep` on its step. -/
theorem generatedEngine_run (m : Fast_Engine.M) (n : Nat) :
    generatedEngine.run m n = runByStep Generated_Engine.genStep (fun m => m.k.htif.done) n m :=
  Generated_Engine.genLoop_eq n m

/-- **`generated` has the contract**, with `Fast_Engine`'s invariant. -/
theorem generatedEngine_sound : generatedEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [generatedEngine_run]
    exact runByStep_view Generated_Engine.genStep (fun m => m.k.htif.done) Fast_Engine.view archRef Fast_Arch_Proof.Inv
      (fun m h => Generated_Engine.genStep_view m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Generated_Engine.genRunStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("generated", n - left - slow), ("slow", slow)])).1 = Generated_Engine.genRun m n
    rw [← Generated_Engine.genRunStats_run m n]
  ckpt _ _ hsv hrs s hs := ckpt_fast_state hsv hrs s hs

/-- `generated`'s run in M2.3's form: `n` steps are `n` steps of `RV32_Arch_Model`'s driver loop on the view. -/
theorem generatedEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (generatedEngine.view (generatedEngine.run m n).1, (generatedEngine.run m n).2) = Fast_Engine.archRunN n (generatedEngine.view m) := by
  rw [(generatedEngine_sound.run m h n).2, archRef_runN]

/-- `generated`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem generatedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (generatedEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## The cache dispatch, for any code with the contract (milestone M5b; any code since G4) -/

/-- The cache dispatch's run is the step dispatch's, from every state with `Fast_Engine`'s invariant
(`Cache_Dispatch.run_eq`: the simulation under `CacheOK`), for every code with the contract. -/
theorem cacheDispatchEngine_run (code : Instruction_Code.CodeKnob)
    (hc : Instruction_Code.Contract code) (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (cacheDispatchEngine code).run m n = Step_Dispatch.run code m n :=
  Cache_Dispatch.run_eq hc m h n

/-- **The cache dispatch over any code with the contract has the engine contract**, with `Fast_Engine`'s
invariant: its run is the step dispatch's (`cacheDispatchEngine_run`), which is `runByStep` on the code's
step (`Step_Dispatch.run_eq_runByStep`), `RV32_Arch_Model`'s driver step on the view (`Step_Dispatch.step_view`). -/
theorem cacheDispatchEngine_sound (code : Instruction_Code.CodeKnob)
    (hc : Instruction_Code.Contract code) :
    (cacheDispatchEngine code).SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [cacheDispatchEngine_run code hc m h n, Step_Dispatch.run_eq_runByStep hc]
    exact runByStep_view (Step_Dispatch.step code) (fun m => m.k.htif.done) Fast_Engine.view archRef
      Fast_Arch_Proof.Inv (fun m h => Step_Dispatch.step_view hc m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Cache_Dispatch.runStats code m n with
      | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .cache⟩, n - left - slow), ("slow", slow)])).1 =
        Cache_Dispatch.run code m n
    rw [← Cache_Dispatch.runStats_run m n]
  ckpt _ _ hsv hrs s hs := ckpt_fast_state hsv hrs s hs

/-! ## `cached` (milestone M5b): the cache dispatch over the hand-written arms -/

/-- `cached`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant: the cache dispatch's run is
the step dispatch's (`Cache_Dispatch.run_eq`), which for the hand code is `Fast_Engine.run`
(`Step_Dispatch.run_hand`). -/
theorem cachedEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) : cachedEngine.run m n = fastEngine.run m n :=
  (Cache_Dispatch.run_eq Instruction_Code.handContract m h n).trans (Step_Dispatch.run_hand m n)

/-- **`cached` has the contract**, with `Fast_Engine`'s invariant: the cache dispatch's contract at the
hand-written arms' (`Instruction_Code.handContract`). -/
theorem cachedEngine_sound : cachedEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  cacheDispatchEngine_sound .hand Instruction_Code.handContract

/-- `cached`'s run in M2.3's form: `n` steps are `n` steps of `RV32_Arch_Model`'s driver loop on the view. -/
theorem cachedEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (cachedEngine.view (cachedEngine.run m n).1, (cachedEngine.run m n).2) = Fast_Engine.archRunN n (cachedEngine.view m) := by
  rw [(cachedEngine_sound.run m h n).2, archRef_runN]

/-- `cached`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem cachedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (cachedEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## `generated+cache` (G4): the cache dispatch over the generated arms -/

/-- `generated+cache`'s run is `generated`'s, from every state with `Fast_Engine`'s invariant: the cache
dispatch's run is the step dispatch's, which for the generated code is `Generated_Engine.genRun`
(`Step_Dispatch.run_generated`). -/
theorem generatedCacheEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    generatedCacheEngine.run m n = generatedEngine.run m n :=
  (Cache_Dispatch.run_eq Instruction_Code.generatedContract m h n).trans (Step_Dispatch.run_generated m n)

/-- **`generated+cache` has the contract**, with `Fast_Engine`'s invariant: the cache dispatch's contract at
the generated arms' (`Instruction_Code.generatedContract`). -/
theorem generatedCacheEngine_sound : generatedCacheEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  cacheDispatchEngine_sound .generated Instruction_Code.generatedContract

/-- `generated+cache`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem generatedCacheEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (generatedCacheEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## The block dispatch, for any code with the contract (milestone M5c; any code since G4) -/

/-- The block dispatch's run is the step dispatch's, from every state with `Fast_Engine`'s invariant
(`Block_Dispatch.run_eq`: a run of blocks is that many steps of the cache dispatch, whose run is the step
dispatch's), for every code with the contract. -/
theorem blockDispatchEngine_run (code : Instruction_Code.CodeKnob)
    (hc : Instruction_Code.Contract code) (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (blockDispatchEngine code).run m n = Step_Dispatch.run code m n :=
  Block_Dispatch.run_eq hc m h n

/-- **The block dispatch over any code with the contract has the engine contract**, with `Fast_Engine`'s
invariant: its run is the step dispatch's (`blockDispatchEngine_run`). -/
theorem blockDispatchEngine_sound (code : Instruction_Code.CodeKnob)
    (hc : Instruction_Code.Contract code) :
    (blockDispatchEngine code).SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [blockDispatchEngine_run code hc m h n, Step_Dispatch.run_eq_runByStep hc]
    exact runByStep_view (Step_Dispatch.step code) (fun m => m.k.htif.done) Fast_Engine.view archRef
      Fast_Arch_Proof.Inv (fun m h => Step_Dispatch.step_view hc m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Block_Dispatch.runStats code m n with
      | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .block⟩, n - left - slow), ("slow", slow)])).1 =
        Block_Dispatch.run code m n
    rw [← Block_Dispatch.runStats_run m n]
  ckpt _ _ hsv hrs s hs := ckpt_fast_state hsv hrs s hs

/-! ## `block` (milestone M5c): the block dispatch over the hand-written arms -/

/-- `block`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant: it is `cached`'s run
(`Block_Engine.run_eq_cache`, for every state), which is `fast`'s (`Cached_Engine.run_eq`). -/
theorem blockEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) : blockEngine.run m n = fastEngine.run m n :=
  Block_Engine.run_eq m h n

/-- **`block` has the contract**, with `Fast_Engine`'s invariant: the block dispatch's contract at the
hand-written arms' (`Instruction_Code.handContract`). -/
theorem blockEngine_sound : blockEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  blockDispatchEngine_sound .hand Instruction_Code.handContract

/-- `block`'s run in M2.3's form: `n` steps are `n` steps of `RV32_Arch_Model`'s driver loop on the view. -/
theorem blockEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (blockEngine.view (blockEngine.run m n).1, (blockEngine.run m n).2) = Fast_Engine.archRunN n (blockEngine.view m) := by
  rw [(blockEngine_sound.run m h n).2, archRef_runN]

/-- `block`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem blockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (blockEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## `generated+block` (G4): the block dispatch over the generated arms -/

/-- `generated+block`'s run is `generated`'s, from every state with `Fast_Engine`'s invariant. -/
theorem generatedBlockEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    generatedBlockEngine.run m n = generatedEngine.run m n :=
  (Block_Dispatch.run_eq Instruction_Code.generatedContract m h n).trans (Step_Dispatch.run_generated m n)

/-- **`generated+block` has the contract**, with `Fast_Engine`'s invariant: the block dispatch's contract at
the generated arms' (`Instruction_Code.generatedContract`). -/
theorem generatedBlockEngine_sound : generatedBlockEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  blockDispatchEngine_sound .generated Instruction_Code.generatedContract

/-- `generated+block`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem generatedBlockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (generatedBlockEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## The knob engine -/

/-- **Every engine the knobs compose has the contract**, with `Fast_Engine`'s invariant: the step dispatch's
engines are `fast` and `generated` (M2.3, G3); the cache and block dispatches have the contract over any
code with the instruction-code contract (`cacheDispatchEngine_sound`, `blockDispatchEngine_sound`), here at
the hand-written arms' and the generated arms' (`handContract`, `generatedContract`). -/
theorem knobEngine_sound : ∀ kn : Knobs, (knobEngine kn).SoundWith archRef Fast_Arch_Proof.Inv
  | ⟨.hand, .step⟩ => fastEngine_sound
  | ⟨.generated, .step⟩ => generatedEngine_sound
  | ⟨.hand, .cache⟩ => cachedEngine_sound
  | ⟨.generated, .cache⟩ => generatedCacheEngine_sound
  | ⟨.hand, .block⟩ => blockEngine_sound
  | ⟨.generated, .block⟩ => generatedBlockEngine_sound

/-- Every knob engine's loaded state is `Fast_Engine.load`'s, so it has the invariant when the loaded pages
are well formed. -/
theorem knobEngine_load_inv (kn : Knobs) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv ((knobEngine kn).load img tohost) := by
  rcases kn with ⟨_ | _, _ | _ | _⟩ <;> exact Fast_Engine.init_inv _ _ _ hp

/-! ## The selector -/

/-- **Every engine the selector returns has the contract**, and its loaded state has the invariant
when the loaded pages are well formed. -/
theorem selectEngine_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧
      ∀ img tohost, Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img) → Inv (b.engine.load img tohost) := by
  have hm := (select_mem h).1
  simp only [engines, List.mem_cons, List.mem_nil_iff, or_false] at hm
  rcases hm with rfl | rfl | rfl | rfl | rfl | rfl | rfl
  · exact ⟨_, knobEngine_sound ⟨.hand, .step⟩, knobEngine_load_inv ⟨.hand, .step⟩⟩
  · exact ⟨fun _ => True, archEngine_sound, fun _ _ _ => trivial⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .step⟩, knobEngine_load_inv ⟨.generated, .step⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.hand, .cache⟩, knobEngine_load_inv ⟨.hand, .cache⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .cache⟩, knobEngine_load_inv ⟨.generated, .cache⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.hand, .block⟩, knobEngine_load_inv ⟨.hand, .block⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .block⟩, knobEngine_load_inv ⟨.generated, .block⟩⟩

/-- **`lift_run engine:<name>`**: whatever engine the selector returns, its run from the loaded image
is `RV32_Arch_Model`'s driver loop from `archStart` (the plain run and the counting run alike), when the
loaded pages are well formed. -/
theorem selectEngine_run {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        Fast_Engine.archRunN n (archStart img tohost) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  refine ⟨?_, hs.stats _ _⟩
  rw [hs.run_load img tohost (hl img tohost hp) n]
  exact archRef_runN n _

/-! ## With the loader proved: no assumption -/

/-- The reference's start for an image is `RV32_Arch_Model.init` on the image's memory (`imageMem`: the last
segment's byte at each address below 2^32 that a segment covers, 0 elsewhere). -/
theorem archStart_image (img : HDLProof.Run.Image) (tohost : Option Nat) :
    archStart img tohost =
      (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) (Fast_Arch_Proof.imageMem img), 0) := by
  unfold archStart
  rw [Fast_Arch_Proof.viewMem_pagesOf]

/-- `fast`'s loaded state has its invariant, for every image. -/
theorem fastEngine_load_inv_image (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (fastEngine.load img tohost) :=
  Fast_Engine.load_inv img tohost

/-- **Every engine the selector returns has the contract, and its loaded state has the invariant**,
for every image (`selectEngine_sound` with the loader's assumption discharged). -/
theorem selectEngine_loaded {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧ ∀ img tohost, Inv (b.engine.load img tohost) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  exact ⟨Inv, hs, fun img tohost => hl img tohost (Fast_Arch_Proof.pagesOf_ok img)⟩

/-- **`lift_run engine:<name>`, from any image**: whatever engine the selector returns, its run from
the loaded image is `RV32_Arch_Model`'s driver loop from `RV32_Arch_Model.init` on the image's memory (the plain run and
the counting run alike). `selectEngine_run` with no assumption. -/
theorem selectEngine_run_image {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        Fast_Engine.archRunN n (RV32_Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
          (Fast_Arch_Proof.imageMem img), 0) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  rw [← archStart_image]
  exact selectEngine_run h img tohost (Fast_Arch_Proof.pagesOf_ok img) n

/-- **Every engine the selector returns, seen one step at a time as a core engine (`Sim.Engine_Core`), has
the core's contract against `archRef`, stops exactly as `archRef` does, and its loaded state has the
invariant**, for every image: what the lockstep harness (`Sim.lockstepLoop`) runs two of, and what
`Sim.Engine_Core.step_agree` needs. -/
theorem selectEngine_core_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.toEngineCore.SoundWith archRef.toEngineReference Inv ∧
      b.engine.toEngineCore.Halts_As archRef.toEngineReference Inv ∧
      ∀ img tohost, Inv (b.engine.toEngineCore.load (img, tohost)) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_loaded h
  exact ⟨Inv, hs.toEngineCore, hs.halts_as, fun img tohost => hl img tohost⟩

/-! ## No engine stops at a compressed instruction (milestone M4: C)

Before M4's C slice, `RV32_Arch_Model`'s driver step was `none` at a compressed instruction it did not model, and
every engine stopped there (`.unsupported`). `RV32_Arch_Model` now models them all (`Fast_Arch_Proof.driverStep_isSome`), so
its driver loop never stops `.unsupported`, and neither does any engine with the contract: `fast` and
`generated` run compressed instructions through their slow path, which is `RV32_Arch_Model`'s step. -/

/-- A loop of a step that never returns `none` never stops `.unsupported`. -/
theorem runByStep_ne_unsupported {α : Type} (step : α → Option α) (done : α → Bool)
    (hs : ∀ s, (step s).isSome = true) : ∀ (n : Nat) (s : α), (runByStep step done n s).2.1 ≠ .unsupported
  | 0, _ => by simp [runByStep]
  | n + 1, s => by
    unfold runByStep
    by_cases hd : done s = true
    · simp [hd]
    · simp only [hd, Bool.false_eq_true, ↓reduceIte]
      rcases h : step s with _ | s'
      · have := hs s; rw [h] at this; cases this
      · exact runByStep_ne_unsupported step done hs n s'

/-- `RV32_Arch_Model`'s driver loop never stops `.unsupported`. -/
theorem archRef_runN_ne_unsupported (n : Nat) (s : RefState) : (archRef.runN n s).2.1 ≠ .unsupported :=
  runByStep_ne_unsupported archRef.step archRef.done (fun s => Fast_Arch_Proof.driverStep_isSome s.1 s.2) n s

/-- **No engine with the contract stops `.unsupported`**, from any state with its invariant. -/
theorem engine_ne_unsupported {σ : Type} {E : Engine σ} {Inv : σ → Prop} (hE : E.SoundWith archRef Inv)
    (s : σ) (hs : Inv s) (n : Nat) : (E.run s n).2.1 ≠ .unsupported := by
  intro hu
  have h := congrArg (fun p => p.2.1) (hE.run s hs n).2
  simp only [hu] at h
  exact archRef_runN_ne_unsupported n _ h.symm

/-- **`lift_run engine:<name>` never stops `.unsupported`** (every compressed instruction runs), whatever
engine the selector returns, from any image. -/
theorem selectEngine_ne_unsupported {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.run (b.engine.load img tohost) n).2.1 ≠ .unsupported := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_loaded h
  exact engine_ne_unsupported hs _ (hl img tohost) n

/-- `fast` never stops `.unsupported` from a loaded image. -/
theorem fastEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (fastEngine.run (fastEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported fastEngine_sound _ (fastEngine_load_inv_image img tohost) n

/-- `generated` never stops `.unsupported` from a loaded image. -/
theorem generatedEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (generatedEngine.run (generatedEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported generatedEngine_sound _ (generatedEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

/-- `cached` never stops `.unsupported` from a loaded image. -/
theorem cachedEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (cachedEngine.run (cachedEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported cachedEngine_sound _ (cachedEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

/-- `generated+cache` never stops `.unsupported` from a loaded image. -/
theorem generatedCacheEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (generatedCacheEngine.run (generatedCacheEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported generatedCacheEngine_sound _
    (generatedCacheEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

/-- `generated+block` never stops `.unsupported` from a loaded image. -/
theorem generatedBlockEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (generatedBlockEngine.run (generatedBlockEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported generatedBlockEngine_sound _
    (generatedBlockEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

/-- `block` never stops `.unsupported` from a loaded image. -/
theorem blockEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (blockEngine.run (blockEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported blockEngine_sound _ (blockEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

end LIFTRV32Sail
