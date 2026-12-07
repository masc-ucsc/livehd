/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1: each engine's contract, and the selector's

Kernel-only, gated in `LIFTRVSail/Audit.lean`.

- `archRef_runN`: the reference's loop (`IsaRef.runN archRef`, LIFT's `runByStep` on `Arch`'s driver
  step) is M2.3's `Fast.archRunN`.
- `fastEngine_sound`: `fast` has the contract (`IsaEngine.SoundWith archRef Proof.Inv`): its load is
  `archStart` on the view (M2.3's `view_init`), its run is `Arch`'s driver loop on the view and
  keeps the invariant (M2.3's `step_view` and `loop_eq_runN`, through LIFT's `runByStep_view`), and
  its counting run `Fast.runStats` runs as `Fast.run` (`runStats_run`).
- `archEngine_sound`: `arch` has the contract, with no invariant: `Arch`'s step is the reference's
  step, and `compactX a = a`.
- `genEngine_sound` (milestone G3): `gen` has the contract, with `Fast`'s invariant: its step is
  `Arch`'s driver step on the view (`Gen.genStep_view`, from the compiler's theorem, `semOf.sound` and
  the slow path's lemma, `Gen/Sound.lean`), its loop is `runByStep` on that step (`Gen.genLoop_eq`),
  and its counting run is its run (`Gen.genRunStats_run`).
- `cacheEngine_sound` (milestone M5b): `cache` has the contract, with `Fast`'s invariant: its run is
  `fast`'s (`cacheEngine_run`, from `Cache.run_eq`: a simulation against `Fast.stepF` under `CacheOK`,
  `Cache/Sound.lean`), so `fastEngine_sound` gives the rest.
- `blockEngine_sound` (milestone M5c): `block` has the contract, with `Fast`'s invariant: its run is
  `cache`'s for every state (`Block.run_eq_cache`: a run of blocks is that many fast steps of
  `cache`'s loop, `Block/Sound.lean`), so `fast`'s (`blockEngine_run`, with `Cache.run_eq`), and
  `fastEngine_sound` gives the rest.
- `fastEngine_run_view`, `archEngine_run_view`, `genEngine_run_view`, `cacheEngine_run_view`,
  `blockEngine_run_view`: each engine's run in the form of M2.3's `Fast.runN_view`:
  `(view (run s n).1, (run s n).2) = Fast.archRunN n (view s)`.
- `selectEngine_sound`, `selectEngine_run`: every engine the selector returns has the contract, and
  `lift_run engine:<name>` runs `Arch`'s driver loop from `archStart`, assuming the loaded pages are
  well formed (`PagesOK`: `fast`, `gen`, `cache` and `block` need it for their invariant, `arch` does
  not).
- `selectEngine_loaded`, `selectEngine_run_image`: the same with no assumption. The loader is proved
  (`Proof/Loader.lean`: `pagesOf_ok`), so every loaded state has its engine's invariant, and the
  start is `Arch.init` on the image's memory (`archStart_image`, `imageMem`).
-/
import LIFTRVSail.Engine
import LIFTRVSail.Proof.ArchFast
import LIFTRVSail.Proof.Loader
import LIFTRVSail.Gen.Sound
import LIFTRVSail.Cache.Sound
import LIFTRVSail.Block.Sound

namespace LIFTRVSail

open LIFT LIFTRV

/-! ## The reference -/

/-- The reference's loop is M2.3's `Fast.archRunN`. -/
theorem archRef_runN : ∀ (n : Nat) (s : RefState), archRef.runN n s = Fast.archRunN n s
  | 0, _ => rfl
  | n + 1, (a, c) => by
    simp only [IsaRef.runN, runByStep, Fast.archRunN, archRef]
    by_cases hd : a.htif.done = true
    · simp only [hd, ite_true]
    · simp only [hd]
      cases Arch.driverStep a c with
      | none => rfl
      | some s' => exact archRef_runN n s'

/-! ## `fast` -/

/-- `Fast.runN` is LIFT's `runByStep` on `Fast.step`. -/
theorem Fast.runN_eq_runByStep : ∀ (n : Nat) (m : Fast.M),
    Fast.runN n m = runByStep Fast.step (fun m => m.k.htif.done) n m
  | 0, _ => rfl
  | n + 1, m => by
    simp only [Fast.runN, runByStep]
    split
    · rfl
    · cases Fast.step m with
      | none => rfl
      | some m' => exact Fast.runN_eq_runByStep n m'

