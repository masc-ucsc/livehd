/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64: the engines' contracts

Each RV64 engine of `Engine.lean` has LIFT's contract against `archRef` (`IsaEngine.SoundWith`, `LIFT/Engine.lean`):
from every state with the engine's invariant, a run of `n` steps keeps the invariant and is `n` steps of `RV64_Arch_Model`'s
driver loop on the view, with the same stop and the same steps left; the loaded state stands for `lift_run64`'s
start; the counting run is the run. Kernel-only, gated in `LIFTRV64Sail/Audit.lean`.
- `archRef_runN`: the reference loop is the driver loop of `Arch_Facts` (`Sail_Bridge.driverRun`, the loop of the
  theorems about Sail): the same machine, steps left and stop;
- `fastEngine_sound`: `fast` with `Fast_Engine`'s invariant (`Fast_Arch_Proof.Inv`), from `runN_view` and
  `loop_eq_runN` (`Fast_Arch_Proof/ArchFast.lean`); `fastEngine_load_inv`, `fastEngine_run_view`;
- `generatedEngine_sound`: `generated` with `Fast_Engine`'s invariant, from `genRun_view` (its step is `RV64_Arch_Model`'s
  driver step on the view by the compiler's theorem, `Generated_Engine/Sound.lean`) and `genRunStats_run`;
  `generatedEngine_load_inv`, `generatedEngine_run_view`;
- `archEngine_sound`: `arch` with the runner's invariant (`ArchInv`: the page table's pages hold 4096 bytes and its
  memory is the machine's), from the fold of every step (`Arch_Facts`: `fold_step_all`, `fold_step_machine`) and
  `compactX_eq`; `archEngine_load_inv`;
