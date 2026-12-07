/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: each engine's contract, and the selector's

Kernel-only, gated in `LIFTRVSail/Audit.lean`.

- `archRef_runN`: the reference's loop (`IsaRef.runN archRef`, LIFT's `runByStep` on `Arch_Model`'s driver
  step) is M2.3's `Fast_Engine.archRunN`.
- `fastEngine_sound`: `fast` has the contract (`IsaEngine.SoundWith archRef Fast_Arch_Proof.Inv`): its load is
  `archStart` on the view (M2.3's `view_init`), its run is `Arch_Model`'s driver loop on the view and
  keeps the invariant (M2.3's `step_view` and `loop_eq_runN`, through LIFT's `runByStep_view`), and
  its counting run `Fast_Engine.runStats` runs as `Fast_Engine.run` (`runStats_run`).
- `archEngine_sound`: `arch` has the contract, with no invariant: `Arch_Model`'s step is the reference's
  step, and `compactX a = a`.
- `generatedEngine_sound` (milestone G3): `generated` has the contract, with `Fast_Engine`'s invariant: its step is
  `Arch_Model`'s driver step on the view (`Generated_Engine.genStep_view`, from the compiler's theorem, `semOf.sound` and
  the slow path's lemma, `Generated_Engine/Sound.lean`), its loop is `runByStep` on that step (`Generated_Engine.genLoop_eq`),
  and its counting run is its run (`Generated_Engine.genRunStats_run`).
- `cachedEngine_sound` (milestone M5b): `cached` has the contract, with `Fast_Engine`'s invariant: its run is
  `fast`'s (`cachedEngine_run`, from `Cached_Engine.run_eq`: a simulation against `Fast_Engine.stepF` under `CacheOK`,
  `Cached_Engine/Sound.lean`), so `fastEngine_sound` gives the rest.
- `blockEngine_sound` (milestone M5c): `block` has the contract, with `Fast_Engine`'s invariant: its run is
  `cached`'s for every state (`Block_Engine.run_eq_cache`: a run of blocks is that many fast steps of
  `cached`'s loop, `Block_Engine/Sound.lean`), so `fast`'s (`blockEngine_run`, with `Cached_Engine.run_eq`), and
  `fastEngine_sound` gives the rest.
- `fastEngine_run_view`, `archEngine_run_view`, `generatedEngine_run_view`, `cachedEngine_run_view`,
  `blockEngine_run_view`: each engine's run in the form of M2.3's `Fast_Engine.runN_view`:
  `(view (run s n).1, (run s n).2) = Fast_Engine.archRunN n (view s)`.
- `selectEngine_sound`, `selectEngine_run`: every engine the selector returns has the contract, and
  `lift_run engine:<name>` runs `Arch_Model`'s driver loop from `archStart`, assuming the loaded pages are
  well formed (`PagesOK`: `fast`, `generated`, `cached` and `block` need it for their invariant, `arch` does
  not).
- `selectEngine_loaded`, `selectEngine_run_image`: the same with no assumption. The loader is proved
  (`Fast_Arch_Proof/Loader.lean`: `pagesOf_ok`), so every loaded state has its engine's invariant, and the
  start is `Arch_Model.init` on the image's memory (`archStart_image`, `imageMem`).
-/
import LIFTRVSail.Engine
import LIFTRVSail.Fast_Arch_Proof.ArchFast
import LIFTRVSail.Fast_Arch_Proof.Loader
import LIFTRVSail.Generated_Engine.Sound
import LIFTRVSail.Cached_Engine.Sound
import LIFTRVSail.Block_Engine.Sound

namespace LIFTRVSail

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
      cases Arch_Model.driverStep a c with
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
theorem Fast_Engine.loopStats_loop : ∀ (n : Nat) (pc : UInt32) (x : Array UInt32) (pages : Fast_Engine.Pages)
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
  ckpt _ _ h := by simp [fastEngine] at h

/-- `fast`'s run in M2.3's form: `n` steps are `n` steps of `Arch_Model`'s driver loop on the view. -/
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
theorem compactX_eq (a : Arch_Model.Machine) : compactX a = a := by
  simp [compactX]

/-- `archStep` is `Arch_Model`'s driver step. -/
theorem archStep_eq (s : RefState) : archStep s = Arch_Model.driverStep s.1 s.2 := by
  simp only [archStep, compactX_eq]
  cases Arch_Model.driverStep s.1 s.2 <;> rfl

/-- **`arch` has the contract**, with no invariant. -/
theorem archEngine_sound : archEngine.SoundWith archRef (fun _ => True) :=
  IsaEngine.ofStep_sound "arch" archStart archStep (fun s => s.1.htif.done) id archCommitLine archRef
    (fun _ => True) (fun _ _ => rfl)
    (fun s _ => ⟨fun _ _ => trivial, by simp only [Option.map_id, id_eq]; exact archStep_eq s⟩) (fun _ => rfl)

/-- `arch`'s run in M2.3's form: it is `Arch_Model`'s driver loop. -/
theorem archEngine_run_view (s : RefState) (n : Nat) :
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
  ckpt _ _ h := by simp [generatedEngine] at h

/-- `generated`'s run in M2.3's form: `n` steps are `n` steps of `Arch_Model`'s driver loop on the view. -/
theorem generatedEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (generatedEngine.view (generatedEngine.run m n).1, (generatedEngine.run m n).2) = Fast_Engine.archRunN n (generatedEngine.view m) := by
  rw [(generatedEngine_sound.run m h n).2, archRef_runN]

/-- `generated`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem generatedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (generatedEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## `cached` (milestone M5b) -/

/-- `cached`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant (`Cached_Engine.run_eq`: the simulation
under `CacheOK`). -/
theorem cachedEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) : cachedEngine.run m n = fastEngine.run m n :=
  Cached_Engine.run_eq m h n