/-- The counting loop runs as the loop: the same state, stop reason and steps left. -/
theorem Fast.loopStats_loop : ∀ (n : Nat) (pc : UInt32) (x : Array UInt32) (pages : Fast.Pages)
    (minstret mcycle mtime : UInt64) (mip : UInt32) (minc cnt : Bool) (k : Fast.K) (slow : Nat),
    ((Fast.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).1,
      (Fast.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.1,
      (Fast.loopStats pc x pages minstret mcycle mtime mip minc cnt k slow n).2.2.1) =
      Fast.loop pc x pages minstret mcycle mtime mip minc cnt k n
  | 0, _, _, _, _, _, _, _, _, _, _, _ => rfl
  | n + 1, pc, x, pages, minstret, mcycle, mtime, mip, minc, cnt, k, slow => by
    simp only [Fast.loopStats, Fast.loop]
    split
    · rfl
    · cases Fast.stepF pc x pages minstret mcycle mtime mip minc cnt k with
      | next pc x pages minstret mcycle mtime mip minc cnt k => exact Fast.loopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | nextS pc x pages minstret mcycle mtime mip minc cnt k => exact Fast.loopStats_loop n _ _ _ _ _ _ _ _ _ _ _
      | stop pc x pages minstret mcycle mtime mip minc cnt k => rfl

/-- `Fast.runStats` runs as `Fast.run`. -/
theorem Fast.runStats_run (m : Fast.M) (n : Nat) :
    ((Fast.runStats m n).1, (Fast.runStats m n).2.1, (Fast.runStats m n).2.2.1) = Fast.run m n :=
  Fast.loopStats_loop n _ _ _ _ _ _ _ _ _ _ 0

/-- `fast`'s run is `Fast.runN`. -/
theorem fastEngine_run (m : Fast.M) (n : Nat) : fastEngine.run m n = Fast.runN n m :=
  Fast.loop_eq_runN n m

/-- **`fast` has the contract**, with `Fast`'s invariant (M2.3). -/
theorem fastEngine_sound : fastEngine.SoundWith archRef Proof.Inv where
  load img tohost := Fast.view_init _ _ _
  run m h n := by
    rw [fastEngine_run, Fast.runN_eq_runByStep]
    exact runByStep_view Fast.step (fun m => m.k.htif.done) Fast.view archRef Proof.Inv
      (fun m h => Fast.step_view m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Fast.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])).1 = Fast.run m n
    rw [← Fast.runStats_run m n]
  ckpt _ _ h := by simp [fastEngine] at h

/-- `fast`'s run in M2.3's form: `n` steps are `n` steps of `Arch`'s driver loop on the view. -/
theorem fastEngine_run_view (m : Fast.M) (h : Proof.Inv m) (n : Nat) :
    (fastEngine.view (fastEngine.run m n).1, (fastEngine.run m n).2) =
      Fast.archRunN n (fastEngine.view m) := by
  rw [(fastEngine_sound.run m h n).2, archRef_runN]

/-- `fast`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem fastEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Proof.PagesOK (Fast.pagesOf img)) : Proof.Inv (fastEngine.load img tohost) :=
  Fast.init_inv _ _ _ hp

/-! ## `arch` -/

/-- Compacting the registers changes nothing. -/
theorem compactX_eq (a : Arch.Machine) : compactX a = a := by
  simp [compactX]

/-- `archStep` is `Arch`'s driver step. -/
theorem archStep_eq (s : RefState) : archStep s = Arch.driverStep s.1 s.2 := by
  simp only [archStep, compactX_eq]
  cases Arch.driverStep s.1 s.2 <;> rfl

/-- **`arch` has the contract**, with no invariant. -/
theorem archEngine_sound : archEngine.SoundWith archRef (fun _ => True) :=
  IsaEngine.ofStep_sound "arch" archStart archStep (fun s => s.1.htif.done) id archCommitLine archRef
    (fun _ => True) (fun _ _ => rfl)
    (fun s _ => ⟨fun _ _ => trivial, by simp only [Option.map_id, id_eq]; exact archStep_eq s⟩) (fun _ => rfl)

/-- `arch`'s run in M2.3's form: it is `Arch`'s driver loop. -/
theorem archEngine_run_view (s : RefState) (n : Nat) :
    (archEngine.view (archEngine.run s n).1, (archEngine.run s n).2) = Fast.archRunN n (archEngine.view s) := by
  rw [(archEngine_sound.run s trivial n).2, archRef_runN]

/-! ## `gen` -/

/-- `gen`'s run is LIFT's `runByStep` on its step. -/
theorem genEngine_run (m : Fast.M) (n : Nat) :
    genEngine.run m n = runByStep Gen.genStep (fun m => m.k.htif.done) n m :=
  Gen.genLoop_eq n m