- `archRunC_eq_run`: `lift_run64 engine:arch`'s loop is `Run.run`;
- `stepDispatch_run_view`: the step dispatch's run, for every instruction code with the contract, is the driver loop
  on the view (its loop is `runByStep` on the code's step, each step the driver step on the view);
- `cacheDispatchEngine_sound`, `blockDispatchEngine_sound`: the cache and block dispatches over every code with the
  contract have LIFT's contract with `Fast_Engine`'s invariant, since their runs are the step dispatch's
  (`Cache_Dispatch.run_eq`, `Block_Dispatch.run_eq`); at the hand-written arms' and the generated arms' contracts
  (`Instruction_Code.handContract`, `generatedContract`): `cachedEngine_sound` (`fast+cache`),
  `generatedCacheEngine_sound`, `blockEngine_sound` (`fast+block`), `generatedBlockEngine_sound`, with their
  `*_load_inv`; their runs are `fast`'s and `generated`'s (`cachedEngine_run` and the others);
- `knobEngine_sound`: every engine the knobs compose has the contract; `knobEngine_load_inv`;
- `selectEngine_sound`, `selectEngine_run`: every engine the selector returns (`lift_run64 engine:<name>`: `arch`, or
  a knob engine by any knob spelling) has the contract, and its loaded state its invariant, for every image; so its
  run from the loaded image, seen through its view, is `RV64_Arch_Model`'s driver loop from `lift_run64`'s start, with the
  same stop and steps left (`selectEngine_run_driver`: as `Sail_Bridge.driverRun`, the loop of the theorems about
  Sail), and the counting run is the run; `selectEngine_core_sound`: the same engine one step at a time as a core
  engine (`Sim.Engine_Core`), what the lockstep harness runs two of.
No engine here has checkpoints, so the contract's checkpoint part holds vacuously.
-/
import LIFTRV64Sail.Engine
import LIFT.Engine_Core_Instance
import LIFTRV64Sail.Fast_Arch_Proof.ArchFast
import LIFTRV64Sail.Fast_Arch_Proof.Loader
import LIFTRV64Sail.Generated_Engine.Sound
import LIFTRV64Sail.Block_Dispatch.Sound

namespace LIFTRV64Sail

open LIFT LIFTRV

/-! ## The reference loop -/

/-- The runner's stop reason of a LIFT stop (the driver step is total, so a run never stops as `unsupported`). -/
def toRunStop : LIFT.Stop → Run.Stop
  | .done => .done
  | _ => .fuel

/-- **The reference loop is `RV64_Arch_Model`'s driver loop** (`Sail_Bridge.driverRun`): the same machine, the same steps
left and the same stop. -/
theorem archRef_runN : ∀ (n : Nat) (m : RV64_Arch_Model.Machine) (cnt : Nat),
    (archRef.runN n (m, cnt)).1.1 = (Sail_Bridge.driverRun m cnt n).1 ∧
      (archRef.runN n (m, cnt)).2.2 = (Sail_Bridge.driverRun m cnt n).2.1 ∧
      toRunStop (archRef.runN n (m, cnt)).2.1 = (Sail_Bridge.driverRun m cnt n).2.2
  | 0, _, _ => ⟨rfl, rfl, rfl⟩
  | n + 1, m, cnt => by
    by_cases hd : m.htif.done = true
    · simp [IsaRef.runN, runByStep, Sail_Bridge.driverRun, archRef, hd, toRunStop]
    · have hd' : m.htif.done = false := by simpa using hd
      have e1 : archRef.runN (n + 1) (m, cnt) =
          archRef.runN n ((RV64_Arch_Model.driverStep m cnt).2.1, (RV64_Arch_Model.driverStep m cnt).2.2) := by
        simp only [IsaRef.runN, runByStep, archRef, hd', Bool.false_eq_true, ite_false]
      have e2 : Sail_Bridge.driverRun m cnt (n + 1) =
          Sail_Bridge.driverRun (RV64_Arch_Model.driverStep m cnt).2.1 (RV64_Arch_Model.driverStep m cnt).2.2 n := by
        simp only [Sail_Bridge.driverRun, hd', Bool.false_eq_true, ite_false]
      rw [e1, e2]
      exact archRef_runN n _ _

/-- When the reference run reports HTIF's `done`, so does the driver loop, at the same machine. -/
theorem archRef_runN_done (n : Nat) (m : RV64_Arch_Model.Machine) (cnt : Nat)
    (hd : (archRef.runN n (m, cnt)).2.1 = .done) :
    (Sail_Bridge.driverRun m cnt n).2.2 = .done ∧ (Sail_Bridge.driverRun m cnt n).1 = (archRef.runN n (m, cnt)).1.1 := by
  obtain ⟨h1, -, h3⟩ := archRef_runN n m cnt
  rw [hd] at h3
  exact ⟨h3.symm, h1.symm⟩

/-! ## `fast` -/

/-- **`fast` has LIFT's contract against `RV64_Arch_Model`'s driver loop**, with `Fast_Engine`'s invariant. -/
theorem fastEngine_sound : fastEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run s h n := by
    show Fast_Arch_Proof.Inv (Fast_Engine.run s n).1 ∧
      (Fast_Engine.view (Fast_Engine.run s n).1, (Fast_Engine.run s n).2) = archRef.runN n (Fast_Engine.view s)
    rw [Fast_Arch_Proof.run_eq_runN]
    exact Fast_Arch_Proof.runN_view n s h
  stats s n := by
    have e := Fast_Arch_Proof.runStats_run s n
    show (match Fast_Engine.runStats s n with
      | (m', st, left, slow) => ((m', st, left), #[("fast", n - left - slow), ("slow", slow)])).1 = Fast_Engine.run s n
    rw [← e]
  ckpt _ _ h := by simp [fastEngine] at h

/-- `fast`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem fastEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (fastEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- **`fast`'s run from a loaded image is `RV64_Arch_Model`'s driver loop from `lift_run64`'s start**, seen through the
view. -/
theorem fastEngine_run_view (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (fastEngine.view (fastEngine.run (fastEngine.load img tohost) n).1, (fastEngine.run (fastEngine.load img tohost) n).2) =
      archRef.runN n (Run.start img tohost, 0) :=
  fastEngine_sound.run_load img tohost (fastEngine_load_inv img tohost) n

/-! ## `generated` -/

/-- **`generated` has LIFT's contract against `RV64_Arch_Model`'s driver loop**, with `Fast_Engine`'s invariant. -/
theorem generatedEngine_sound : generatedEngine.SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run s h n := by
    show Fast_Arch_Proof.Inv (Generated_Engine.genRun s n).1 ∧
      (Fast_Engine.view (Generated_Engine.genRun s n).1, (Generated_Engine.genRun s n).2) =
        archRef.runN n (Fast_Engine.view s)
    exact Generated_Engine.genRun_view s h n
  stats s n := by
    have e := Generated_Engine.genRunStats_run s n
    show (match Generated_Engine.genRunStats s n with
      | (m', st, left, slow) => ((m', st, left), #[("generated", n - left - slow), ("slow", slow)])).1 =
        Generated_Engine.genRun s n
    rw [← e]
  ckpt _ _ h := by simp [generatedEngine] at h

/-- `generated`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem generatedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (generatedEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- **`generated`'s run from a loaded image is `RV64_Arch_Model`'s driver loop from `lift_run64`'s start**, seen through
the view. -/
theorem generatedEngine_run_view (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (generatedEngine.view (generatedEngine.run (generatedEngine.load img tohost) n).1,
      (generatedEngine.run (generatedEngine.load img tohost) n).2) = archRef.runN n (Run.start img tohost, 0) :=
  generatedEngine_sound.run_load img tohost (generatedEngine_load_inv img tohost) n

/-! ## `arch` -/

/-- `compactX` leaves the machine as it is. -/
theorem compactX_eq (a : RV64_Arch_Model.Machine) : compactX a = a := by
  simp [compactX]

/-- **`lift_run64 engine:arch`'s loop is `Run.run`.** -/
theorem archRunC_eq_run : ∀ (n : Nat) (pages : Std.HashMap Nat ByteArray) (m : RV64_Arch_Model.Machine) (cnt : Nat),
    archRunC pages m cnt n = Run.run pages m cnt n
  | 0, _, _, _ => rfl
  | n + 1, pages, m, cnt => by
    unfold archRunC Run.run
    split
    · rfl
    · simp only [compactX_eq]
      exact archRunC_eq_run n _ _ _

/-- The invariant of `arch`'s state: the page table's pages hold 4096 bytes, and its memory is the machine's. -/
def ArchInv (s : ArchState) : Prop := Run.PagesOK s.pages ∧ Run.memOfPages s.pages = s.m.mem

/-- One step of `arch` keeps the invariant and is `RV64_Arch_Model`'s driver step. -/
theorem archStep_spec (s : ArchState) (h : ArchInv s) :
    ArchInv (archStep s) ∧ ((archStep s).m, (archStep s).cnt) = (RV64_Arch_Model.driverStep s.m s.cnt).2 := by
  obtain ⟨h1, h2, h3⟩ := Sail_Bridge.fold_step_all s.cnt h.1 h.2
  have hm := Sail_Bridge.fold_step_machine s.cnt h.1 h.2
  unfold archStep
  generalize hD : RV64_Arch_Model.driverStep s.m s.cnt = D at h1 h2 h3 hm
  obtain ⟨st, m', cnt'⟩ := D
  simp only at h1 h2 h3 hm ⊢
  generalize hF : Run.fold s.pages s.m st m' = F at h1 h2 h3 hm
  obtain ⟨pages, m''⟩ := F
  simp only at h1 h2 h3 hm ⊢
  rw [compactX_eq]
  exact ⟨⟨h2, h3⟩, by rw [hm]⟩

/-- **`arch` has LIFT's contract against `RV64_Arch_Model`'s driver loop**, with the runner's invariant. -/
theorem archEngine_sound : archEngine.SoundWith archRef ArchInv :=
  IsaEngine.ofStep_sound "arch" (archLoad {}) (fun s => some (archStep s)) (fun s => s.m.htif.done)
    (fun s => (s.m, s.cnt)) archCommitLine archRef ArchInv (fun _ _ => rfl)
    (fun s h => ⟨fun s' e => by cases e; exact (archStep_spec s h).1, by
      simp only [Option.map_some, archRef, (archStep_spec s h).2]⟩)
    (fun _ => rfl)

/-- `arch`'s loaded state has the runner's invariant, for every image and profile. -/
theorem archEngine_load_inv (prof : RV64_Arch_Model.Profile64) (img : HDLProof.Run.Image) (tohost : Option Nat) :
    ArchInv (archLoad prof img tohost) :=
  ⟨Run.pagesOfImage_ok img, rfl⟩

/-! ## The step dispatch, for any code with the contract -/

/-- **The step dispatch's run is `RV64_Arch_Model`'s driver loop on the view**, and keeps `Fast_Engine`'s invariant, for
every instruction code with the contract: its loop is `runByStep` on the code's step
(`Step_Dispatch.run_eq_runByStep`), each step the driver step on the view (`Step_Dispatch.step_view`), and HTIF's
`done` is the view's under the invariant (`Fast_Arch_Proof.done_view`). -/
theorem stepDispatch_run_view {code : Instruction_Code.CodeKnob} (hc : Instruction_Code.Contract code) :
    ∀ (n : Nat) (m : Fast_Engine.M), Fast_Arch_Proof.Inv m →
      Fast_Arch_Proof.Inv (Step_Dispatch.run code m n).1 ∧
        (Fast_Engine.view (Step_Dispatch.run code m n).1, (Step_Dispatch.run code m n).2) =
          archRef.runN n (Fast_Engine.view m) := by
  intro n
  induction n with
  | zero => intro m h; exact ⟨h, rfl⟩
  | succ n ih =>
    intro m h
    obtain ⟨hinv, hv⟩ := Step_Dispatch.step_view hc m h
    have hd := Fast_Arch_Proof.done_view m h
    rw [Step_Dispatch.run_eq_runByStep]
    cases hs : Step_Dispatch.step code m with
    | none => rw [hs] at hv; cases hv
    | some m' =>
      rw [hs, Option.map_some] at hv
      have ih' := ih m' (hinv m' hs)
      rw [Step_Dispatch.run_eq_runByStep] at ih'
      simp only [runByStep, IsaRef.runN, archRef, hs, hd]
      by_cases hdn : (Fast_Engine.view m).1.htif.done = true
      · simp only [hdn, ↓reduceIte]
        exact ⟨h, trivial⟩
      · simp only [hdn, Bool.false_eq_true, ↓reduceIte]
        rw [← Option.some.inj hv]
        exact ih'

/-! ## The cache dispatch, for any code with the contract -/

/-- The cache dispatch's run is the step dispatch's, from every state with `Fast_Engine`'s invariant
(`Cache_Dispatch.run_eq`: the simulation under `CacheOK`), for every code with the contract. -/
theorem cacheDispatchEngine_run (code : Instruction_Code.CodeKnob) (hc : Instruction_Code.Contract code)
    (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (cacheDispatchEngine code).run m n = Step_Dispatch.run code m n :=
  Cache_Dispatch.run_eq hc m h n

/-- **The cache dispatch over any code with the contract has the engine contract**, with `Fast_Engine`'s invariant:
its run is the step dispatch's (`cacheDispatchEngine_run`), the driver loop on the view (`stepDispatch_run_view`). -/
theorem cacheDispatchEngine_sound (code : Instruction_Code.CodeKnob) (hc : Instruction_Code.Contract code) :
    (cacheDispatchEngine code).SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run m h n := by
    rw [cacheDispatchEngine_run code hc m h n]
    exact stepDispatch_run_view hc n m h
  stats m n := by
    show (match Cache_Dispatch.runStats code m n with
      | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .cache⟩, n - left - slow), ("slow", slow)])).1 =
        Cache_Dispatch.run code m n
    rw [← Cache_Dispatch.runStats_run m n]
  ckpt _ _ h := by simp [cacheDispatchEngine] at h

/-- `fast+cache`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant. -/
theorem cachedEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    cachedEngine.run m n = fastEngine.run m n :=
  (Cache_Dispatch.run_eq Instruction_Code.handContract m h n).trans (Step_Dispatch.run_hand m n)

/-- **`fast+cache` has the contract**, with `Fast_Engine`'s invariant: the cache dispatch's contract at the
hand-written arms'. -/
theorem cachedEngine_sound : cachedEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  cacheDispatchEngine_sound .hand Instruction_Code.handContract

/-- `fast+cache`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem cachedEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (cachedEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- `generated+cache`'s run is `generated`'s, from every state with `Fast_Engine`'s invariant. -/
theorem generatedCacheEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    generatedCacheEngine.run m n = generatedEngine.run m n :=
  (Cache_Dispatch.run_eq Instruction_Code.generatedContract m h n).trans (Step_Dispatch.run_generated m n)

/-- **`generated+cache` has the contract**, with `Fast_Engine`'s invariant: the cache dispatch's contract at the
generated arms'. -/
theorem generatedCacheEngine_sound : generatedCacheEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  cacheDispatchEngine_sound .generated Instruction_Code.generatedContract

/-- `generated+cache`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem generatedCacheEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (generatedCacheEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-! ## The block dispatch, for any code with the contract -/

/-- The block dispatch's run is the step dispatch's, from every state with `Fast_Engine`'s invariant
(`Block_Dispatch.run_eq`: a run of blocks is that many steps of the cache dispatch, whose run is the step
dispatch's), for every code with the contract. -/
theorem blockDispatchEngine_run (code : Instruction_Code.CodeKnob) (hc : Instruction_Code.Contract code)
    (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    (blockDispatchEngine code).run m n = Step_Dispatch.run code m n :=
  Block_Dispatch.run_eq hc m h n

/-- **The block dispatch over any code with the contract has the engine contract**, with `Fast_Engine`'s invariant:
its run is the step dispatch's (`blockDispatchEngine_run`). -/
theorem blockDispatchEngine_sound (code : Instruction_Code.CodeKnob) (hc : Instruction_Code.Contract code) :
    (blockDispatchEngine code).SoundWith archRef Fast_Arch_Proof.Inv where
  load img tohost := Fast_Arch_Proof.view_load img tohost {}
  run m h n := by
    rw [blockDispatchEngine_run code hc m h n]
    exact stepDispatch_run_view hc n m h
  stats m n := by
    show (match Block_Dispatch.runStats code m n with
      | (m', st, left, slow) => ((m', st, left), #[(Knobs.name ⟨code, .block⟩, n - left - slow), ("slow", slow)])).1 =
        Block_Dispatch.run code m n
    rw [← Block_Dispatch.runStats_run m n]
  ckpt _ _ h := by simp [blockDispatchEngine] at h

/-- `fast+block`'s run is `fast`'s, from every state with `Fast_Engine`'s invariant. -/
theorem blockEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    blockEngine.run m n = fastEngine.run m n :=
  (Block_Dispatch.run_eq Instruction_Code.handContract m h n).trans (Step_Dispatch.run_hand m n)

/-- **`fast+block` has the contract**, with `Fast_Engine`'s invariant: the block dispatch's contract at the
hand-written arms'. -/
theorem blockEngine_sound : blockEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  blockDispatchEngine_sound .hand Instruction_Code.handContract

/-- `fast+block`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem blockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (blockEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-- `generated+block`'s run is `generated`'s, from every state with `Fast_Engine`'s invariant. -/
theorem generatedBlockEngine_run (m : Fast_Engine.M) (h : Fast_Arch_Proof.Inv m) (n : Nat) :
    generatedBlockEngine.run m n = generatedEngine.run m n :=
  (Block_Dispatch.run_eq Instruction_Code.generatedContract m h n).trans (Step_Dispatch.run_generated m n)

/-- **`generated+block` has the contract**, with `Fast_Engine`'s invariant: the block dispatch's contract at the
generated arms'. -/
theorem generatedBlockEngine_sound : generatedBlockEngine.SoundWith archRef Fast_Arch_Proof.Inv :=
  blockDispatchEngine_sound .generated Instruction_Code.generatedContract

/-- `generated+block`'s loaded state has `Fast_Engine`'s invariant, for every image. -/
theorem generatedBlockEngine_load_inv (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv (generatedBlockEngine.load img tohost) :=
  Fast_Arch_Proof.load_inv img tohost {}

/-! ## The knob engine -/

/-- **Every engine the knobs compose has the contract**, with `Fast_Engine`'s invariant: the step dispatch's engines
are `fast` and `generated`; the cache and block dispatches have it over any code with the instruction-code contract
(`cacheDispatchEngine_sound`, `blockDispatchEngine_sound`), here at the hand-written arms' and the generated arms'. -/
theorem knobEngine_sound : ∀ kn : Knobs, (knobEngine kn).SoundWith archRef Fast_Arch_Proof.Inv
  | ⟨.hand, .step⟩ => fastEngine_sound
  | ⟨.generated, .step⟩ => generatedEngine_sound
  | ⟨.hand, .cache⟩ => cachedEngine_sound
  | ⟨.generated, .cache⟩ => generatedCacheEngine_sound
  | ⟨.hand, .block⟩ => blockEngine_sound
  | ⟨.generated, .block⟩ => generatedBlockEngine_sound

/-- Every knob engine's loaded state is `Fast_Engine.load`'s, so it has `Fast_Engine`'s invariant, for every image. -/
theorem knobEngine_load_inv (kn : Knobs) (img : HDLProof.Run.Image) (tohost : Option Nat) :
    Fast_Arch_Proof.Inv ((knobEngine kn).load img tohost) := by
  rcases kn with ⟨_ | _, _ | _ | _⟩ <;> exact Fast_Arch_Proof.load_inv img tohost {}

/-! ## The selector -/

/-- **Every engine the selector returns has the contract, and its loaded state has the invariant**, for every image:
`arch` with the runner's invariant, each knob engine with `Fast_Engine`'s. -/
theorem selectEngine_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.SoundWith archRef Inv ∧ ∀ img tohost, Inv (b.engine.load img tohost) := by
  have hm := (select_mem h).1
  simp only [engines, List.mem_cons, List.mem_nil_iff, or_false] at hm
  rcases hm with rfl | rfl | rfl | rfl | rfl | rfl | rfl
  · exact ⟨_, knobEngine_sound ⟨.hand, .step⟩, knobEngine_load_inv ⟨.hand, .step⟩⟩
  · exact ⟨_, archEngine_sound, archEngine_load_inv {}⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .step⟩, knobEngine_load_inv ⟨.generated, .step⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.hand, .cache⟩, knobEngine_load_inv ⟨.hand, .cache⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .cache⟩, knobEngine_load_inv ⟨.generated, .cache⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.hand, .block⟩, knobEngine_load_inv ⟨.hand, .block⟩⟩
  · exact ⟨_, knobEngine_sound ⟨.generated, .block⟩, knobEngine_load_inv ⟨.generated, .block⟩⟩

/-- **`lift_run64 engine:<name>`**: whatever engine the selector returns, its run of `n` steps from the loaded image,
seen through its view, is `n` steps of `RV64_Arch_Model`'s driver loop from `lift_run64`'s start (`Run.start`, the tick
count 0), with the same stop and steps left; and the counting run is the run. -/
theorem selectEngine_run {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1, (b.engine.run (b.engine.load img tohost) n).2) =
        archRef.runN n (Run.start img tohost, 0) ∧
      (b.engine.runStats (b.engine.load img tohost) n).1 = b.engine.run (b.engine.load img tohost) n := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  exact ⟨hs.run_load img tohost (hl img tohost) n, hs.stats _ _⟩

/-- **`lift_run64 engine:<name>` as the driver loop of the theorems about Sail**: whatever engine the selector
returns, its run of `n` steps from the loaded image ends in the machine, the steps left and the stop of
`Sail_Bridge.driverRun` from `lift_run64`'s start (`archRef_runN`). -/
theorem selectEngine_run_driver {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (n : Nat) :
    (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 =
        (Sail_Bridge.driverRun (Run.start img tohost) 0 n).1 ∧
      (b.engine.run (b.engine.load img tohost) n).2.2 = (Sail_Bridge.driverRun (Run.start img tohost) 0 n).2.1 ∧
      toRunStop (b.engine.run (b.engine.load img tohost) n).2.1 =
        (Sail_Bridge.driverRun (Run.start img tohost) 0 n).2.2 := by
  have hr := (selectEngine_run h img tohost n).1
  obtain ⟨h1, h2, h3⟩ := archRef_runN n (Run.start img tohost) 0
  rw [← hr] at h1 h2 h3
  exact ⟨h1, h2, h3⟩

/-- **Every engine the selector returns, seen one step at a time as a core engine (`Sim.Engine_Core`), has the
core's contract against `archRef`, stops exactly as `archRef` does, and its loaded state has the invariant**, for
every image: what the lockstep harness (`Sim.lockstepLoop`, `EngineLockstep.lean`) runs two of. -/
theorem selectEngine_core_sound {name : String} {b : AnyEngine RefState} (h : selectEngine name = .ok b) :
    ∃ Inv, b.engine.toEngineCore.SoundWith archRef.toEngineReference Inv ∧
      b.engine.toEngineCore.Halts_As archRef.toEngineReference Inv ∧
      ∀ img tohost, Inv (b.engine.toEngineCore.load (img, tohost)) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_sound h
  exact ⟨Inv, hs.toEngineCore, hs.halts_as, fun img tohost => hl img tohost⟩

end LIFTRV64Sail