/-- **`cached` has the contract**, with `Fast_Engine`'s invariant: its run is `fast`'s (`cachedEngine_run`), so
`fastEngine_sound` gives the rest. -/
theorem cachedEngine_sound : cachedEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [cachedEngine_run m h n]
    exact fastEngine_sound.run m h n
  stats m n := by
    show (match Cached_Engine.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("cached", n - left - slow), ("slow", slow)])).1 = Cached_Engine.run m n
    rw [← Cached_Engine.runStats_run m n]
  ckpt _ _ h := by simp [cachedEngine] at h

/-- `cached`'s run in M2.3's form: `n` steps are `n` steps of `Arch_Model`'s driver loop on the view. -/
theorem cachedEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (cachedEngine.view (cachedEngine.run m n).1, (cachedEngine.run m n).2) = Fast_Engine.archRunN n (cachedEngine.view m) := by
  rw [(cachedEngine_sound.run m h n).2, archRef_runN]

/-- `cached`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem cachedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (cachedEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## `block` (milestone M5c) -/

/-- `block`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant: it is `cached`'s run
(`Block_Engine.run_eq_cache`, for every state), which is `fast`'s (`Cached_Engine.run_eq`). -/
theorem blockEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) : blockEngine.run m n = fastEngine.run m n :=
  Block_Engine.run_eq m h n

/-- **`block` has the contract**, with `Fast_Engine`'s invariant: its run is `fast`'s (`blockEngine_run`), so
`fastEngine_sound` gives the rest. -/
theorem blockEngine_sound : blockEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Engine.view_init _ _ _
  run m h n := by
    rw [blockEngine_run m h n]
    exact fastEngine_sound.run m h n
  stats m n := by
    show (match Block_Engine.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("block", n - left - slow), ("slow", slow)])).1 = Block_Engine.run m n
    rw [← Block_Engine.runStats_run m n]
  ckpt _ _ h := by simp [blockEngine] at h

/-- `block`'s run in M2.3's form: `n` steps are `n` steps of `Arch_Model`'s driver loop on the view. -/
theorem blockEngine_run_view (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (blockEngine.view (blockEngine.run m n).1, (blockEngine.run m n).2) = Fast_Engine.archRunN n (blockEngine.view m) := by
  rw [(blockEngine_sound.run m h n).2, archRef_runN]

/-- `block`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem blockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img)) : Fast_Arch_Proof.Inv (blockEngine.load img tohost) :=
  Fast_Engine.init_inv _ _ _ hp

/-! ## The selector -/

/-- **Every engine the selector returns has the contract**, and its loaded state has the invariant
when the loaded pages are well formed. -/
theorem selectEngine_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧
      ∀ img tohost, Fast_Arch_Proof.PagesOK (Fast_Engine.pagesOf img) → Inv (b.engine.load img tohost) := by
  have hm := (select_mem h).1
  simp only [engines, List.mem_cons, List.mem_nil_iff, or_false] at hm
  rcases hm with rfl | rfl | rfl | rfl | rfl
  · exact ⟨Fast_Arch_Proof.Inv, fastEngine_sound, fun img tohost hp => fastEngine_load_inv img tohost hp⟩
  · exact ⟨fun _ => True, archEngine_sound, fun _ _ _ => trivial⟩
  · exact ⟨Fast_Arch_Proof.Inv, generatedEngine_sound, fun img tohost hp => generatedEngine_load_inv img tohost hp⟩
  · exact ⟨Fast_Arch_Proof.Inv, cachedEngine_sound, fun img tohost hp => cachedEngine_load_inv img tohost hp⟩
  · exact ⟨Fast_Arch_Proof.Inv, blockEngine_sound, fun img tohost hp => blockEngine_load_inv img tohost hp⟩

/-- **`lift_run engine:<name>`**: whatever engine the selector returns, its run from the loaded image
is `Arch_Model`'s driver loop from `archStart` (the plain run and the counting run alike), when the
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

/-- The reference's start for an image is `Arch_Model.init` on the image's memory (`imageMem`: the last
segment's byte at each address below 2^32 that a segment covers, 0 elsewhere). -/
theorem archStart_image (img : HDLProof.Run.Image) (tohost : Option Nat) :
    archStart img tohost =
      (Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) (Fast_Arch_Proof.imageMem img), 0) := by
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
the loaded image is `Arch_Model`'s driver loop from `Arch_Model.init` on the image's memory (the plain run and
the counting run alike). `selectEngine_run` with no assumption. -/
theorem selectEngine_run_image {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        Fast_Engine.archRunN n (Arch_Model.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
          (Fast_Arch_Proof.imageMem img), 0) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  rw [← archStart_image]
  exact selectEngine_run h img tohost (Fast_Arch_Proof.pagesOf_ok img) n

/-! ## No engine stops at a compressed instruction (milestone M4: C)

Before M4's C slice, `Arch_Model`'s driver step was `none` at a compressed instruction it did not model, and
every engine stopped there (`.unsupported`). `Arch_Model` now models them all (`Fast_Arch_Proof.driverStep_isSome`), so
its driver loop never stops `.unsupported`, and neither does any engine with the contract: `fast` and
`generated` run compressed instructions through their slow path, which is `Arch_Model`'s step. -/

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

/-- `Arch_Model`'s driver loop never stops `.unsupported`. -/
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

/-- `block` never stops `.unsupported` from a loaded image. -/
theorem blockEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (blockEngine.run (blockEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported blockEngine_sound _ (blockEngine_load_inv img tohost (Fast_Arch_Proof.pagesOf_ok img)) n

end LIFTRVSail