/-- **`gen` has the contract**, with `Fast`'s invariant. -/
theorem genEngine_sound : genEngine.SoundWith archRef Proof.Inv where
  load img tohost := Fast.view_init _ _ _
  run m h n := by
    rw [genEngine_run]
    exact runByStep_view Gen.genStep (fun m => m.k.htif.done) Fast.view archRef Proof.Inv
      (fun m h => Gen.genStep_view m h) (fun _ => rfl) n m h
  stats m n := by
    show (match Gen.genRunStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("gen", n - left - slow), ("slow", slow)])).1 = Gen.genRun m n
    rw [← Gen.genRunStats_run m n]
  ckpt _ _ h := by simp [genEngine] at h

/-- `gen`'s run in M2.3's form: `n` steps are `n` steps of `Arch`'s driver loop on the view. -/
theorem genEngine_run_view (m : Fast.M) (h : Proof.Inv m) (n : Nat) :
    (genEngine.view (genEngine.run m n).1, (genEngine.run m n).2) = Fast.archRunN n (genEngine.view m) := by
  rw [(genEngine_sound.run m h n).2, archRef_runN]

/-- `gen`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem genEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Proof.PagesOK (Fast.pagesOf img)) : Proof.Inv (genEngine.load img tohost) :=
  Fast.init_inv _ _ _ hp

/-! ## `cache` (milestone M5b) -/

/-- `cache`'s run is `fast`'s, from every state with `Fast`'s invariant (`Cache.run_eq`: the simulation
under `CacheOK`). -/
theorem cacheEngine_run (m : Fast.M) (h : Proof.Inv m) (n : Nat) : cacheEngine.run m n = fastEngine.run m n :=
  Cache.run_eq m h n

/-- **`cache` has the contract**, with `Fast`'s invariant: its run is `fast`'s (`cacheEngine_run`), so
`fastEngine_sound` gives the rest. -/
theorem cacheEngine_sound : cacheEngine.SoundWith archRef Proof.Inv where
  load img tohost := Fast.view_init _ _ _
  run m h n := by
    rw [cacheEngine_run m h n]
    exact fastEngine_sound.run m h n
  stats m n := by
    show (match Cache.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("cache", n - left - slow), ("slow", slow)])).1 = Cache.run m n
    rw [← Cache.runStats_run m n]
  ckpt _ _ h := by simp [cacheEngine] at h

/-- `cache`'s run in M2.3's form: `n` steps are `n` steps of `Arch`'s driver loop on the view. -/
theorem cacheEngine_run_view (m : Fast.M) (h : Proof.Inv m) (n : Nat) :
    (cacheEngine.view (cacheEngine.run m n).1, (cacheEngine.run m n).2) = Fast.archRunN n (cacheEngine.view m) := by
  rw [(cacheEngine_sound.run m h n).2, archRef_runN]

/-- `cache`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem cacheEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Proof.PagesOK (Fast.pagesOf img)) : Proof.Inv (cacheEngine.load img tohost) :=
  Fast.init_inv _ _ _ hp

/-! ## `block` (milestone M5c) -/

/-- `block`'s run is `fast`'s, from every state with `Fast`'s invariant: it is `cache`'s run
(`Block.run_eq_cache`, for every state), which is `fast`'s (`Cache.run_eq`). -/
theorem blockEngine_run (m : Fast.M) (h : Proof.Inv m) (n : Nat) : blockEngine.run m n = fastEngine.run m n :=
  Block.run_eq m h n

/-- **`block` has the contract**, with `Fast`'s invariant: its run is `fast`'s (`blockEngine_run`), so
`fastEngine_sound` gives the rest. -/
theorem blockEngine_sound : blockEngine.SoundWith archRef Proof.Inv where
  load img tohost := Fast.view_init _ _ _
  run m h n := by
    rw [blockEngine_run m h n]
    exact fastEngine_sound.run m h n
  stats m n := by
    show (match Block.runStats m n with
      | (m', st, left, slow) => ((m', st, left), #[("block", n - left - slow), ("slow", slow)])).1 = Block.run m n
    rw [← Block.runStats_run m n]
  ckpt _ _ h := by simp [blockEngine] at h

/-- `block`'s run in M2.3's form: `n` steps are `n` steps of `Arch`'s driver loop on the view. -/
theorem blockEngine_run_view (m : Fast.M) (h : Proof.Inv m) (n : Nat) :
    (blockEngine.view (blockEngine.run m n).1, (blockEngine.run m n).2) = Fast.archRunN n (blockEngine.view m) := by
  rw [(blockEngine_sound.run m h n).2, archRef_runN]

/-- `block`'s loaded state has the invariant when the loaded pages are well formed. -/
theorem blockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hp : Proof.PagesOK (Fast.pagesOf img)) : Proof.Inv (blockEngine.load img tohost) :=
  Fast.init_inv _ _ _ hp

/-! ## The selector -/

/-- **Every engine the selector returns has the contract**, and its loaded state has the invariant
when the loaded pages are well formed. -/
theorem selectEngine_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧
      ∀ img tohost, Proof.PagesOK (Fast.pagesOf img) → Inv (b.engine.load img tohost) := by
  have hm := (select_mem h).1
  simp only [engines, List.mem_cons, List.mem_nil_iff, or_false] at hm
  rcases hm with rfl | rfl | rfl | rfl | rfl
  · exact ⟨Proof.Inv, fastEngine_sound, fun img tohost hp => fastEngine_load_inv img tohost hp⟩
  · exact ⟨fun _ => True, archEngine_sound, fun _ _ _ => trivial⟩
  · exact ⟨Proof.Inv, genEngine_sound, fun img tohost hp => genEngine_load_inv img tohost hp⟩
  · exact ⟨Proof.Inv, cacheEngine_sound, fun img tohost hp => cacheEngine_load_inv img tohost hp⟩
  · exact ⟨Proof.Inv, blockEngine_sound, fun img tohost hp => blockEngine_load_inv img tohost hp⟩

/-- **`lift_run engine:<name>`**: whatever engine the selector returns, its run from the loaded image
is `Arch`'s driver loop from `archStart` (the plain run and the counting run alike), when the
loaded pages are well formed. -/
theorem selectEngine_run {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (hp : Proof.PagesOK (Fast.pagesOf img)) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        Fast.archRunN n (archStart img tohost) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  refine ⟨?_, hs.stats _ _⟩
  rw [hs.run_load img tohost (hl img tohost hp) n]
  exact archRef_runN n _

/-! ## With the loader proved: no assumption -/

/-- The reference's start for an image is `Arch.init` on the image's memory (`imageMem`: the last
segment's byte at each address below 2^32 that a segment covers, 0 elsewhere). -/
theorem archStart_image (img : HDLProof.Run.Image) (tohost : Option Nat) :
    archStart img tohost =
      (Arch.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec)) (Proof.imageMem img), 0) := by
  unfold archStart
  rw [Proof.viewMem_pagesOf]

/-- `fast`'s loaded state has its invariant, for every image. -/
theorem fastEngine_load_inv_image (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Proof.Inv (fastEngine.load img tohost) :=
  Fast.load_inv img tohost

/-- **Every engine the selector returns has the contract, and its loaded state has the invariant**,
for every image (`selectEngine_sound` with the loader's assumption discharged). -/
theorem selectEngine_loaded {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧ ∀ img tohost, Inv (b.engine.load img tohost) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  exact ⟨Inv, hs, fun img tohost => hl img tohost (Proof.pagesOf_ok img)⟩

/-- **`lift_run engine:<name>`, from any image**: whatever engine the selector returns, its run from
the loaded image is `Arch`'s driver loop from `Arch.init` on the image's memory (the plain run and
the counting run alike). `selectEngine_run` with no assumption. -/
theorem selectEngine_run_image {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        Fast.archRunN n (Arch.init img.entry.toUInt32.toBitVec ((tohost.map (·.toUInt64)).map (·.toBitVec))
          (Proof.imageMem img), 0) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  rw [← archStart_image]
  exact selectEngine_run h img tohost (Proof.pagesOf_ok img) n

/-! ## No engine stops at a compressed instruction (milestone M4: C)

Before M4's C slice, `Arch`'s driver step was `none` at a compressed instruction it did not model, and
every engine stopped there (`.unsupported`). `Arch` now models them all (`Proof.driverStep_isSome`), so
its driver loop never stops `.unsupported`, and neither does any engine with the contract: `fast` and
`gen` run compressed instructions through their slow path, which is `Arch`'s step. -/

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

/-- `Arch`'s driver loop never stops `.unsupported`. -/
theorem archRef_runN_ne_unsupported (n : Nat) (s : RefState) : (archRef.runN n s).2.1 ≠ .unsupported :=
  runByStep_ne_unsupported archRef.step archRef.done (fun s => Proof.driverStep_isSome s.1 s.2) n s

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

/-- `gen` never stops `.unsupported` from a loaded image. -/
theorem genEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (genEngine.run (genEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported genEngine_sound _ (genEngine_load_inv img tohost (Proof.pagesOf_ok img)) n

/-- `cache` never stops `.unsupported` from a loaded image. -/
theorem cacheEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (cacheEngine.run (cacheEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported cacheEngine_sound _ (cacheEngine_load_inv img tohost (Proof.pagesOf_ok img)) n

/-- `block` never stops `.unsupported` from a loaded image. -/
theorem blockEngine_ne_unsupported (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (blockEngine.run (blockEngine.load img tohost) n).2.1 ≠ .unsupported :=
  engine_ne_unsupported blockEngine_sound _ (blockEngine_load_inv img tohost (Proof.pagesOf_ok img)) n

end LIFTRVSail
